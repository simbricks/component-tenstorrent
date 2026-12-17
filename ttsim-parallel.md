# Parallel ttsim: card-built systems, one process per chip

## Summary

Multi-chip Tenstorrent systems can now be described the way the hardware is built:

- cards plugged into a host;
- the cards' eth ports cabled in any topology;
- one simulator process per chip;
- each cable a SimBricks channel, so it can also cross machines through the standard proxies.

Nothing about the topology is compiled into ttsim any more. Every chip's identity and its eth peers come from the Python orchestration.

The result is functionally verified against ttsim's compiled topologies and in guest runs of tt-metal, including a topology Tenstorrent doesn't sell.

Performance across chips scales well: each chip keeps its own clock rate no matter how many chips the system has. Within a chip, simulation is still single-threaded. Once tt-metal has opened a device and every core polls its mailbox, a chip runs at about 0.15 MHz, and that is now the main limit. Synchronized guest workloads are blocked by a SimBricks QEMU bug, described under [Known issues](#known-issues).

## What was built

### System model (`ttsim_sys_py/.../system/cards.py`)

- **Chip.** `TenstorrentChip` is one component per ASIC. It has an optional PCIe endpoint and eth ports.
- **Port.** A port is a `TTLinkInterface`: an ordered bundle of the chip's eth tiles (lanes).
- **Cable.** A cable is a `TTLinkChannel` between two ports with the same number of lanes; lane i at one end is lane i at the other.
  - It only connects Tenstorrent eth ports of the same architecture. It carries ttsim's own eth traffic, not Ethernet frames, so it can never be wired to a NIC or switch.
- **Cards.**
  - Card classes: `N150`, `N300` (only the left chip on PCIe), `P150`, `P300` (both chips on PCIe). They are plain builders: each creates its chips and the on-board link between them.
  - Ports are named after their eth tiles, e.g. `l.eth14-15`, because which tiles reach which physical connector isn't public.
  - Presets: `t3000()` and `quietbox2()`.
- **`assign_topology()`.** Derives each chip's identity (chip id, board id, ASIC location, Wormhole mesh coordinate, harvesting, PCIe usage) and what each of its eth tiles sees at the far end. It also validates the system:
  - at least one chip is on PCIe;
  - on Wormhole, every chip without PCIe is one eth hop from a chip with PCIe, because the eth firmware forwards host requests only one hop.

### Simulation (`ttsim_sim_bm_py/.../simulation/behavioral/cards.py`)

- **`TTSimCardChipSim`** runs one chip on a topology-free libttsim build.
  - In `prepare()` it writes the chip's topology file.
  - Every cabled port is passed as an ordinary SimBricks channel.
  - Of two cabled chips, the one with the lower chip id listens, so a mesh has no start-order cycle.
- **`create_chip_sims()`** creates one simulator per chip.
- The older cluster classes (`TenstorrentCluster`, `create_cluster_sims`, `TTSimClusterSim`) stay as the compiled-topology baseline.

### Adapter (`ttsim_bm/`)

**The TTLink protocol (`ttlink_proto.h`).** A custom protocol on the SimBricks base protocol, protocol id "TTLK".

| Element | Content |
|---|---|
| Messages | `0x40` data into the peer eth L1; `0x41` 4-byte register write |
| Header fields | addr, len, lane, in the 48 free header bytes |
| Entry size | 16 KiB, so the sockets proxy (8 entries per 128 KiB batch) can carry it |
| Intro | the sender's chip identity, the eth tile behind each lane, and whether it is on PCIe |

The intro is where topology discovery can later plug in. Today it only checks that a cable goes where the configuration says; miswired cables are refused at startup.

**Command line.** `--topology FILE` gives the chip's identity and peers, one line per libttsim ABI call. Each port gets a `--link TILES=URL` with a normal SimBricks parameters URL.

**Compiled-topology mode.** The old `--chip/--eth-dir` mode remains, now carried over TTLink with one lane per port.

### ttsim (submodule, Tenstorrent's code)

1. **Per-chip identity.** `ChipIdentity` and `EthPeer[]` now live in per-chip state, filled from the compiled tables at init, and every reader uses them. The readers are harvesting, Wormhole and Blackhole link training, the Wormhole eth firmware route and broadcast tables, ARC telemetry, and the eth transmit path.
2. **New ABI.** `libttsim_set_chip_identity()` and `libttsim_set_eth_peer()`, distributed mode only, called before init.
3. **New builds.** `wh_dist` and `bh_dist` are topology-free builds with a single chip slot, where the identity is required.

### SimBricks core and simbricks-trace

- **Orchestration** (simbricks, branch `custom-channel-sockpath`, based on `kairolith`):
  - `Interface.SOCK_QUEUE_TYPE` lets interface types defined outside core get sockets.
  - Unconnected interfaces now get no socket and no dependency. Unused ports are normal on real hardware.
- **simbricks-trace** (branch `ttlink-channel`): `attach()` accepts channel types declared by component packages. With that, tracing now covers every chip, not just the first.

## Verification

- **Compiled builds unchanged.** Every chip of the eight compiled builds, 82 in total, initializes as before the refactor (checked by hashing each chip's state after init, with a development tool that is not shipped). The one difference is the Wormhole route and broadcast table order on two T3000 chips, now in eth-tile order; the firmware uses these tables as lookups, and the T3000 guest run passes.
- **Runtime identity equals compiled.** The same 82 chips, configured through the runtime identity on `*_dist`, initialize byte for byte identically.
- **Python matches compiled.** The presets generate exactly the compiled builds' identities and peers for all 18 chips of n150, n300, T3000, p150, p300 and QuietBox 2.
- **Guest runs** (TCG, tt-metal, unsynchronized; every process exits cleanly):

  | System | Chips | ttnn reports |
  |---|---|---|
  | n300 | 2 | 2 devices, 1 on PCIe |
  | T3000 | 8 | 8 devices, 4 on PCIe |
  | QuietBox 2 (Blackhole) | 4 | 4 devices, 4 on PCIe |
  | Two n300s cabled left chip to left chip (no product) | 4 | 4 devices, 2 on PCIe |
  | n150 matmul via the card path | 1 | PASS, pcc 0.999987 |

- **Standalone (no guest).**
  - An n300 split into two processes. Swapped lanes and a wrong PCIe flag are refused at both ends.
  - Two chips joined through a `net_sockets` TCP proxy pair, synchronized at 1 µs, stay within one sync interval.
  - Earlier, in compiled-topology mode: a WH Galaxy with 32 processes and 256 links up, with sync working.

## Performance findings

### Across chips

- **Speedup over one process for all chips** (synthetic `bench_eth`, all Tensix cores busy, measured 09-27):

  | System | Speedup |
  |---|---|
  | n300, 2 chips | about 2.0× |
  | WH Galaxy, 32 chips | about 64–66× |

  The Galaxy figure is more than linear because the single-process baseline itself slows down per chip as the chip count grows.

- **Wall time in guest runs** barely grows with system size, because QEMU sets the pace:

  | System | Wall time | Per-chip rate |
  |---|---|---|
  | n300 | 58 s | 11 MHz (bitmap build) |
  | T3000 | 94 s | about 3 MHz |
  | QuietBox 2 | 104 s | about 2.8 MHz |

  Each chip keeps its own rate regardless of chip count.

- **Synchronization costs about 5%.** An n300 runs at 3.06 MHz per chip synchronized and 3.2 MHz unsynchronized, with sync batches of about 500 clocks.

- **Gaps:**
  - no like-for-like guest comparison of one process per chip against one process for all chips;
  - no card-path system larger than 8 chips;
  - no multi-machine guest run.

### Within a chip (still single-threaded)

**Where the time goes,** profiled with user-space `perf`:

- **Tensix idle** (boot, enumeration): about two thirds of ttsim's time is the clock loop scanning all 80 (Wormhole) or 140 (Blackhole) Tensix tiles. Each tile struct embeds its 1.5 MB L1, so the small activity fields sit 1.6 MB apart and almost every read misses the cache and TLB. The rest is the eth firmware's polling loop.
- **All cores busy:** compute-bound, at 3.1 instructions per cycle and about 8 ns per RISC-V core step. `rv32_step` is 63% and the loop is 22%.

**Active-tile bitmap prototype** (ttsim branch `ttsim-active-tiles`, not merged). It keeps a per-chip bitmap of tiles with an active core or Tensix pipe, and visits them in the same order as before, so results are unchanged.

| Regime | Before | With bitmap |
|---|---|---|
| No Tensix tile active (benchmark) | 2.7 M clocks/s | 9.5 M clocks/s (3.4×) |
| n150 idle in a guest run | 4.75 MHz | ~165 MHz |
| Half the tiles active (benchmark) | 548 k | 548 k |
| All tiles active (benchmark) | 311 k | 290 k (−7%) |

In a guest it gives identical matmul results (same pcc and MMIO counts), and the n300 enumeration passes.

**A real workload's profile** (n150 matmul, Tensix activity sampled every 0.2 s):

- **Before device open:** zero Tensix tiles active.
- **After tt-metal opens the device:** all 80 tiles, 400 RISC-V cores and 16 eth cores are active until the process exits, and the chip runs at about **0.15 MHz**. One simulated second then costs about 1.8 hours of wall time per chip.

That's the regime that dominates any real workload, and one process per chip doesn't speed it up.

**Synchronized runs, before the hang:**

| Phase | Before | With bitmap |
|---|---|---|
| Guest boot | QEMU-bound at 3.43 MHz, chip 72% busy | QEMU-bound at 3.43 MHz, chip 2% busy |
| UMD discovery | 3.4 MHz | 20 MHz (about 6×) |

## Known issues

- **Synchronized guest runs hang in UMD topology discovery.** This is a SimBricks QEMU bug, in `simbricks_mmio_rw` in `hw/misc/simbricks_pci.c`; ttsim isn't involved.
  - In sync mode an MMIO read suspends the vCPU and re-executes the instruction when the reply arrives, serving it from **one** stored completed read per vCPU.
  - An instruction that makes two MMIO reads therefore livelocks. Here that's UMD's 16-byte load of the ARC telemetry tag table, split into two 8-byte reads: each read evicts the other's stored reply. The MMIO log shows the alternating reads at ARC CSM `0x108`/`0x110`.
  - Unsynchronized mode waits on a condition variable instead and is unaffected.
- **Frequency-capped CPUs.** CPUs 56–63 on the dev host are capped at 400 MHz. Pin measurements with `taskset`, or results get skewed by up to 8×.
- **Unchecked card.** The P150 card has no compiled ttsim build to check it against.
- **Kernel cache.** It exists only for the n150 cluster descriptor. Other topologies compile their kernels in the guest.

## Next steps

1. **Fix the SimBricks QEMU sync-mode MMIO replay.** Keep several completed reads per vCPU while one instruction is re-executed, instead of one. This unblocks synchronized guest workloads, needs a QEMU source checkout and build, and is small in scope.
2. **Merge the active-tile bitmap** into `ttsim-cards`, after recovering the 7% all-busy loss. Also propose it to Tenstorrent upstream: it's self-contained and doesn't change behaviour.
3. **Measure what's still missing:**
   - a like-for-like guest comparison of one process per chip against one process for all chips on T3000;
   - a card-path system with more than 8 chips;
   - a synchronized matmul to completion (after step 1);
   - a multi-machine run with the distributed runner.
4. **Prototype threads within a chip** (the remaining big speedup, for the all-cores-busy regime). ttsim's NoC is functional and instantaneous: a NoC command copies straight into or out of another tile's L1 inside the issuing core's step. Rows or columns therefore can't simply be stepped in parallel; any tile reaches any tile.
   - **Approach:** quanta of Q clocks. A compute phase steps each thread's own tiles and queues all NoC effects on other tiles, reads included. A commit phase then applies them in a fixed order.
   - **Properties:** deterministic regardless of thread count, with NoC latency of up to Q clocks.
   - **Rough payoff:** about 5× per busy chip with 8 threads and Q = 32.
   - **Constraint:** ttsim's rules forbid threads and it's positioned as a golden reference, so this must be opt-in (Q = 0 keeps today's behaviour) and agreed with Tenstorrent.
   - **Size:** roughly 1–2 weeks to prototype.
5. **Remaining items from the original plan:**
   - generate the cluster descriptor for the kernel cache from `assign_topology()`;
   - multi-hop Wormhole tunneling;
   - discovery from the cable intro instead of configured peers;
   - Galaxy as a board component;
   - mapping ports to the real connectors.

## How to run

```bash
W=/workspaces/sb/.worktrees/component-tenstorrent-ttsim-cards
(cd $W/ttsim && ./make.py --inherit-env src/_out/release_wh_dist/libttsim.so src/_out/release_bh_dist/libttsim.so)
make -C $W/ttsim_bm SIMBRICKS_INC_DIR=/opt/conda/include SIMBRICKS_LIB_DIR=/opt/conda/lib
# guest run: TTSIM_SYSTEM=n300|t3000|quietbox2|two-n300
TTSIM_PREFIX=$W TTSIM_SYSTEM=t3000 TTSIM_BASE_IMAGE=/workspaces/sb/image-builder/output/tt-base/tt-base \
  taskset -c 32-47 $W/.venv/bin/python -m simbricks.local --verbose --workdir /tmp/ttcards/w $W/examples/ttsim_cards.py
```

Keep socket paths short: a workdir under `/tmp` works, but the session scratchpad path is too long for Unix socket names.

