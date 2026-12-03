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
 * SimBricks PCIe adapter for Tenstorrent's ttsim.
 *
 * Presents libttsim.so as a SimBricks PCIe device: forwards host MMIO into
 * libttsim_pci_mem_{rd,wr}_bytes, services libttsim's DMA callbacks out of the
 * host's memory, and drives simulated time with libttsim_clock.
 *
 * Two properties of libttsim shape the whole file:
 *
 * 1. It is not reentrant, so it is entered from exactly one place. PollPcie()
 *    never calls into it -- it copies MMIO requests into `mmio_q`, which
 *    DrainDeferredMmio() executes later, with no libttsim call on the stack.
 *
 * 2. Its DMA callbacks are synchronous, while SimBricks DMA is asynchronous.
 *    DmaPumpUntil() bridges that with a nested poll loop. Safe because libttsim
 *    chunks transfers at 4 KiB and issues them sequentially, so DMA callbacks
 *    never nest. They are issued both from libttsim_clock (a NoC access to the
 *    host window) and from an MMIO write to the BAR2 doorbell, so the pump has
 *    to work from inside any libttsim call.
 *
 * Corollary: an outgoing message slot must never be held across a libttsim
 * call. Slots are consumed in ring order, so a nested DMA sending slot N+1
 * while we hold an unsent slot N would deadlock the peer on N. Every path
 * completes its libttsim call into a local buffer first, then allocates a slot.
 */

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <string>

/* Must precede the extern "C" block: the SimBricks headers reach <atomic>
 * through this, and templates cannot have C linkage. */
#include <simbricks/base/cxxatomicfix.h>

extern "C" {
#include <simbricks/parser/parser.h>
#include <simbricks/pcie/if.h>
}

#include "cxxopts.h"
#include "libttsim_abi.h"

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

struct SimbricksPcieIf pcie_if;
struct SimbricksBaseIfSHMPool shm_pool;

/** Current simulation time, in picoseconds. */
uint64_t main_time = 0;
bool is_sync = false;
bool exiting = false;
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
  }
  return msg;
}

void SendPcieOut(volatile union SimbricksProtoPcieD2H *msg, uint8_t type) {
  SimbricksPcieIfD2HOutSend(&pcie_if, msg, type);
}

/******************************************************************************/
/* Time */

/** The next timestamp at which SimBricks needs our attention: either an
 * incoming message becomes due, or we owe the peer a sync message. Only
 * meaningful once the incoming queue has been polled dry, because
 * H2DInTimestamp is refreshed as a side effect of polling. */
uint64_t NextSimbricksDeadline() {
  uint64_t next_in = SimbricksPcieIfH2DInTimestamp(&pcie_if);
  uint64_t next_sync = SimbricksPcieIfD2HOutNextSync(&pcie_if);
  return next_in <= next_sync ? next_in : next_sync;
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

/** Drain the incoming queue. */
void PollPcieAll() {
  while (PollPcie()) {
  }
}

/******************************************************************************/
/* DMA: synchronous callbacks on top of asynchronous SimBricks messages */

/** Advance time and process messages until `slot` completes. Deliberately does
 * NOT drain `mmio_q` or run clocks: a libttsim call is on the stack. */
void DmaPumpUntil(struct DmaSlot *slot) {
  while (!slot->done) {
    while (SimbricksPcieIfD2HOutSync(&pcie_if, main_time)) {
    }

    PollPcieAll();
    if (slot->done) {
      break;
    }

    if (exiting) {
      /* We cannot unwind out of libttsim, and completing the transfer is now
       * impossible, so stop here rather than letting it consume junk. */
      fprintf(stderr,
              "ttsim_bm: peer terminated with a DMA in flight; exiting\n");
      exit(0);
    }

    uint64_t next_ts;
    if (is_sync) {
      next_ts = NextSimbricksDeadline();
      uint64_t cap = main_time + max_batch_clocks * ps_per_clock;
      if (next_ts > cap) {
        next_ts = cap;
      }
    } else {
      next_ts = main_time + max_batch_clocks * ps_per_clock;
    }
    if (next_ts > main_time) {
      main_time = next_ts;
    }
  }
}

void DmaMemRead(uint64_t paddr, void *dst, uint32_t size) {
  if (!link_up) {
    fprintf(stderr,
            "ttsim_bm: DMA read at paddr=0x%" PRIx64
            " before the SimBricks link was established\n",
            paddr);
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
  if (!link_up) {
    fprintf(stderr,
            "ttsim_bm: DMA write at paddr=0x%" PRIx64
            " before the SimBricks link was established\n",
            paddr);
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
 * iterations, and `max_batch_clocks` deliberately does not apply. Unsynchronized
 * there is no such horizon, and `max_batch_clocks` bounds how long an incoming
 * MMIO request may go unanswered.
 *
 * A DMA inside libttsim_clock advances main_time on its own via DmaPumpUntil,
 * so the final assignment takes the later of the two rather than adding to it. */
void RunClocks() {
  uint64_t start = main_time;
  uint64_t n;

  if (is_sync) {
    uint64_t deadline = NextSimbricksDeadline();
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
  } else {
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
  static uint64_t last_clocks = 0, last_mmio = 0, last_dma = 0;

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

  fprintf(stderr,
          "ttsim_bm: %6.2f MHz  %8.0f mmio/s  %7.0f dma/s   "
          "[dev %.3f ms, mmio %" PRIu64 ", dma %" PRIu64 "]\n",
          static_cast<double>(stat_clocks - last_clocks) / dt / 1e6,
          static_cast<double>(mmio - last_mmio) / dt,
          static_cast<double>(dma - last_dma) / dt,
          static_cast<double>(main_time) / 1e9, mmio, dma);

  last_t = now;
  last_clocks = stat_clocks;
  last_mmio = mmio;
  last_dma = dma;
}

/******************************************************************************/
/* Main loop */

void RunLoop() {
  uint32_t tick = 0;
  while (!exiting) {
    while (SimbricksPcieIfD2HOutSync(&pcie_if, main_time)) {
    }

    PollPcieAll();
    DrainDeferredMmio();
    RunClocks();

    /* Amortized: an iteration is only a few microseconds, and clock_gettime
     * every one of them would be a measurable fraction of it. */
    if (progress_interval > 0.0 && (++tick & 0xFFF) == 0) {
      ReportProgress();
    }

    if (SimbricksBaseIfInTerminated(&pcie_if.base)) {
      exiting = true;
    }
  }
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

bool InitSimBricks(const char *url, struct SimbricksProtoPcieDevIntro *di) {
  /* SimbricksParametersEstablish starts from the params already in the base
   * interface and overrides them with what the url specifies. */
  SimbricksPcieIfDefaultParams(&pcie_if.base.params);

  struct SimbricksProtoPcieHostIntro host_intro;
  struct SimBricksBaseIfEstablishData estd;
  memset(&estd, 0, sizeof(estd));
  estd.base_if = &pcie_if.base;
  estd.tx_intro = di;
  estd.tx_intro_len = sizeof(*di);
  estd.rx_intro = &host_intro;
  estd.rx_intro_len = sizeof(host_intro);

  if (SimbricksParametersEstablish(&estd, &url, 1, &shm_pool, nullptr) != 0) {
    fprintf(stderr, "ttsim_bm: SimbricksParametersEstablish failed for '%s'\n",
            url);
    return false;
  }

  is_sync = SimbricksBaseIfSyncEnabled(&pcie_if.base);

  /* Cap DMA sub-operations at what actually fits in a message payload. */
  size_t payload = SimbricksPcieIfD2HOutMsgLen(&pcie_if) -
                   sizeof(struct SimbricksProtoPcieD2HWrite);
  if (payload < max_dma_chunk) {
    max_dma_chunk = static_cast<uint32_t>(payload);
  }

  fprintf(stderr,
          "ttsim_bm: link up (sync=%s, latency=%" PRIu64
          " ps, sync_interval=%" PRIu64 " ps, max dma chunk=%u B)\n",
          is_sync ? "on" : "off", pcie_if.base.params.link_latency,
          pcie_if.base.params.sync_interval, max_dma_chunk);
  return true;
}

/******************************************************************************/
/* Entry point */

struct Options {
  std::string url;
  std::string lib_path;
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
    "  START-TICK                Initial simulation time in picoseconds "
    "(default: 0)\n";

/** Parse the command line into `o` and the tuning globals. --help prints the
 * help text and exits; an error prints a diagnostic and the help text to stderr
 * and returns false. */
bool ParseOptions(int argc, char *argv[], struct Options *o) {
  cxxopts::Options options("simb_ttsim_bm",
                           "SimBricks PCIe adapter for Tenstorrent's ttsim.");
  options.positional_help("PCI-PARAMS-URL [START-TICK]");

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

    if (!r.unmatched().empty()) {
      error = "unexpected argument '" + r.unmatched().front() + "'";
    } else if (!r.count("url")) {
      error = "a PCI parameters url is required";
    } else if (!r.count("lib")) {
      error = "--lib is required";
    } else {
      o->url = r["url"].as<std::string>();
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

  if (!LibTtsimLoad(&lib, opts.lib_path.c_str())) {
    return 1;
  }

  /* Order is mandated by the ABI: callbacks must be installed before init, and
   * config space may only be read once the simulator is running. */
  lib.set_pci_dma_mem_callbacks(DmaMemRead, DmaMemWrite);
  lib.init();

  struct SimbricksProtoPcieDevIntro di;
  if (!SetupIntro(&di)) {
    return 1;
  }
  if (!InitSimBricks(opts.url.c_str(), &di)) {
    return 1;
  }
  link_up = true;

  RunLoop();

  fprintf(stderr,
          "ttsim_bm: MMIO READS = %" PRIu64 "\n"
          "ttsim_bm: MMIO WRITES = %" PRIu64 " (%" PRIu64 " posted)\n"
          "ttsim_bm: DMA READS = %" PRIu64 "\n"
          "ttsim_bm: DMA WRITES = %" PRIu64 "\n"
          "ttsim_bm: CLOCK STEPS = %" PRIu64 "\n"
          "ttsim_bm: final time = %" PRIu64 " ps\n",
          stat_mmio_reads, stat_mmio_writes, stat_mmio_writes_posted,
          stat_dma_reads, stat_dma_writes, stat_clocks, main_time);

  lib.exit();
  LibTtsimUnload(&lib);
  return 0;
}
