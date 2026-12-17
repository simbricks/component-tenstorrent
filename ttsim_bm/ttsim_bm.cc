/*
 * Copyright 2026 SimBricks
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * SimBricks adapter for Tenstorrent's ttsim.
 *
 * Presents libttsim.so as a SimBricks PCIe device: forwards host MMIO into
 * libttsim_pci_mem_{rd,wr}_bytes, services libttsim's DMA callbacks out of the
 * host's memory, and drives simulated time with libttsim_clock.
 *
 * For one chip of a multi-chip system (a topology-free libttsim build, with
 * --topology), it also connects the chip's eth tiles to the other chips' ttsim
 * processes, one TTLink interface per cable (--link, ttlink.h). The PCIe
 * interface is then optional: most chips of a system have no host link.
 *
 * Three properties of libttsim shape the whole file:
 *
 * 1. It is not reentrant, so it is entered from exactly one place. Polling
 *    never calls into it -- PollPcie() copies MMIO requests into `mmio_q` and
 *    TTLink::Drain() link messages into the link's queue, which
 *    DrainDeferredMmio() and DeliverLinkMsgs() hand to libttsim later, with no
 *    libttsim call on the stack.
 *
 * 2. Its DMA callbacks are synchronous, while SimBricks DMA is asynchronous.
 *    DmaPumpUntil() bridges that with a nested poll loop. Safe because libttsim
 *    chunks transfers at 4 KiB and issues them sequentially, so DMA callbacks
 *    never nest. They are issued both from libttsim_clock (a NoC access to the
 *    host window) and from an MMIO write to the BAR2 doorbell, so the pump has
 *    to work from inside any libttsim call.
 *
 * 3. Its eth send callbacks are called from inside libttsim_clock too. They
 *    send at once, stamped with the current time; with the outgoing queue
 *    full, they wait while draining every interface, which keeps two chips
 *    waiting on each other's full queues from deadlocking (see ttlink.h).
 *
 * Corollary: an outgoing message slot must never be held across a libttsim
 * call. Slots are consumed in ring order, so a nested DMA sending slot N+1
 * while we hold an unsent slot N would deadlock the peer on N. Every path
 * completes its libttsim call into a local buffer first, then allocates a slot.
 */

#include <algorithm>
#include <cinttypes>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <string>
#include <vector>

/* Must precede the extern "C" block: the SimBricks headers reach <atomic>
 * through this, and templates cannot have C linkage. */
#include <simbricks/base/cxxatomicfix.h>

extern "C" {
#include <simbricks/parser/parser.h>
#include <simbricks/pcie/if.h>
}

#include "cxxopts.h"
#include "libttsim_abi.h"
#include "topology.h"
#include "ttlink.h"

/******************************************************************************/
/* Configuration and state */

namespace {

/* Largest MMIO access we accept in one message. Real accesses are <= 8 bytes;
 * the slack is only so an oversized request produces a diagnostic instead of a
 * stack overwrite. */
constexpr uint16_t kMaxMmioLen = 64;

/* Fallback cap on a single DMA sub-operation. The real limit is derived from
 * the negotiated message size at startup; libttsim chunks at 4 KiB anyway. */
constexpr uint32_t kMaxDmaChunkCap = 4096;

/* Ceiling on one libttsim_clock() call: keeps the count inside the uint32_t the
 * ABI takes, and bounds how long a batch runs without noticing a dead peer. */
constexpr uint64_t kMaxClocksPerCall = 1u << 20;

struct LibTtsim lib;

/** A BAR as libttsim reports it: `base` is the address libttsim decodes,
 * `flags` are SIMBRICKS_PROTO_PCIE_BAR_*, and size 0 means unimplemented. */
struct Bar {
  uint64_t base, size, flags;
};
Bar bars[SIMBRICKS_PROTO_PCIE_NBARS];

/** Whether there is a host PCIe interface: a PCI parameters url was given. */
bool have_pcie = false;
struct SimbricksPcieIf pcie_if;
struct SimbricksBaseIfSHMPool shm_pool;

/** The chip's eth cables, and for each eth tile its cable and lane. */
std::vector<std::unique_ptr<TTLink>> links;
TTLink *tile_link[kMaxEthTiles];
uint8_t tile_lane[kMaxEthTiles];

/** Current simulation time, in picoseconds. */
uint64_t main_time = 0;
/** Whether the PCIe interface is synchronized. */
bool is_sync = false;
/** Whether any interface is synchronized, and whether any is not. */
bool any_sync = false;
bool any_unsync = false;
/** Set when a peer terminates or on SIGINT; set from a signal handler. */
volatile sig_atomic_t exiting = 0;
/** Whether the interfaces are established. */
bool link_up = false;

/** Picoseconds of simulated time per libttsim clock step. */
uint64_t ps_per_clock = 1000; /* 1000 MHz nominal AICLK -> 1 clock == 1 ns */
/** Upper bound on the clock steps executed per libttsim_clock() call. */
uint32_t max_batch_clocks = 500;
uint32_t max_dma_chunk = kMaxDmaChunkCap;

uint64_t bar4_size_override = 0;
uint64_t devctrl_flags = 0;

/* Counters, printed at exit. */
uint64_t stat_mmio_reads = 0, stat_mmio_writes = 0;
uint64_t stat_mmio_writes_posted = 0;
uint64_t stat_dma_reads = 0, stat_dma_writes = 0;
uint64_t stat_clocks = 0;
/** Eth sends that had to wait for room in a link's outgoing queue. */
uint64_t stat_link_waits = 0;

double MonotonicSeconds();

/** Seconds between progress lines on stderr; 0 disables them. Runs of the full
 * Tenstorrent stack take long enough that "is it stuck or just slow?" is not
 * otherwise answerable. */
double progress_interval = 10.0;

/** An MMIO request copied out of its shared-memory slot, awaiting a libttsim
 * call. */
struct MmioReq {
  bool is_read;
  bool posted;
  uint64_t req_id;
  uint64_t offset;
  uint16_t len;
  uint8_t bar;
  uint8_t data[kMaxMmioLen];
};

std::deque<MmioReq> mmio_q;

/** One outstanding DMA sub-operation. Lives on the stack of the libttsim DMA
 * callback; its address is the SimBricks req_id. */
struct DmaSlot {
  bool done;
  void *buf; /* destination for reads; unused for writes */
  uint32_t len;
};

/******************************************************************************/
/* BARs */

uint64_t CfgRdBar(uint32_t off, bool is64) {
  uint64_t v = lib.pci_config_rd32(0, off);
  return is64 ? v | uint64_t(lib.pci_config_rd32(0, off + 4)) << 32 : v;
}

void CfgWrBar(uint32_t off, bool is64, uint64_t v) {
  lib.pci_config_wr32(0, off, static_cast<uint32_t>(v));
  if (is64) {
    lib.pci_config_wr32(0, off + 4, static_cast<uint32_t>(v >> 32));
  }
}

/** Standard PCI BAR sizing: write all-ones, read the mask back, restore. The
 * restore matters because libttsim decodes MMIO against the programmed BARs. */
void DiscoverBars() {
  for (uint32_t i = 0; i < SIMBRICKS_PROTO_PCIE_NBARS; i++) {
    uint32_t off = 0x10 + 4 * i;
    bool is64 = (lib.pci_config_rd32(0, off) & 0x6) == 0x4;
    uint64_t orig = CfgRdBar(off, is64);
    CfgWrBar(off, is64, ~0ull);
    uint64_t mask = CfgRdBar(off, is64) & ~0xFull;
    CfgWrBar(off, is64, orig);
    if (mask) {
      if (!is64) {
        mask |= ~0ull << 32;
      }
      uint64_t flags = (is64 ? SIMBRICKS_PROTO_PCIE_BAR_64 : 0) |
                       ((orig & 0x8) ? SIMBRICKS_PROTO_PCIE_BAR_PF : 0);
      bars[i] = {orig & ~0xFull, ~mask + 1, flags};
    }
    i += is64;
  }
}

/** Translate a SimBricks (bar, offset) pair into the physical address libttsim
 * decodes. Returns false for an unmapped BAR or an out-of-range offset. */
bool BarTranslate(uint8_t bar, uint64_t offset, uint32_t len, uint64_t *paddr) {
  if (bar >= SIMBRICKS_PROTO_PCIE_NBARS || bars[bar].size == 0) {
    return false;
  }
  uint64_t size = bars[bar].size;
  if (offset > size || len > size - offset) {
    return false;
  }
  *paddr = bars[bar].base + offset;
  return true;
}

/******************************************************************************/
/* SimBricks output helpers */

volatile union SimbricksProtoPcieD2H *AllocPcieOut() {
  if (SimbricksBaseIfInTerminated(&pcie_if.base)) {
    fprintf(stderr, "ttsim_bm: peer terminated while sending\n");
    exit(1);
  }

  volatile union SimbricksProtoPcieD2H *msg;
  bool warned = false;
  while ((msg = SimbricksPcieIfD2HOutAlloc(&pcie_if, main_time)) == nullptr) {
    if (!warned) {
      fprintf(stderr, "ttsim_bm: warning: waiting for outgoing queue entry\n");
      warned = true;
    }
    if (SimbricksBaseIfInTerminated(&pcie_if.base)) {
      fprintf(stderr, "ttsim_bm: peer terminated while waiting for queue\n");
      exit(1);
    }
    /* A chip at the far end of a link may be waiting for us the same way. */
    for (auto &l : links) {
      l->Drain();
    }
  }
  return msg;
}

void SendPcieOut(volatile union SimbricksProtoPcieD2H *msg, uint8_t type) {
  SimbricksPcieIfD2HOutSend(&pcie_if, msg, type);
}

/******************************************************************************/
/* Time */

/** The next timestamp at which a synchronized interface needs our attention:
 * an incoming message becomes due, or we owe the peer a sync message.
 * UINT64_MAX if no interface is synchronized. Only meaningful once the incoming
 * queues have been polled dry, because the in-timestamps are refreshed as a
 * side effect of polling.
 *
 * `pending`: whether a link message received but not yet delivered counts.
 * Not while a libttsim call is on the stack: it cannot be delivered then, and
 * holding time at it would stall the DMA waiting for a later completion. */
uint64_t NextSimbricksDeadline(bool pending) {
  uint64_t d = UINT64_MAX;
  if (have_pcie && is_sync) {
    d = std::min({d, SimbricksPcieIfH2DInTimestamp(&pcie_if),
                  SimbricksPcieIfD2HOutNextSync(&pcie_if)});
  }
  for (auto &l : links) {
    if (l->sync()) {
      d = std::min({d, l->InDeadline(pending), l->OutNextSync()});
    }
  }
  return d;
}

/** Send the sync messages that are due. A link whose queue is full gets its
 * sync on a later call: until then its OutNextSync deadline holds time. */
void OutSyncAll() {
  if (have_pcie) {
    while (SimbricksPcieIfD2HOutSync(&pcie_if, main_time)) {
    }
  }
  for (auto &l : links) {
    l->OutSync(main_time);
  }
}

/******************************************************************************/
/* Incoming message handling */

/** Handle at most one incoming message. Never calls into libttsim: MMIO is
 * copied into `mmio_q` for DrainDeferredMmio to execute later. Returns true if
 * a message was consumed. */
bool PollPcie() {
  volatile union SimbricksProtoPcieH2D *msg =
      SimbricksPcieIfH2DInPoll(&pcie_if, main_time);
  if (msg == nullptr) {
    return false;
  }

  uint8_t type = SimbricksPcieIfH2DInType(&pcie_if, msg);
  switch (type) {
    case SIMBRICKS_PROTO_PCIE_H2D_MSG_READ: {
      MmioReq r;
      r.is_read = true;
      r.posted = false;
      r.req_id = msg->read.req_id;
      r.offset = msg->read.offset;
      r.len = msg->read.len;
      r.bar = msg->read.bar;
      if (r.len > kMaxMmioLen) {
        /* DrainDeferredMmio reads into a kMaxMmioLen stack buffer. */
        fprintf(stderr, "ttsim_bm: MMIO read len %u exceeds %u\n", r.len,
                kMaxMmioLen);
        exit(1);
      }
      mmio_q.push_back(r);
      break;
    }

    case SIMBRICKS_PROTO_PCIE_H2D_MSG_WRITE:
    case SIMBRICKS_PROTO_PCIE_H2D_MSG_WRITE_POSTED: {
      MmioReq r;
      r.is_read = false;
      r.posted = (type == SIMBRICKS_PROTO_PCIE_H2D_MSG_WRITE_POSTED);
      r.req_id = msg->write.req_id;
      r.offset = msg->write.offset;
      r.len = msg->write.len;
      r.bar = msg->write.bar;
      if (r.len > kMaxMmioLen) {
        fprintf(stderr, "ttsim_bm: MMIO write len %u exceeds %u\n", r.len,
                kMaxMmioLen);
        exit(1);
      }
      /* Must copy before InDone releases the slot back to the producer. */
      memcpy(r.data, (const void *)msg->write.data, r.len);
      mmio_q.push_back(r);
      break;
    }

    case SIMBRICKS_PROTO_PCIE_H2D_MSG_READCOMP: {
      struct DmaSlot *slot =
          reinterpret_cast<struct DmaSlot *>(msg->readcomp.req_id);
      memcpy(slot->buf, (const void *)msg->readcomp.data, slot->len);
      slot->done = true;
      stat_dma_reads++;
      break;
    }

    case SIMBRICKS_PROTO_PCIE_H2D_MSG_WRITECOMP: {
      struct DmaSlot *slot =
          reinterpret_cast<struct DmaSlot *>(msg->writecomp.req_id);
      slot->done = true;
      stat_dma_writes++;
      break;
    }

    case SIMBRICKS_PROTO_PCIE_H2D_MSG_DEVCTRL:
      /* The chip advertises no INTx/MSI/MSI-X, so nothing acts on these. */
      devctrl_flags = msg->devctrl.flags;
      break;

    case SIMBRICKS_PROTO_MSG_TYPE_SYNC:
      break;

    case SIMBRICKS_PROTO_MSG_TYPE_TERMINATE:
      exiting = true;
      break;

    default:
      fprintf(stderr, "ttsim_bm: unhandled H2D message type 0x%x\n", type);
      break;
  }

  SimbricksPcieIfH2DInDone(&pcie_if, msg);
  return true;
}

/** Drain the incoming queues. Never calls into libttsim. */
void PollAll() {
  if (have_pcie) {
    while (PollPcie()) {
    }
  }
  for (auto &l : links) {
    l->Drain();
  }
}

/** Hand libttsim the link messages that are due. */
void DeliverLinkMsgs() {
  for (auto &l : links) {
    l->Deliver(lib, main_time);
  }
}

/** Stop when a peer has terminated. */
void CheckTerminated() {
  if (have_pcie && SimbricksBaseIfInTerminated(&pcie_if.base)) {
    exiting = true;
  }
  for (auto &l : links) {
    if (l->terminated()) {
      fprintf(stderr, "ttsim_bm: the chip on %s terminated\n",
              l->name().c_str());
      exiting = true;
    }
  }
}

/** Tell every peer chip that we are exiting, so it exits too. Registered with
 * atexit, so it runs however we exit (but not when libttsim _Exit()s). Gives
 * a peer that is not draining its queue a couple of seconds. */
void TerminateLinks() {
  static bool done = false;
  if (done) {
    return;
  }
  done = true;

  double give_up = MonotonicSeconds() + 2.0;
  for (auto &l : links) {
    while (!l->terminated() && !l->TrySendTerminate(main_time)) {
      if (MonotonicSeconds() > give_up) {
        fprintf(stderr, "ttsim_bm: warning: could not tell the chip on %s "
                "that we exit\n", l->name().c_str());
        break;
      }
      for (auto &other : links) {
        other->Discard();
      }
    }
  }
}

/******************************************************************************/
/* DMA: synchronous callbacks on top of asynchronous SimBricks messages */

/** Advance time and process messages until `slot` completes. Deliberately does
 * NOT drain `mmio_q` or run clocks: a libttsim call is on the stack. */
void DmaPumpUntil(struct DmaSlot *slot) {
  while (!slot->done) {
    OutSyncAll();

    PollAll();
    if (slot->done) {
      break;
    }

    if (SimbricksBaseIfInTerminated(&pcie_if.base)) {
      /* We cannot unwind out of libttsim, and completing the transfer is now
       * impossible, so stop here rather than letting it consume junk. (On
       * SIGINT the transfer completes; RunLoop stops afterwards.) */
      fprintf(stderr,
              "ttsim_bm: peer terminated with a DMA in flight; exiting\n");
      exit(0);
    }

    uint64_t next_ts = main_time + max_batch_clocks * ps_per_clock;
    if (any_sync) {
      next_ts = std::min(next_ts, NextSimbricksDeadline(false));
    }
    if (next_ts > main_time) {
      main_time = next_ts;
    }
  }
}

void DmaMemRead(uint64_t paddr, void *dst, uint32_t size) {
  if (!have_pcie || !link_up) {
    fprintf(stderr,
            "ttsim_bm: DMA read at paddr=0x%" PRIx64 " %s\n", paddr,
            have_pcie ? "before the SimBricks link was established"
                      : "on a chip without a host PCIe link");
    exit(1);
  }

  for (uint32_t off = 0; off < size;) {
    uint32_t chunk = size - off;
    if (chunk > max_dma_chunk) {
      chunk = max_dma_chunk;
    }

    struct DmaSlot slot;
    slot.done = false;
    slot.buf = static_cast<uint8_t *>(dst) + off;
    slot.len = chunk;

    volatile union SimbricksProtoPcieD2H *msg = AllocPcieOut();
    msg->read.req_id = reinterpret_cast<uintptr_t>(&slot);
    msg->read.offset = paddr + off; /* D2H 'offset' carries the host address */
    msg->read.len = chunk;
    SendPcieOut(msg, SIMBRICKS_PROTO_PCIE_D2H_MSG_READ);

    DmaPumpUntil(&slot);
    off += chunk;
  }
}

void DmaMemWrite(uint64_t paddr, const void *src, uint32_t size) {
  if (!have_pcie || !link_up) {
    fprintf(stderr,
            "ttsim_bm: DMA write at paddr=0x%" PRIx64 " %s\n", paddr,
            have_pcie ? "before the SimBricks link was established"
                      : "on a chip without a host PCIe link");
    exit(1);
  }

  for (uint32_t off = 0; off < size;) {
    uint32_t chunk = size - off;
    if (chunk > max_dma_chunk) {
      chunk = max_dma_chunk;
    }

    struct DmaSlot slot;
    slot.done = false;
    slot.buf = nullptr;
    slot.len = chunk;

    volatile union SimbricksProtoPcieD2H *msg = AllocPcieOut();
    msg->write.req_id = reinterpret_cast<uintptr_t>(&slot);
    msg->write.offset = paddr + off;
    msg->write.len = chunk;
    memcpy((void *)msg->write.data, static_cast<const uint8_t *>(src) + off,
           chunk);
    SendPcieOut(msg, SIMBRICKS_PROTO_PCIE_D2H_MSG_WRITE);

    DmaPumpUntil(&slot);
    off += chunk;
  }
}

/******************************************************************************/
/* Eth: libttsim's sends to the chips at the far ends of the links */

TTLink *LinkOfTile(uint32_t eth_tile, uint8_t *lane) {
  if (!link_up || eth_tile >= kMaxEthTiles || tile_link[eth_tile] == nullptr) {
    /* libttsim only sends on tiles with peers, and every peer has a link. */
    fprintf(stderr, "ttsim_bm: eth send on eth%u, which has no link\n",
            eth_tile);
    exit(1);
  }
  *lane = tile_lane[eth_tile];
  return tile_link[eth_tile];
}

/** Wait for room in `link`'s outgoing queue. Called from inside libttsim, so
 * it only polls: the peer drains its incoming queues whatever its simulated
 * time, so room comes even if the peer is itself waiting for us. */
void WaitForLinkRoom(TTLink *link) {
  OutSyncAll();
  PollAll();
  /* As with a DMA in flight: we cannot unwind out of libttsim. */
  if (link->terminated()) {
    fprintf(stderr, "ttsim_bm: the chip on %s terminated while we were "
            "sending to it; exiting\n", link->name().c_str());
    exit(0);
  }
  if (exiting) {
    fprintf(stderr, "ttsim_bm: stopping while waiting to send on %s\n",
            link->name().c_str());
    exit(0);
  }
}

void EthTxData(uint32_t eth_tile, uint32_t dest_addr, const void *src,
               uint32_t size) {
  uint8_t lane;
  TTLink *link = LinkOfTile(eth_tile, &lane);
  const uint8_t *p = static_cast<const uint8_t *>(src);
  uint32_t max_chunk = link->max_data_chunk();
  for (uint32_t off = 0; off < size;) {
    uint32_t chunk = std::min(size - off, max_chunk);
    if (!link->TrySendData(main_time, lane, dest_addr + off, p + off, chunk)) {
      stat_link_waits++;
      do {
        WaitForLinkRoom(link);
      } while (
          !link->TrySendData(main_time, lane, dest_addr + off, p + off, chunk));
    }
    off += chunk;
  }
}

void EthTxRegWr(uint32_t eth_tile, uint32_t dest_addr, uint32_t data) {
  uint8_t lane;
  TTLink *link = LinkOfTile(eth_tile, &lane);
  if (!link->TrySendRegWr(main_time, lane, dest_addr, data)) {
    stat_link_waits++;
    do {
      WaitForLinkRoom(link);
    } while (!link->TrySendRegWr(main_time, lane, dest_addr, data));
  }
}

/******************************************************************************/
/* MMIO */

/** Execute queued MMIO against libttsim. A write here can re-enter DMA (a BAR2
 * doorbell kicks libttsim's DMA engine inline), which is why the completion slot
 * is allocated only after the libttsim call has returned. */
void DrainDeferredMmio() {
  while (!mmio_q.empty()) {
    MmioReq r = mmio_q.front();
    mmio_q.pop_front();

    uint64_t paddr = 0;
    bool ok = BarTranslate(r.bar, r.offset, r.len, &paddr);
    if (!ok) {
      fprintf(stderr,
              "ttsim_bm: %s to unmapped BAR %u offset 0x%" PRIx64 " len %u\n",
              r.is_read ? "read" : "write", r.bar, r.offset, r.len);
    }

    if (r.is_read) {
      stat_mmio_reads++;

      uint8_t buf[kMaxMmioLen];
      memset(buf, 0, r.len);
      if (ok) {
        lib.pci_mem_rd_bytes(paddr, buf, r.len);
      }

      volatile union SimbricksProtoPcieD2H *msg = AllocPcieOut();
      msg->readcomp.req_id = r.req_id;
      memcpy((void *)msg->readcomp.data, buf, r.len);
      SendPcieOut(msg, SIMBRICKS_PROTO_PCIE_D2H_MSG_READCOMP);
    } else {
      stat_mmio_writes++;
      if (r.posted) {
        stat_mmio_writes_posted++;
      }

      if (ok) {
        lib.pci_mem_wr_bytes(paddr, r.data, r.len);
      }

      if (!r.posted) {
        volatile union SimbricksProtoPcieD2H *msg = AllocPcieOut();
        msg->writecomp.req_id = r.req_id;
        SendPcieOut(msg, SIMBRICKS_PROTO_PCIE_D2H_MSG_WRITECOMP);
      }
    }
  }
}

/******************************************************************************/
/* Clocking */

/** Run a batch of libttsim clock steps and advance main_time accordingly.
 *
 * Synchronized, the batch runs to the deadline SimBricks computes: nothing can
 * need our attention before it, so stopping short would only add loop
 * iterations, and `max_batch_clocks` deliberately does not apply. An
 * unsynchronized interface has no such horizon, and `max_batch_clocks` bounds
 * how long its incoming messages may go unhandled.
 *
 * A DMA inside libttsim_clock advances main_time on its own via DmaPumpUntil,
 * so the final assignment takes the later of the two rather than adding to it. */
void RunClocks() {
  uint64_t start = main_time;
  uint64_t n = UINT64_MAX;

  if (any_sync) {
    uint64_t deadline = NextSimbricksDeadline(true);
    if (deadline <= main_time) {
      /* Already at the point where SimBricks needs us; the peer has to advance
       * before we may. Let the caller poll again. */
      return;
    }
    n = (deadline - main_time) / ps_per_clock;
    if (n == 0) {
      /* Less than one clock step to the deadline, so no device work can happen
       * before it. Jump straight there: returning without advancing would
       * livelock, since nothing else moves main_time. */
      main_time = deadline;
      return;
    }
  }
  if (any_unsync && n > max_batch_clocks) {
    n = max_batch_clocks;
  }

  if (n > kMaxClocksPerCall) {
    n = kMaxClocksPerCall;
  }

  lib.clock(static_cast<uint32_t>(n));
  stat_clocks += n;

  uint64_t target = start + static_cast<uint64_t>(n) * ps_per_clock;
  if (main_time < target) {
    main_time = target;
  }
}

double MonotonicSeconds() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

/** Rates since the previous call, so a stall is visible as zeros rather than as
 * a flat total. */
void ReportProgress() {
  static double last_t = 0.0;
  static uint64_t last_clocks = 0, last_mmio = 0, last_dma = 0, last_eth = 0;

  double now = MonotonicSeconds();
  if (last_t == 0.0) {
    last_t = now;
    return;
  }
  double dt = now - last_t;
  if (dt < progress_interval) {
    return;
  }

  uint64_t mmio = stat_mmio_reads + stat_mmio_writes;
  uint64_t dma = stat_dma_reads + stat_dma_writes;
  uint64_t eth = 0;
  for (auto &l : links) {
    const TTLinkStats &st = l->stats();
    eth += st.tx_data + st.tx_reg_wr + st.rx_data + st.rx_reg_wr;
  }

  fprintf(stderr,
          "ttsim_bm: %6.2f MHz  %8.0f mmio/s  %7.0f dma/s  %7.0f eth/s   "
          "[dev %.3f ms, mmio %" PRIu64 ", dma %" PRIu64 ", eth %" PRIu64
          "]\n",
          static_cast<double>(stat_clocks - last_clocks) / dt / 1e6,
          static_cast<double>(mmio - last_mmio) / dt,
          static_cast<double>(dma - last_dma) / dt,
          static_cast<double>(eth - last_eth) / dt,
          static_cast<double>(main_time) / 1e9, mmio, dma, eth);

  last_t = now;
  last_clocks = stat_clocks;
  last_mmio = mmio;
  last_dma = dma;
  last_eth = eth;
}

/******************************************************************************/
/* Main loop */

void RunLoop() {
  uint32_t tick = 0;
  while (!exiting) {
    OutSyncAll();

    PollAll();
    CheckTerminated();
    if (exiting) {
      break;
    }
    DrainDeferredMmio();
    DeliverLinkMsgs();
    RunClocks();

    /* Amortized: an iteration is only a few microseconds, and clock_gettime
     * every one of them would be a measurable fraction of it. */
    if (progress_interval > 0.0 && (++tick & 0xFFF) == 0) {
      ReportProgress();
    }
  }
}

/** SIGINT is how the SimBricks runner first asks a simulator to stop: stop at
 * the next loop iteration, so the peer chips are told and the stats printed.
 * SIGTERM, its fallback, keeps its default action. */
void StopOnSigint(int) {
  exiting = 1;
}

/******************************************************************************/
/* Setup */

/** Fill in the SimBricks device intro from libttsim's config space. */
bool SetupIntro(struct SimbricksProtoPcieDevIntro *di) {
  uint32_t id = lib.pci_config_rd32(0, 0x00);
  if (id == 0xFFFFFFFF) {
    fprintf(stderr, "ttsim_bm: libttsim has no PCI device at 00:00.0\n");
    return false;
  }
  uint16_t vendor_id = static_cast<uint16_t>(id & 0xFFFF);
  uint16_t device_id = static_cast<uint16_t>(id >> 16);
  uint32_t class_rev = lib.pci_config_rd32(0, 0x08);

  DiscoverBars();
  if (bar4_size_override && bars[4].size) {
    bars[4].size = bar4_size_override;
  }

  memset(di, 0, sizeof(*di));
  for (uint32_t i = 0; i < SIMBRICKS_PROTO_PCIE_NBARS; i++) {
    di->bars[i].len = bars[i].size;
    di->bars[i].flags = bars[i].flags;
  }

  di->pci_vendor_id = vendor_id;
  di->pci_device_id = device_id;
  di->pci_revision = static_cast<uint8_t>(class_rev & 0xFF);
  di->pci_progif = static_cast<uint8_t>((class_rev >> 8) & 0xFF);
  di->pci_subclass = static_cast<uint8_t>((class_rev >> 16) & 0xFF);
  di->pci_class = static_cast<uint8_t>((class_rev >> 24) & 0xFF);

  /* The chip exposes no capability list and reports interrupt pin 0: no INTx,
   * MSI or MSI-X. Guest software polls. */
  di->pci_msi_nvecs = 0;
  di->pci_msix_nvecs = 0;

  fprintf(stderr, "ttsim_bm: device %04x:%04x class %02x:%02x rev %02x\n",
          vendor_id, device_id, di->pci_class, di->pci_subclass,
          di->pci_revision);
  for (uint32_t i = 0; i < SIMBRICKS_PROTO_PCIE_NBARS; i++) {
    if (bars[i].size) {
      fprintf(stderr,
              "ttsim_bm: BAR%u base 0x%" PRIx64 " size %" PRIu64
              " KiB %s-bit%s\n",
              i, bars[i].base, bars[i].size >> 10,
              (bars[i].flags & SIMBRICKS_PROTO_PCIE_BAR_64) ? "64" : "32",
              (bars[i].flags & SIMBRICKS_PROTO_PCIE_BAR_PF) ? " prefetchable"
                                                             : "");
    }
  }
  return true;
}

/** Check the --link cables against the topology, and map each eth tile to its
 * cable and lane. Every eth tile with a peer needs a cable, every lane of a
 * cable needs a peer, and all lanes of a cable go to one chip. */
bool SetupLinks(const ChipTopology &topo) {
  for (auto &l : links) {
    const std::vector<uint32_t> &tiles = l->tiles();
    for (size_t lane = 0; lane < tiles.size(); lane++) {
      uint32_t tile = tiles[lane];
      const EthPeerArgs &peer = topo.peers[tile];
      if (!peer.connected) {
        fprintf(stderr, "ttsim_bm: %s: the topology has no peer for eth%u\n",
                l->name().c_str(), tile);
        return false;
      }
      if (tile_link[tile] != nullptr) {
        fprintf(stderr, "ttsim_bm: eth%u is on both %s and %s\n", tile,
                tile_link[tile]->name().c_str(), l->name().c_str());
        return false;
      }
      const EthPeerArgs &first = topo.peers[tiles[0]];
      if (peer.remote_chip_id != first.remote_chip_id) {
        fprintf(stderr,
                "ttsim_bm: %s: the topology links eth%u to chip %u but eth%u "
                "to chip %u; a cable goes to one chip\n",
                l->name().c_str(), tiles[0], first.remote_chip_id, tile,
                peer.remote_chip_id);
        return false;
      }
      tile_link[tile] = l.get();
      tile_lane[tile] = static_cast<uint8_t>(lane);
    }
  }
  for (uint32_t tile = 0; tile < kMaxEthTiles; tile++) {
    if (topo.peers[tile].connected && tile_link[tile] == nullptr) {
      fprintf(stderr,
              "ttsim_bm: the topology links eth%u to chip %u, but no --link "
              "has eth%u\n",
              tile, topo.peers[tile].remote_chip_id, tile);
      return false;
    }
  }
  return true;
}

/** Establish the PCIe interface (if any) and the links, all at once: a single
 * shared memory pool, and no interface waits for another to come up. Then check
 * that each link goes where the topology says. */
bool InitSimBricks(const std::string &pcie_url,
                   struct SimbricksProtoPcieDevIntro *di,
                   const ChipTopology &topo) {
  std::vector<struct SimBricksBaseIfEstablishData> estd;
  std::vector<const char *> urls;

  struct SimbricksProtoPcieHostIntro host_intro;
  if (have_pcie) {
    /* SimbricksParametersEstablish starts from the params already in the base
     * interface and overrides them with what the url specifies. */
    SimbricksPcieIfDefaultParams(&pcie_if.base.params);

    struct SimBricksBaseIfEstablishData d;
    memset(&d, 0, sizeof(d));
    d.base_if = &pcie_if.base;
    d.tx_intro = di;
    d.tx_intro_len = sizeof(*di);
    d.rx_intro = &host_intro;
    d.rx_intro_len = sizeof(host_intro);
    estd.push_back(d);
    urls.push_back(pcie_url.c_str());
  }
  size_t first_link = estd.size();
  for (auto &l : links) {
    struct SimBricksBaseIfEstablishData d;
    l->PrepareEstablish(topo, di->pci_device_id, &d);
    estd.push_back(d);
    urls.push_back(l->url().c_str());
  }

  if (SimbricksParametersEstablish(estd.data(), urls.data(), estd.size(),
                                   &shm_pool, nullptr) != 0) {
    fprintf(stderr, "ttsim_bm: establishing the SimBricks interfaces failed\n");
    return false;
  }
  /* From here on, exiting tells the peer chips, so a chip that refuses a link
   * below does not leave the far end waiting. */
  atexit(TerminateLinks);

  bool ok = true;
  for (size_t i = 0; i < links.size(); i++) {
    std::string err;
    if (!links[i]->CheckPeer(di->pci_device_id,
                             estd[first_link + i].rx_intro_len, &err)) {
      fprintf(stderr, "ttsim_bm: %s\n", err.c_str());
      ok = false;
    }
  }
  if (!ok) {
    return false;
  }

  if (have_pcie) {
    is_sync = SimbricksBaseIfSyncEnabled(&pcie_if.base);
    (is_sync ? any_sync : any_unsync) = true;

    /* Cap DMA sub-operations at what actually fits in a message payload. */
    size_t payload = SimbricksPcieIfD2HOutMsgLen(&pcie_if) -
                     sizeof(struct SimbricksProtoPcieD2HWrite);
    if (payload < max_dma_chunk) {
      max_dma_chunk = static_cast<uint32_t>(payload);
    }

    fprintf(stderr,
            "ttsim_bm: PCIe link up (sync=%s, latency=%" PRIu64
            " ps, sync_interval=%" PRIu64 " ps, max dma chunk=%u B)\n",
            is_sync ? "on" : "off", pcie_if.base.params.link_latency,
            pcie_if.base.params.sync_interval, max_dma_chunk);
  }
  for (size_t i = 0; i < links.size(); i++) {
    TTLink &l = *links[i];
    (l.sync() ? any_sync : any_unsync) = true;
    const struct SimbricksBaseIf *b = estd[first_link + i].base_if;
    const EthPeerArgs &p = topo.peers[l.tiles()[0]];
    fprintf(stderr,
            "ttsim_bm: %s up to chip %u (sync=%s, latency=%" PRIu64
            " ps, sync_interval=%" PRIu64 " ps)\n",
            l.name().c_str(), p.remote_chip_id, l.sync() ? "on" : "off",
            b->params.link_latency, b->params.sync_interval);
  }
  return true;
}

/******************************************************************************/
/* Entry point */

struct Options {
  std::string url; /* empty: no host PCIe link */
  std::string lib_path;
  std::string topology_path;
  std::vector<std::string> link_specs;
  uint64_t start_tick = 0;
  uint64_t clock_freq_mhz = 1000;
};

/* Appended to cxxopts' help. The positional arguments are kept in a group that
 * is never printed, since cxxopts would list them as `--url arg`. */
const char kPositionalHelp[] =
    "\n"
    " Positional arguments:\n"
    "  PCI-PARAMS-URL            SimBricks PCIe interface parameters, e.g.\n"
    "                            listen:<sock>:<shm>:sync=<bool>:latency=<ps>"
    ":sync_interval=<ps>\n"
    "                            Optional with --link: a chip without a host "
    "link\n"
    "  START-TICK                Initial simulation time in picoseconds "
    "(default: 0);\n"
    "                            without PCI-PARAMS-URL, give it as "
    "--start-tick\n";

/** Parse the command line into `o` and the tuning globals. --help prints the
 * help text and exits; an error prints a diagnostic and the help text to stderr
 * and returns false. */
bool ParseOptions(int argc, char *argv[], struct Options *o) {
  cxxopts::Options options("simb_ttsim_bm",
                           "SimBricks PCIe adapter for Tenstorrent's ttsim.");
  options.positional_help("[PCI-PARAMS-URL [START-TICK]]");

  // clang-format off
  options.add_options()
      ("lib", "Path to libttsim.so (required)",
       cxxopts::value<std::string>(), "PATH")
      ("clock-freq-mhz", "Device clock frequency in MHz",
       cxxopts::value<uint64_t>()->default_value("1000"), "N")
      ("max-batch-clocks", "Upper bound on clock steps per libttsim_clock "
       "call", cxxopts::value<uint32_t>()->default_value("500"), "N")
      ("bar4-size", "Override the chip's BAR4 size, in bytes",
       cxxopts::value<uint64_t>(), "N")
      ("progress-secs", "Seconds between progress lines, 0 to disable",
       cxxopts::value<double>()->default_value("10"), "S")
      ("topology", "The chip's identity and eth peers, for a topology-free "
       "libttsim build (wh_dist, bh_dist)", cxxopts::value<std::string>(),
       "FILE")
      ("link", "An eth cable to another chip: this chip's eth tiles on it in "
       "lane order, and its SimBricks parameters, e.g. 8,9=listen:<sock>:<shm>"
       ". Repeatable; needs --topology",
       cxxopts::value<std::string>(), "TILES=URL")
      ("h,help", "Print this help and exit");
  options.add_options("positional")
      ("url", "", cxxopts::value<std::string>())
      ("start-tick", "", cxxopts::value<uint64_t>()->default_value("0"));
  // clang-format on
  options.parse_positional({"url", "start-tick"});

  std::string error;
  try {
    cxxopts::ParseResult r = options.parse(argc, argv);

    if (r.count("help")) {
      fprintf(stdout, "%s%s", options.help({""}).c_str(), kPositionalHelp);
      exit(0);
    }

    /* cxxopts keeps only the last value of a repeated option. */
    for (const cxxopts::KeyValue &kv : r.arguments()) {
      if (kv.key() == "link") {
        o->link_specs.push_back(kv.value());
      }
    }

    if (!r.unmatched().empty()) {
      error = "unexpected argument '" + r.unmatched().front() + "'";
    } else if (!r.count("url") && o->link_specs.empty()) {
      error = "a PCI parameters url or a --link is required";
    } else if (!o->link_specs.empty() && !r.count("topology")) {
      error = "--link needs --topology";
    } else if (!r.count("lib")) {
      error = "--lib is required";
    } else {
      if (r.count("url")) {
        o->url = r["url"].as<std::string>();
      }
      if (r.count("topology")) {
        o->topology_path = r["topology"].as<std::string>();
      }
      o->lib_path = r["lib"].as<std::string>();
      o->start_tick = r["start-tick"].as<uint64_t>();
      o->clock_freq_mhz = r["clock-freq-mhz"].as<uint64_t>();
      max_batch_clocks = r["max-batch-clocks"].as<uint32_t>();
      if (r.count("bar4-size")) {
        bar4_size_override = r["bar4-size"].as<uint64_t>();
      }
      progress_interval = r["progress-secs"].as<double>();

      if (o->clock_freq_mhz == 0) {
        error = "--clock-freq-mhz must be non-zero";
      } else if (max_batch_clocks == 0) {
        error = "--max-batch-clocks must be non-zero";
      } else if (!(progress_interval >= 0.0)) {
        error = "--progress-secs must not be negative";
      }
    }
  } catch (const cxxopts::exceptions::exception &e) {
    /* Unknown options, missing values, malformed or out-of-range numbers. */
    error = e.what();
  }

  if (!error.empty()) {
    fprintf(stderr, "ttsim_bm: %s\n\n%s%s", error.c_str(),
            options.help({""}).c_str(), kPositionalHelp);
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char *argv[]) {
  struct Options opts;
  if (!ParseOptions(argc, argv, &opts)) {
    return 1;
  }

  ps_per_clock = 1000000ull / opts.clock_freq_mhz;
  if (ps_per_clock == 0) {
    ps_per_clock = 1;
  }
  main_time = opts.start_tick;

  have_pcie = !opts.url.empty();

  if (!LibTtsimLoad(&lib, opts.lib_path.c_str())) {
    return 1;
  }

  /* Whether the build is topology-free is libttsim's to check: it refuses a
   * topology for a compiled-in system, and init without one. */
  bool runtime_topology = !opts.topology_path.empty();
  ChipTopology topo;
  memset(&topo, 0, sizeof(topo));
  if (runtime_topology && !LibTtsimHasTopologyApi(&lib)) {
    fprintf(stderr,
            "ttsim_bm: --topology needs a topology-free build (wh_dist, "
            "bh_dist), but '%s' predates them\n",
            opts.lib_path.c_str());
    return 1;
  }
  if (runtime_topology) {
    std::string err;
    if (!ParseTopologyFile(opts.topology_path.c_str(), &topo, &err)) {
      fprintf(stderr, "ttsim_bm: %s\n", err.c_str());
      return 1;
    }
    if (have_pcie && !topo.identity.pcie) {
      fprintf(stderr,
              "ttsim_bm: the topology says chip %u has no host PCIe link, but "
              "a PCI parameters url was given\n",
              topo.identity.chip_id);
      return 1;
    }
  }

  for (const std::string &spec : opts.link_specs) {
    std::unique_ptr<TTLink> l(new TTLink());
    std::string err;
    if (!TTLink::Parse(spec, l.get(), &err)) {
      fprintf(stderr, "ttsim_bm: %s\n", err.c_str());
      return 1;
    }
    links.push_back(std::move(l));
  }

  /* Order is mandated by the ABI: topology and callbacks must be set before
   * init, and config space may only be read once the simulator is running.
   * libttsim checks the topology's values; SetupLinks the cables against it. */
  if (runtime_topology) {
    ApplyTopology(lib, topo);
    lib.set_eth_callbacks(EthTxData, EthTxRegWr);
    if (!SetupLinks(topo)) {
      return 1;
    }
  }
  lib.set_pci_dma_mem_callbacks(DmaMemRead, DmaMemWrite);
  lib.init();

  /* Without a host link, the intro still provides the PCI device id the links
   * check. */
  struct SimbricksProtoPcieDevIntro di;
  if (!SetupIntro(&di)) {
    return 1;
  }
  if (!InitSimBricks(opts.url, &di, topo)) {
    return 1;
  }
  link_up = true;
  signal(SIGINT, StopOnSigint);

  RunLoop();
  TerminateLinks();

  fprintf(stderr,
          "ttsim_bm: MMIO READS = %" PRIu64 "\n"
          "ttsim_bm: MMIO WRITES = %" PRIu64 " (%" PRIu64 " posted)\n"
          "ttsim_bm: DMA READS = %" PRIu64 "\n"
          "ttsim_bm: DMA WRITES = %" PRIu64 "\n"
          "ttsim_bm: CLOCK STEPS = %" PRIu64 "\n"
          "ttsim_bm: final time = %" PRIu64 " ps\n",
          stat_mmio_reads, stat_mmio_writes, stat_mmio_writes_posted,
          stat_dma_reads, stat_dma_writes, stat_clocks, main_time);
  for (auto &l : links) {
    const TTLinkStats &st = l->stats();
    fprintf(stderr,
            "ttsim_bm: %s: TX %" PRIu64 " data (%" PRIu64 " B), %" PRIu64
            " reg writes; RX %" PRIu64 " data (%" PRIu64 " B), %" PRIu64
            " reg writes\n",
            l->name().c_str(), st.tx_data, st.tx_data_bytes, st.tx_reg_wr,
            st.rx_data, st.rx_data_bytes, st.rx_reg_wr);
  }
  if (!links.empty()) {
    fprintf(stderr, "ttsim_bm: ETH SENDS WAITING FOR QUEUE ROOM = %" PRIu64
            "\n", stat_link_waits);
  }

  lib.exit();
  LibTtsimUnload(&lib);
  return 0;
}
