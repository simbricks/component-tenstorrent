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
 * One eth cable from this chip to another chip's ttsim process: a SimBricks
 * TTLink interface (ttlink_proto.h), plus the messages received over it that
 * libttsim has not been handed yet.
 *
 * Receiving and delivering are separate steps. Drain() empties the incoming
 * queue into a deferred queue whatever the messages' timestamps, and never calls
 * into libttsim, so it is safe from inside a libttsim call (a DMA or eth send in
 * progress). Deliver() hands due messages to libttsim, so it may only be called
 * with no libttsim call on the stack.
 *
 * Draining eagerly is what keeps two chips from deadlocking: a chip waiting for
 * room in its outgoing queue keeps draining its incoming ones, so its peer,
 * which may be waiting the same way, always gets room eventually.
 */

#ifndef TTSIM_BM_TTLINK_H_
#define TTSIM_BM_TTLINK_H_

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "libttsim_abi.h"
#include "topology.h"
#include "ttlink_proto.h"

/** A message received over a link, held until it is due. */
struct TTLinkRxMsg {
  uint64_t ts;
  uint8_t type; /* SIMBRICKS_PROTO_TTLINK_MSG_* */
  uint8_t lane;
  uint32_t dest_addr;
  uint32_t reg_data;         /* REG_WR */
  std::vector<uint8_t> data; /* DATA */
};

struct TTLinkStats {
  uint64_t tx_data = 0, tx_data_bytes = 0, tx_reg_wr = 0;
  uint64_t rx_data = 0, rx_data_bytes = 0, rx_reg_wr = 0;
};

class TTLink {
 public:
  /** Parse a --link argument: TILES=URL, where TILES lists this chip's eth
   * tiles behind the cable in lane order, separated by commas. */
  static bool Parse(const std::string &spec, TTLink *link, std::string *err);

  const std::vector<uint32_t> &tiles() const {
    return tiles_;
  }
  const std::string &url() const {
    return url_;
  }
  /** For diagnostics, e.g. "link eth8,9". */
  const std::string &name() const {
    return name_;
  }

  /** Set up the interface and the intro this end sends, and fill in `estd`
   * for SimbricksParametersEstablish. The object must not move afterwards.
   * The caller has checked that every lane has a peer in `topo`, all on one
   * chip. */
  void PrepareEstablish(const ChipTopology &topo, uint16_t pci_device_id,
                        struct SimBricksBaseIfEstablishData *estd);

  /** After establishing: check that the far end is the same chip model, that
   * it is the chip and eth tiles the topology given to PrepareEstablish says
   * this cable goes to, and that its own configuration agrees about this end.
   * `rx_intro_len` is what SimbricksParametersEstablish received. */
  bool CheckPeer(uint16_t pci_device_id, size_t rx_intro_len,
                 std::string *err) const;

  bool sync() {
    return SimbricksBaseIfSyncEnabled(&if_.base);
  }
  bool terminated() {
    return SimbricksBaseIfInTerminated(&if_.base);
  }
  bool has_pending() const {
    return !rx_q_.empty();
  }

  /** Move every incoming message into the deferred queue. Never calls into
   * libttsim. */
  void Drain();
  /** Free every incoming message unread, to make room for a peer that may be
   * waiting to send while this end shuts down. */
  void Discard();

  /** Synchronized links only: the time up to which the peer has promised to
   * send nothing more. With `pending`, the earliest undelivered message counts
   * too: the deadline for delivering it on time. */
  uint64_t InDeadline(bool pending);

  /** Hand libttsim the messages due at `now`; all of them if the link is not
   * synchronized. No libttsim call may be on the stack. */
  void Deliver(const LibTtsim &lib, uint64_t now);

  /** Largest payload of one DATA message: a multiple of 16, since libttsim
   * takes eth data in 16-byte units. */
  uint32_t max_data_chunk() const;

  /** Send one message stamped `now`; false if the outgoing queue is full. */
  bool TrySendData(uint64_t now, uint8_t lane, uint32_t dest_addr,
                   const void *src, uint32_t len);
  bool TrySendRegWr(uint64_t now, uint8_t lane, uint32_t dest_addr,
                    uint32_t data);
  bool TrySendTerminate(uint64_t now);

  /** Send a sync message if one is due; false if it is due but the outgoing
   * queue is full, so the caller retries later. */
  bool OutSync(uint64_t now) {
    return SimbricksTTLinkIfOutSync(&if_, now) == 0;
  }
  uint64_t OutNextSync() {
    return SimbricksTTLinkIfOutNextSync(&if_);
  }

  const TTLinkStats &stats() const {
    return stats_;
  }

 private:
  std::vector<uint32_t> tiles_;
  std::string url_;
  std::string name_;

  struct SimbricksTTLinkIf if_;
  struct SimbricksProtoTTLinkIntro tx_intro_;
  struct SimbricksProtoTTLinkIntro rx_intro_;

  std::deque<TTLinkRxMsg> rx_q_;
  TTLinkStats stats_;
};

#endif  // TTSIM_BM_TTLINK_H_
