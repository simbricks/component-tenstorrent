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
 * TTLink: a SimBricks protocol for the eth cable between two Tenstorrent chips,
 * each simulated by its own ttsim process.
 *
 * It carries ttsim's eth traffic, not Ethernet frames: data written into the
 * peer eth tile's SRAM, and 32-bit writes to the peer eth tile's registers. A
 * cable bundles one or more eth tiles of each chip (lanes); lane i at one end
 * is lane i at the other. The protocol is symmetric, so both directions use
 * the same messages, and either end may be the listener.
 */

#ifndef TTSIM_BM_TTLINK_PROTO_H_
#define TTSIM_BM_TTLINK_PROTO_H_

#include <stdint.h>

#ifdef __cplusplus
/* Must precede the extern "C" block: the SimBricks headers reach <atomic>
 * through this, and templates cannot have C linkage. */
#include <simbricks/base/cxxatomicfix.h>
extern "C" {
#endif
#include <simbricks/base/generic.h>
#include <simbricks/base/if.h>
#include <simbricks/base/proto.h>
#ifdef __cplusplus
}
#endif

/** Upper layer protocol id: "TTLK" read as a little-endian 32-bit word. */
#define SIMBRICKS_PROTO_ID_TTLINK 0x4B4C5454

#define SIMBRICKS_PROTO_TTLINK_VERSION 1

/** Most eth tiles a chip has (Wormhole: 16, Blackhole: 14). */
#define SIMBRICKS_PROTO_TTLINK_MAX_LANES 16

/** Queue entry size. Small enough that the SimBricks sockets proxy, which
 * batches 128 KiB, carries 8 entries per batch. A larger eth transfer is split
 * over several DATA messages. */
#define SIMBRICKS_PROTO_TTLINK_ENTRY_SIZE (16 * 1024)
#define SIMBRICKS_PROTO_TTLINK_NUM_ENTRIES 512

/** Exchanged by both ends when the link is established, so each end can check
 * that the cable goes where its configuration says. Each end also says what it
 * expects at the far end, so a mistake in either end's configuration is
 * refused by both ends. */
struct SimbricksProtoTTLinkIntro {
  /** SIMBRICKS_PROTO_TTLINK_VERSION */
  uint32_t version;
  /** PCI device id of the sender's chip model; both ends must match. */
  uint16_t pci_device_id;
  /** Whether the sender's chip has a host PCIe link. */
  uint8_t pcie;
  /** Lanes of the cable, at most SIMBRICKS_PROTO_TTLINK_MAX_LANES. */
  uint8_t num_lanes;
  /** The sender's chip id within its system. */
  uint32_t chip_id;
  /** The sender's eth tile behind each lane. */
  uint8_t lane_tiles[SIMBRICKS_PROTO_TTLINK_MAX_LANES];
  /** The chip id, PCIe flag and per-lane eth tiles the sender expects at the
   * far end. */
  uint32_t peer_chip_id;
  uint8_t peer_pcie;
  uint8_t peer_lane_tiles[SIMBRICKS_PROTO_TTLINK_MAX_LANES];
} __attribute__((packed));

/** Data written into the peer's eth tile SRAM at dest_addr. */
#define SIMBRICKS_PROTO_TTLINK_MSG_DATA 0x40
/** A 32-bit write to the peer's eth tile register dest_addr. */
#define SIMBRICKS_PROTO_TTLINK_MSG_REG_WR 0x41

struct SimbricksProtoTTLinkData {
  uint32_t dest_addr;
  uint32_t len;
  uint8_t lane;
  uint8_t pad[39];
  uint64_t timestamp;
  uint8_t pad_[7];
  uint8_t own_type;
  uint8_t data[];
} __attribute__((packed));
SIMBRICKS_PROTO_MSG_SZCHECK(struct SimbricksProtoTTLinkData);

struct SimbricksProtoTTLinkRegWr {
  uint32_t dest_addr;
  uint32_t data;
  uint8_t lane;
  uint8_t pad[39];
  uint64_t timestamp;
  uint8_t pad_[7];
  uint8_t own_type;
} __attribute__((packed));
SIMBRICKS_PROTO_MSG_SZCHECK(struct SimbricksProtoTTLinkRegWr);

union SimbricksProtoTTLink {
  union SimbricksProtoBaseMsg base;
  struct SimbricksProtoTTLinkData data;
  struct SimbricksProtoTTLinkRegWr reg_wr;
} __attribute__((packed));
SIMBRICKS_PROTO_MSG_SZCHECK(union SimbricksProtoTTLink);

struct SimbricksTTLinkIf {
  struct SimbricksBaseIf base;
};

SIMBRICKS_BASEIF_GENERIC(SimbricksTTLinkIf, SimbricksProtoTTLink,
                         SimbricksTTLinkIf);

/** Queue shape of a TTLink. The listener's parameters decide it, and either
 * end may listen, so both ends must start from these. */
static inline void SimbricksTTLinkIfDefaultParams(
    struct SimbricksBaseIfParams *params) {
  SimbricksBaseIfDefaultParams(params);
  params->in_entries_size = params->out_entries_size =
      SIMBRICKS_PROTO_TTLINK_ENTRY_SIZE;
  params->in_num_entries = params->out_num_entries =
      SIMBRICKS_PROTO_TTLINK_NUM_ENTRIES;
  params->upper_layer_proto = SIMBRICKS_PROTO_ID_TTLINK;
}

#endif  // TTSIM_BM_TTLINK_PROTO_H_
