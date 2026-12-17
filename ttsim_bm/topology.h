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
 * A chip's topology file: its identity within its system and the far end of
 * each of its eth tiles' links, for a topology-free libttsim build (*_dist).
 *
 * One line per libttsim call that configures the chip, its arguments as
 * name=value pairs in the API's order (ttsim/docs/libttsim_api.md):
 *
 *   chip_identity chip_id=.. board_id=.. asic_location=.. harvesting_mask=..
 *       pcie=.. pcie_usage=.. mesh_x=.. mesh_y=.. routing_disabled=..
 *   eth_peer eth_tile=.. remote_chip_id=.. remote_eth_tile=..
 *       remote_board_id=.. remote_asic_location=.. remote_mesh_x=..
 *       remote_mesh_y=.. remote_pcie=.. remote_logical_eth_id=..
 */

#ifndef TTSIM_BM_TOPOLOGY_H_
#define TTSIM_BM_TOPOLOGY_H_

#include <cstdint>
#include <string>

#include "libttsim_abi.h"
#include "ttlink_proto.h"

constexpr uint32_t kMaxEthTiles = SIMBRICKS_PROTO_TTLINK_MAX_LANES;

struct ChipIdentityArgs {
  uint32_t chip_id;
  uint64_t board_id;
  uint32_t asic_location;
  uint32_t harvesting_mask;
  uint32_t pcie;
  uint32_t pcie_usage;
  uint32_t mesh_x;
  uint32_t mesh_y;
  uint32_t routing_disabled;
};

struct EthPeerArgs {
  bool connected;
  uint32_t remote_chip_id;
  uint32_t remote_eth_tile;
  uint64_t remote_board_id;
  uint32_t remote_asic_location;
  uint32_t remote_mesh_x;
  uint32_t remote_mesh_y;
  uint32_t remote_pcie;
  uint32_t remote_logical_eth_id;
};

struct ChipTopology {
  ChipIdentityArgs identity;
  EthPeerArgs peers[kMaxEthTiles]; /* indexed by eth tile */
};

/** Parse the topology file at `path`. Returns false and sets `err` on a
 * malformed file, a missing chip_identity line or an eth tile listed twice;
 * libttsim checks the values themselves. */
bool ParseTopologyFile(const char *path, ChipTopology *topo, std::string *err);

/** Make the libttsim calls the topology describes. Must precede init. */
void ApplyTopology(const LibTtsim &lib, const ChipTopology &topo);

#endif  // TTSIM_BM_TOPOLOGY_H_
