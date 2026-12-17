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

#include "ttlink.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace {

std::string JoinTiles(const uint32_t *tiles, size_t n) {
  std::string s;
  for (size_t i = 0; i < n; i++) {
    s += (i ? ",eth" : "eth") + std::to_string(tiles[i]);
  }
  return s;
}

/** One end of a cable as an intro or a topology describes it, so two
 * descriptions compare as strings and a mismatch prints as both. */
template <typename Tile>
std::string DescribeEnd(uint32_t chip_id, uint32_t pcie, const Tile *tiles,
                        size_t n) {
  uint32_t t[kMaxEthTiles];
  for (size_t i = 0; i < n && i < kMaxEthTiles; i++) {
    t[i] = tiles[i];
  }
  return "chip " + std::to_string(chip_id) + " (pcie=" + std::to_string(pcie) +
         ") " + JoinTiles(t, n < kMaxEthTiles ? n : kMaxEthTiles);
}

[[noreturn]] void Malformed(const std::string &name, const char *what,
                            unsigned a, unsigned b) {
  fprintf(stderr, "ttsim_bm: %s: malformed %s message (%u, %u)\n",
          name.c_str(), what, a, b);
  exit(1);
}

}  // namespace

bool TTLink::Parse(const std::string &spec, TTLink *link, std::string *err) {
  size_t eq = spec.find('=');
  if (eq == std::string::npos || eq == 0 || eq + 1 == spec.size()) {
    *err = "--link '" + spec + "': expected TILES=URL";
    return false;
  }

  link->tiles_.clear();
  std::string tiles = spec.substr(0, eq);
  for (size_t pos = 0;;) {
    size_t comma = tiles.find(',', pos);
    std::string t = tiles.substr(
        pos, comma == std::string::npos ? std::string::npos : comma - pos);
    if (t.empty() || t.size() > 2 ||
        t.find_first_not_of("0123456789") != std::string::npos ||
        std::stoul(t) >= kMaxEthTiles) {
      *err = "--link '" + spec + "': '" + t + "' is not an eth tile (0.." +
             std::to_string(kMaxEthTiles - 1) + ")";
      return false;
    }
    uint32_t tile = static_cast<uint32_t>(std::stoul(t));
    for (uint32_t other : link->tiles_) {
      if (other == tile) {
        *err = "--link '" + spec + "': eth tile " + t + " given twice";
        return false;
      }
    }
    link->tiles_.push_back(tile);
    if (comma == std::string::npos) {
      break;
    }
    pos = comma + 1;
  }

  link->url_ = spec.substr(eq + 1);
  link->name_ = "link " + JoinTiles(link->tiles_.data(), link->tiles_.size());
  return true;
}

void TTLink::PrepareEstablish(const ChipTopology &topo, uint16_t pci_device_id,
                              struct SimBricksBaseIfEstablishData *estd) {
  memset(&if_, 0, sizeof(if_));
  /* SimbricksParametersEstablish starts from these and applies the url. */
  SimbricksTTLinkIfDefaultParams(&if_.base.params);

  memset(&tx_intro_, 0, sizeof(tx_intro_));
  tx_intro_.version = SIMBRICKS_PROTO_TTLINK_VERSION;
  tx_intro_.pci_device_id = pci_device_id;
  tx_intro_.pcie = topo.identity.pcie ? 1 : 0;
  tx_intro_.num_lanes = static_cast<uint8_t>(tiles_.size());
  tx_intro_.chip_id = topo.identity.chip_id;
  const EthPeerArgs &p0 = topo.peers[tiles_[0]];
  tx_intro_.peer_chip_id = p0.remote_chip_id;
  tx_intro_.peer_pcie = p0.remote_pcie ? 1 : 0;
  for (size_t i = 0; i < tiles_.size(); i++) {
    tx_intro_.lane_tiles[i] = static_cast<uint8_t>(tiles_[i]);
    tx_intro_.peer_lane_tiles[i] =
        static_cast<uint8_t>(topo.peers[tiles_[i]].remote_eth_tile);
  }
  memset(&rx_intro_, 0, sizeof(rx_intro_));

  memset(estd, 0, sizeof(*estd));
  estd->base_if = &if_.base;
  estd->tx_intro = &tx_intro_;
  estd->tx_intro_len = sizeof(tx_intro_);
  estd->rx_intro = &rx_intro_;
  estd->rx_intro_len = sizeof(rx_intro_);
}

bool TTLink::CheckPeer(uint16_t pci_device_id, size_t rx_intro_len,
                       std::string *err) const {
  const SimbricksProtoTTLinkIntro &r = rx_intro_;
  if (rx_intro_len != sizeof(r) || r.version != SIMBRICKS_PROTO_TTLINK_VERSION) {
    *err = name_ + ": the far end speaks another TTLink version (" +
           std::to_string(rx_intro_len) + "-byte intro, version " +
           std::to_string(r.version) + "; this end: " +
           std::to_string(sizeof(r)) + ", " +
           std::to_string(SIMBRICKS_PROTO_TTLINK_VERSION) + ")";
    return false;
  }
  if (r.pci_device_id != pci_device_id) {
    char buf[128];
    snprintf(buf, sizeof(buf),
             ": the far end is another chip model (PCI device id 0x%04x, "
             "this chip 0x%04x)",
             r.pci_device_id, pci_device_id);
    *err = name_ + buf;
    return false;
  }

  /* What the far end is, against what this end's topology expects there. */
  const SimbricksProtoTTLinkIntro &t = tx_intro_;
  std::string far = DescribeEnd(r.chip_id, r.pcie, r.lane_tiles, r.num_lanes);
  std::string far_want =
      DescribeEnd(t.peer_chip_id, t.peer_pcie, t.peer_lane_tiles, t.num_lanes);
  if (far != far_want) {
    *err = name_ + " is miswired: the far end is " + far +
           ", but the topology says " + far_want;
    return false;
  }

  /* What this end is, against what the far end's topology expects here. */
  std::string here = DescribeEnd(t.chip_id, t.pcie, t.lane_tiles, t.num_lanes);
  std::string here_want =
      DescribeEnd(r.peer_chip_id, r.peer_pcie, r.peer_lane_tiles, r.num_lanes);
  if (here != here_want) {
    *err = name_ + " is miswired: this end is " + here +
           ", but the far end's topology says " + here_want;
    return false;
  }
  return true;
}

void TTLink::Drain() {
  volatile union SimbricksProtoTTLink *msg;
  while ((msg = SimbricksTTLinkIfInPoll(&if_, UINT64_MAX)) != nullptr) {
    uint8_t type = SimbricksTTLinkIfInType(&if_, msg);
    switch (type) {
      case SIMBRICKS_PROTO_TTLINK_MSG_DATA: {
        uint32_t len = msg->data.len;
        uint8_t lane = msg->data.lane;
        if (lane >= tiles_.size() ||
            len > if_.base.in_elen - sizeof(struct SimbricksProtoTTLinkData)) {
          Malformed(name_, "DATA", lane, len);
        }
        TTLinkRxMsg m;
        m.ts = msg->data.timestamp;
        m.type = type;
        m.lane = lane;
        m.dest_addr = msg->data.dest_addr;
        m.reg_data = 0;
        m.data.resize(len);
        memcpy(m.data.data(), (const void *)msg->data.data, len);
        rx_q_.push_back(std::move(m));
        stats_.rx_data++;
        stats_.rx_data_bytes += len;
        break;
      }

      case SIMBRICKS_PROTO_TTLINK_MSG_REG_WR: {
        uint8_t lane = msg->reg_wr.lane;
        if (lane >= tiles_.size()) {
          Malformed(name_, "REG_WR", lane, 0);
        }
        TTLinkRxMsg m;
        m.ts = msg->reg_wr.timestamp;
        m.type = type;
        m.lane = lane;
        m.dest_addr = msg->reg_wr.dest_addr;
        m.reg_data = msg->reg_wr.data;
        rx_q_.push_back(std::move(m));
        stats_.rx_reg_wr++;
        break;
      }

      case SIMBRICKS_PROTO_MSG_TYPE_SYNC:
        break;

      case SIMBRICKS_PROTO_MSG_TYPE_TERMINATE:
        /* InPoll has marked the interface terminated. */
        break;

      default:
        fprintf(stderr, "ttsim_bm: %s: unknown message type 0x%x\n",
                name_.c_str(), type);
        exit(1);
    }
    SimbricksTTLinkIfInDone(&if_, msg);
  }
}

void TTLink::Discard() {
  volatile union SimbricksProtoTTLink *msg;
  while ((msg = SimbricksTTLinkIfInPoll(&if_, UINT64_MAX)) != nullptr) {
    SimbricksTTLinkIfInDone(&if_, msg);
  }
}

uint64_t TTLink::InDeadline(bool pending) {
  uint64_t d = SimbricksTTLinkIfInTimestamp(&if_);
  if (pending && !rx_q_.empty() && rx_q_.front().ts < d) {
    d = rx_q_.front().ts;
  }
  return d;
}

void TTLink::Deliver(const LibTtsim &lib, uint64_t now) {
  bool synced = sync();
  /* A libttsim call below may send on this or another link and so drain this
   * one: push_back onto rx_q_ leaves the reference to the front valid. */
  while (!rx_q_.empty() && (!synced || rx_q_.front().ts <= now)) {
    const TTLinkRxMsg &m = rx_q_.front();
    uint32_t tile = tiles_[m.lane];
    if (m.type == SIMBRICKS_PROTO_TTLINK_MSG_DATA) {
      lib.eth_rx_data(tile, m.dest_addr, m.data.data(),
                      static_cast<uint32_t>(m.data.size()));
    } else {
      lib.eth_rx_reg_wr(tile, m.dest_addr, m.reg_data);
    }
    rx_q_.pop_front();
  }
}

uint32_t TTLink::max_data_chunk() const {
  size_t payload =
      if_.base.out_elen - sizeof(struct SimbricksProtoTTLinkData);
  return static_cast<uint32_t>(payload & ~static_cast<size_t>(15));
}

bool TTLink::TrySendData(uint64_t now, uint8_t lane, uint32_t dest_addr,
                         const void *src, uint32_t len) {
  volatile union SimbricksProtoTTLink *msg =
      SimbricksTTLinkIfOutAlloc(&if_, now);
  if (msg == nullptr) {
    return false;
  }
  msg->data.dest_addr = dest_addr;
  msg->data.len = len;
  msg->data.lane = lane;
  memcpy((void *)msg->data.data, src, len);
  SimbricksTTLinkIfOutSend(&if_, msg, SIMBRICKS_PROTO_TTLINK_MSG_DATA);
  stats_.tx_data++;
  stats_.tx_data_bytes += len;
  return true;
}

bool TTLink::TrySendRegWr(uint64_t now, uint8_t lane, uint32_t dest_addr,
                          uint32_t data) {
  volatile union SimbricksProtoTTLink *msg =
      SimbricksTTLinkIfOutAlloc(&if_, now);
  if (msg == nullptr) {
    return false;
  }
  msg->reg_wr.dest_addr = dest_addr;
  msg->reg_wr.data = data;
  msg->reg_wr.lane = lane;
  SimbricksTTLinkIfOutSend(&if_, msg, SIMBRICKS_PROTO_TTLINK_MSG_REG_WR);
  stats_.tx_reg_wr++;
  return true;
}

bool TTLink::TrySendTerminate(uint64_t now) {
  volatile union SimbricksProtoTTLink *msg =
      SimbricksTTLinkIfOutAlloc(&if_, now);
  if (msg == nullptr) {
    return false;
  }
  SimbricksTTLinkIfOutSend(&if_, msg, SIMBRICKS_PROTO_MSG_TYPE_TERMINATE);
  return true;
}
