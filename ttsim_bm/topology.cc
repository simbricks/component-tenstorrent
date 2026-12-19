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

#include "topology.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

namespace {

bool ParseU64(const std::string &s, uint64_t *out) {
  if (s.empty() || s[0] == '-' || s[0] == '+') {
    return false;
  }
  errno = 0;
  char *end = nullptr;
  unsigned long long v = strtoull(s.c_str(), &end, 0);
  if (errno != 0 || end == nullptr || *end != '\0') {
    return false;
  }
  *out = v;
  return true;
}

/** Parse the name=value tokens of one line, which must be exactly `names` in
 * that order. 32-bit values are range-checked by the caller's narrowing. */
bool ParseArgs(std::istringstream &in, const std::vector<const char *> &names,
               std::vector<uint64_t> *values, std::string *err) {
  values->clear();
  for (const char *name : names) {
    std::string token;
    if (!(in >> token)) {
      *err = std::string("missing argument ") + name;
      return false;
    }
    size_t eq = token.find('=');
    if (eq == std::string::npos || token.compare(0, eq, name) != 0 ||
        eq != strlen(name)) {
      *err = std::string("expected ") + name + "=value, got '" + token + "'";
      return false;
    }
    uint64_t v;
    if (!ParseU64(token.substr(eq + 1), &v)) {
      *err = std::string("invalid number in '") + token + "'";
      return false;
    }
    values->push_back(v);
  }
  std::string extra;
  if (in >> extra) {
    *err = "unexpected argument '" + extra + "'";
    return false;
  }
  return true;
}

bool U32(uint64_t v, uint32_t *out, const char *name, std::string *err) {
  if (v > 0xFFFFFFFFull) {
    *err = std::string(name) + " exceeds 32 bits";
    return false;
  }
  *out = static_cast<uint32_t>(v);
  return true;
}

}  // namespace

bool ParseTopologyFile(const char *path, ChipTopology *topo, std::string *err) {
  static const std::vector<const char *> kIdentityArgs = {
      "chip_id", "board_id", "asic_location", "harvesting_mask", "pcie",
      "pcie_usage", "mesh_x", "mesh_y", "routing_disabled"};
  static const std::vector<const char *> kPeerArgs = {
      "eth_tile",       "remote_chip_id",       "remote_eth_tile",
      "remote_board_id", "remote_asic_location", "remote_mesh_x",
      "remote_mesh_y",  "remote_pcie",          "remote_logical_eth_id"};

  std::ifstream f(path);
  if (!f) {
    *err = std::string("cannot open topology file '") + path + "'";
    return false;
  }

  memset(topo, 0, sizeof(*topo));
  bool have_identity = false;
  std::string line;
  for (unsigned lineno = 1; std::getline(f, line); lineno++) {
    std::istringstream in(line);
    std::string kind;
    if (!(in >> kind)) {
      continue; /* blank line */
    }

    std::vector<uint64_t> v;
    std::string line_err;
    bool ok;
    if (kind == "chip_identity") {
      ChipIdentityArgs &id = topo->identity;
      ok = !have_identity || (line_err = "chip_identity given twice", false);
      ok = ok && ParseArgs(in, kIdentityArgs, &v, &line_err) &&
           U32(v[0], &id.chip_id, "chip_id", &line_err) &&
           U32(v[2], &id.asic_location, "asic_location", &line_err) &&
           U32(v[3], &id.harvesting_mask, "harvesting_mask", &line_err) &&
           U32(v[4], &id.pcie, "pcie", &line_err) &&
           U32(v[5], &id.pcie_usage, "pcie_usage", &line_err) &&
           U32(v[6], &id.mesh_x, "mesh_x", &line_err) &&
           U32(v[7], &id.mesh_y, "mesh_y", &line_err) &&
           U32(v[8], &id.routing_disabled, "routing_disabled", &line_err);
      if (ok) {
        id.board_id = v[1];
        have_identity = true;
      }
    } else if (kind == "eth_peer") {
      ok = ParseArgs(in, kPeerArgs, &v, &line_err);
      if (ok && v[0] >= kMaxEthTiles) {
        line_err = "eth_tile " + std::to_string(v[0]) + " out of range";
        ok = false;
      } else if (ok && topo->peers[v[0]].connected) {
        line_err = "eth_tile " + std::to_string(v[0]) + " given twice";
        ok = false;
      }
      if (ok) {
        EthPeerArgs &p = topo->peers[v[0]];
        ok = U32(v[1], &p.remote_chip_id, "remote_chip_id", &line_err) &&
             U32(v[2], &p.remote_eth_tile, "remote_eth_tile", &line_err) &&
             U32(v[4], &p.remote_asic_location, "remote_asic_location",
                 &line_err) &&
             U32(v[5], &p.remote_mesh_x, "remote_mesh_x", &line_err) &&
             U32(v[6], &p.remote_mesh_y, "remote_mesh_y", &line_err) &&
             U32(v[7], &p.remote_pcie, "remote_pcie", &line_err) &&
             U32(v[8], &p.remote_logical_eth_id, "remote_logical_eth_id",
                 &line_err);
        p.remote_board_id = v[3];
        p.connected = ok;
      }
    } else {
      line_err = "unknown line kind '" + kind + "'";
      ok = false;
    }

    if (!ok) {
      *err = std::string(path) + ":" + std::to_string(lineno) + ": " + line_err;
      return false;
    }
  }

  if (!have_identity) {
    *err = std::string(path) + ": no chip_identity line";
    return false;
  }
  return true;
}

void ApplyTopology(const LibTtsim &lib, const ChipTopology &topo) {
  const ChipIdentityArgs &id = topo.identity;
  lib.set_chip_identity(id.chip_id, id.board_id, id.asic_location,
                        id.harvesting_mask, id.pcie, id.pcie_usage, id.mesh_x,
                        id.mesh_y, id.routing_disabled);
  for (uint32_t tile = 0; tile < kMaxEthTiles; tile++) {
    const EthPeerArgs &p = topo.peers[tile];
    if (p.connected) {
      lib.set_eth_peer(tile, p.remote_chip_id, p.remote_eth_tile,
                       p.remote_board_id, p.remote_asic_location,
                       p.remote_mesh_x, p.remote_mesh_y, p.remote_pcie,
                       p.remote_logical_eth_id);
    }
  }
}
