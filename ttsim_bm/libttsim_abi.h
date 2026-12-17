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
 * Runtime binding to Tenstorrent's libttsim.so.
 *
 * The library is loaded with dlopen rather than linked, so one adapter binary
 * serves every chip build (wh, bh, wh_x2, wh_dist, ...). The ABI is specified
 * in ttsim/docs/libttsim_api.md.
 *
 * Two properties of the library shape everything built on top of this shim:
 *   - it is a process-wide singleton and is NOT reentrant, so every entry point
 *     must be called from a single serialized context;
 *   - any contract violation prints a diagnostic and _Exit(1)s the whole host
 *     process. There is no error return to check and nothing to catch.
 */

#ifndef TTSIM_BM_LIBTTSIM_ABI_H_
#define TTSIM_BM_LIBTTSIM_ABI_H_

#include <cstdint>

struct LibTtsim {
  /* Required entry points. */
  void (*init)(void);
  void (*exit)(void);
  void (*set_pci_dma_mem_callbacks)(void (*rd)(uint64_t, void *, uint32_t),
                                    void (*wr)(uint64_t, const void *,
                                               uint32_t));
  uint32_t (*pci_config_rd32)(uint32_t bdf, uint32_t offset);
  void (*pci_config_wr32)(uint32_t bdf, uint32_t offset, uint32_t data);
  void (*pci_mem_rd_bytes)(uint64_t paddr, void *dst, uint32_t size);
  void (*pci_mem_wr_bytes)(uint64_t paddr, const void *src, uint32_t size);
  void (*clock)(uint32_t n_clocks);

  /* Optional and never called: transitional, slated for removal. */
  void (*tile_rd_bytes)(uint32_t x, uint32_t y, uint64_t addr, void *dst,
                        uint32_t size);
  void (*tile_wr_bytes)(uint32_t x, uint32_t y, uint64_t addr, const void *src,
                        uint32_t size);

  /* Runtime topology. Every current build exports these, but only a
   * topology-free build (wh_dist, bh_dist) accepts the calls, and it requires
   * them. Null in libraries older than the API; all five or none. */
  void (*set_chip_identity)(uint32_t chip_id, uint64_t board_id,
                            uint32_t asic_location, uint32_t harvesting_mask,
                            uint32_t pcie, uint32_t pcie_usage, uint32_t mesh_x,
                            uint32_t mesh_y, uint32_t routing_disabled);
  void (*set_eth_peer)(uint32_t eth_tile, uint32_t remote_chip_id,
                       uint32_t remote_eth_tile, uint64_t remote_board_id,
                       uint32_t remote_asic_location, uint32_t remote_mesh_x,
                       uint32_t remote_mesh_y, uint32_t remote_pcie,
                       uint32_t remote_logical_eth_id);
  void (*set_eth_callbacks)(
      void (*tx_data)(uint32_t eth_tile, uint32_t dest_addr, const void *src,
                      uint32_t size),
      void (*tx_reg_wr)(uint32_t eth_tile, uint32_t dest_addr, uint32_t data));
  void (*eth_rx_data)(uint32_t eth_tile, uint32_t dest_addr, const void *src,
                      uint32_t size);
  void (*eth_rx_reg_wr)(uint32_t eth_tile, uint32_t dest_addr, uint32_t data);

  void *handle;
};

/** Whether the library has the runtime topology API. */
static inline bool LibTtsimHasTopologyApi(const struct LibTtsim *lib) {
  return lib->set_chip_identity != nullptr;
}

/** dlopen `path` and resolve the entry points. Returns false and prints the
 * reason on failure. */
bool LibTtsimLoad(struct LibTtsim *lib, const char *path);

/** dlclose. Does not call libttsim_exit. */
void LibTtsimUnload(struct LibTtsim *lib);

#endif  // TTSIM_BM_LIBTTSIM_ABI_H_
