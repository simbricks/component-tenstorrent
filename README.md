# component-tenstorrent

SimBricks integration for [Tenstorrent's ttsim](https://github.com/tenstorrent/ttsim).

Presents `libttsim.so` — Tenstorrent's Wormhole/Blackhole chip model — as a
SimBricks PCIe device, so a simulated host can boot Linux, load Tenstorrent's
real kernel driver, and run a PyTorch workload on a simulated accelerator.

The chip model is **not** bundled or modified, and it knows nothing about
SimBricks. The whole integration is ~700 lines of C++ that translate between the
`libttsim_*` C ABI and the SimBricks PCIe protocol, plus two small Python
modules describing the device and how to launch it. `libttsim.so` is `dlopen`ed
at runtime, so one binary serves every chip build (`wh`, `bh`, `wh_x2`, …).

## Layout

| Path | Contents |
|---|---|
| `ttsim_bm/` | The adapter: SimBricks PCIe protocol ⟷ `libttsim_*` ABI. Builds `simb_ttsim_bm`. |
| `ttsim_sys_py/` | `simbricks.components.tenstorrent.system` — the hardware description and the guest image layers. |
| `ttsim_sim_bm_py/` | `simbricks.components.tenstorrent.simulation.behavioral` — the simulator class. |
| `conda-recipes/` | Three packages: `…-sys-py`, `…-sim-bm-py`, `…-sim-bm-bin`. |
| `examples/` | Runnable experiments, and the matmul demo they load into the guest. |

## Building

Needs `simbricks-lib` (headers + `libparser.a`/`libpcie.a`/`libbase.a`):

```bash
micromamba install -c https://conda.simbricks.io/latest simbricks-lib
```

Then:

```bash
# The chip model (or download it from ttsim's releases page).
make libttsim TTSIM_CHIP=wh

# The adapter and the python packages.
make ttsim-build SIMBRICKS_INC_DIR=$CONDA_PREFIX/include SIMBRICKS_LIB_DIR=$CONDA_PREFIX/lib
make ttsim-python-develop
```

## Examples

Both build their guest image as part of the run — the SimBricks base image plus
layers applied offline by `virt-customize` — so there is nothing to prepare
beyond the base image and the `simbricks-imagebuild-guestfs` package. Images are
cached by content, so only the first run pays for the build.

`examples/ttsim_kmd.py` boots a guest that binds the device with tt-kmd:

```bash
simbricks-run --verbose --force --global-input-dir /global_input examples/ttsim_kmd.py
```

```
[    0.594510] tenstorrent 0000:00:02.0: Found a Tenstorrent Wormhole device
crw------- 1 root root 249, 0 /dev/tenstorrent/0
TTSIM KMD: PASS /dev/tenstorrent/0 present
```

`examples/ttsim_matmul.py` runs a PyTorch matmul on the accelerator: `ttnn`
converts the tensors, TT-Metalium JIT-compiles the Tensix kernels and pushes
them over PCIe through UMD and tt-kmd, and the result comes back to torch.

```bash
rm -rf out   # --force re-uses the run id but does not clear it
simbricks-run --verbose --force --global-input-dir /global_input examples/ttsim_matmul.py
```

```
TTSIM MATMUL: torch (32, 32) @ (32, 32)
TTSIM MATMUL: pcc=0.999987 (threshold 0.99)
TTSIM MATMUL: PASS
```

The device computes in bfloat16 and accumulates in a different order than torch,
so the check is Pearson correlation against the reference — the criterion
tt-metal's own tests use. The example uses a single 32×32 tile; edit `M`/`K`/`N`
in `examples/tt_matmul_demo.py` for a larger problem (128, a 4×4 grid of tiles,
also passes).

Three warnings in the log are expected rather than symptoms:

| Warning | Why |
|---|---|
| `Failed to set initial power state: -22` (tt-kmd) | The model does not implement the ARC power-state transition; nothing depends on it. |
| `Board n150 expects 1 units, but harvest mask indicates 0` (UMD) | `ARC_GET_HARVESTING` reports nothing harvested, while a real n150 has one Tensix row fused off. |
| `AICLK failed to settle ... Expected 500, observed 1000` (UMD) | On close UMD asks for the idle clock; the model always reports its nominal 1000 MHz. |

Both examples run unsynchronized; set `SYNC = True` in either for a lockstep
run. Note that `libttsim` is a *functional*, not cycle-accurate, model, so treat
any timing as approximate.

## How it works

### BAR translation, not config forwarding

`libttsim` keeps fixed internal BAR bases and decodes accesses by absolute
physical address; SimBricks assigns BARs host-side and delivers `(bar, offset)`.
The adapter declares the sizes in its device intro and translates
`(bar, offset) → base + offset`. Config space is only ever **read** — writing it
would move `libttsim`'s bases out from under the translation, and the ABI
documents config writes as fatal anyway.

Geometry is keyed on the device ID read back from config space, so the binary is
chip-agnostic:

| BAR | Base | Size (WH) | Size (BH) |
|---|---|---|---|
| 0 | `0x1_0000_0000` | 512 MiB | 512 MiB |
| 2 | `0x1_2000_0000` | 1 MiB | 1 MiB |
| 4 | `0x8_0000_0000` | 32 MiB | 32 GiB |

The chip advertises **no interrupts** (`interrupt_pin = 0`, no capability list,
no MSI/MSI-X), so the adapter never sends an interrupt message; guest software
polls. The one capability the guest does see is a PCI Express capability
synthesized by QEMU, because `TenstorrentAccel` sets the `pcie` parameter.

### The two invariants in `ttsim_bm.cc`

**`libttsim` is not reentrant**, so it is entered from exactly one place.
`PollPcie()` never calls into it — it copies MMIO requests out of their
shared-memory slots into a queue, and `DrainDeferredMmio()` is the sole caller of
the MMIO entry points.

**`libttsim`'s DMA callbacks are synchronous** while SimBricks DMA is
request/completion asynchronous. `DmaPumpUntil()` bridges this with a nested poll
loop. Safe because DMA callbacks are never nested: `libttsim` chunks transfers at
4 KiB and issues them sequentially. DMA is initiated from *both*
`libttsim_clock` (a NoC access to the host window) and from an MMIO write to the
BAR2 doorbell, which runs the DMA engine inline, so the pump must work from
inside any `libttsim` call.

A corollary that is easy to get wrong: **an outgoing message slot must never be
held across a `libttsim` call.** Slots are handed out and consumed in ring order,
so if a nested DMA sent slot N+1 while we still held an unsent slot N, the peer
would block on N — which we could not send until that DMA completed. Every path
completes its `libttsim` call into a local buffer first, then allocates the slot.

### Time

`libttsim_clock(n)` advances `n` steps and time moves only inside it. The chip
reports a 1000 MHz AICLK, so one step is one nanosecond by default
(`--clock-freq-mhz`). Unsynchronized, the adapter runs steps in batches
(`--max-batch-clocks`); synchronized, it runs to whatever deadline SimBricks
computes, since nothing can need its attention before then.

## Caveats

- **tt-kmd needs `CONFIG_HWMON` and `CONFIG_DMA_SHARED_BUFFER`** in the guest
  kernel, without which `modpost` fails on `hwmon_device_register_with_info`,
  `dma_buf_export` and `dma_buf_move_notify`. The SimBricks base kernel carries
  them (`CONFIG_HWMON=y`, `CONFIG_SYNC_FILE=y`, `CONFIG_DMABUF_MOVE_NOTIFY=y`),
  so the driver builds against the kernel the image already has.
- **UMD needs a 1 GiB hugepage in the guest.** It maps its host-visible scratch
  memory out of one and locates it by scanning `/proc/mounts`; the alternative
  it offers requires an IOMMU this platform does not have. `TenstorrentUserspaceHost`
  reserves the pages on the kernel command line and mounts `/dev/hugepages-1G`.
- **`libtt_metal.so` needs AVX2**, and QEMU's default `qemu64` CPU has no AVX at
  all — importing `ttnn` on it dies with SIGILL. `QemuSim` uses
  `-cpu Skylake-Server`.
- **Latency units are nanoseconds on the wire, picoseconds in the struct**, and
  `libparser` does not convert; the adapter multiplies by 1000 to compensate.
  Without it the device syncs 1000x too often and the simulation crawls.
- **`simbricks-run --force` does not clear the previous output directory.** It
  re-uses the run id and then fails in `prepare()`. Remove `out/` between runs.
- **Fatal errors.** Any `libttsim` contract violation prints a diagnostic and
  `_Exit(1)`s the whole adapter process; there is no way to catch it. The adapter
  validates BAR ranges and access sizes at its boundary so the common cases
  produce a readable message first.
- **Single chip only.** Multi-chip builds (`wh_x2`, …) expose several PCI devices
  through one library; the adapter presents device 0.
- **Blackhole** is implemented (device ID `0xB140`) but only Wormhole is
  exercised by the examples. BH's 32 GiB BAR4 needs adequate guest MMIO space.
