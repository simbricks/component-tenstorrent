# component-tenstorrent

SimBricks component repo for [ttsim](https://github.com/tenstorrent/ttsim), Tenstorrent's functional
simulator of its Wormhole and Blackhole accelerators. It bundles the SimBricks adapter that presents
ttsim's chip model as a PCIe device, the Python packages that integrate it into the SimBricks
orchestration framework, and the image layers that put Tenstorrent's driver and software stack into the
guest — all shipped as conda packages so users install only the piece they need.

With it, a simulated host boots Linux, binds the accelerator with Tenstorrent's real kernel driver
(tt-kmd), and runs unmodified Tenstorrent software on it: a PyTorch matmul through ttnn and
TT-Metalium, or TinyLlama compiled by TT-Forge. Multi-chip systems (n300, T3000, QuietBox 2, or your
own cabling of cards) run with one ttsim process per chip; see [Multi-chip systems](#multi-chip-systems).

For ttsim itself — what it models, how to build it — see [its repository](https://github.com/tenstorrent/ttsim).
This README only covers what is specific to the SimBricks integration. The chip model, `libttsim.so`, is
built from ttsim's sources in the `ttsim/` submodule and knows nothing about SimBricks: the adapter
`dlopen`s it at runtime, reads the PCI layout from it, and translates between its `libttsim_*` C ABI and the
SimBricks PCIe protocol. See [How the adapter works](#how-the-adapter-works).

## Layout

| Path | Description |
|---|---|
| `ttsim/` | Git submodule with ttsim's sources. `make libttsim` builds `libttsim.so` from it. |
| `ttsim_bm/` | The adapter: SimBricks PCIe protocol ⟷ `libttsim_*` C ABI. Produces `simb_ttsim_bm`. |
| `ttsim_bm/ttlink.{h,cc}`, `ttlink_proto.h` | The eth cables between chips' processes: the TTLink SimBricks protocol and one link's state. |
| `ttsim_bm/topology.{h,cc}` | Reads a chip's topology file (`--topology`) and applies it through libttsim's runtime topology API. |
| `ttsim_bm/cxxopts.h` | Vendored [cxxopts](https://github.com/jarro2783/cxxopts) 3.3.1 (MIT, header-only), the adapter's command-line parser. |
| `ttsim_sys_py/` | Python *system* package (`simbricks-tenstorrent-sys-py`), exposing `simbricks.components.tenstorrent.system`. |
| `ttsim_sys_py/…/system/cards.py` | Multi-chip systems built from cards: `TenstorrentChip`, `N150`/`N300`/`P150`/`P300`, `t3000()`, `quietbox2()`, `assign_topology()`. |
| `ttsim_sys_py/…/system/image.py` | The guest image layers: `add_tt_kmd`, `add_tt_metal`, `add_tt_forge`, `add_tiny_llama`. |
| `ttsim_sys_py/…/system/data/*.sh` | The guest-side install scripts those layers run. Shipped inside the package, so building an image needs no checkout. |
| `ttsim_sim_bm_py/` | Python *simulation* package (`simbricks-tenstorrent-sim-bm-py`), exposing `simbricks.components.tenstorrent.simulation.behavioral`. |
| `ttsim_sim_bm_py/…/behavioral/cards.py` | `TTSimCardChipSim`, one ttsim process per chip, and `create_chip_sims()`. |
| `conda-recipes/simbricks-tenstorrent-sys-py/` | Conda recipe for the noarch system python package. |
| `conda-recipes/simbricks-tenstorrent-sim-bm-py/` | Conda recipe for the noarch simulation python package. |
| `conda-recipes/simbricks-tenstorrent-sim-bm-bin/` | Conda recipe for the compiled adapter (`simbricks-tenstorrent-sim-bm-bin`). |
| `conda-recipes/conda_build_config.yaml` | Shared version / URL variables used by all recipes. |
| `examples/ttsim_kmd.py` | Runnable virtual prototype: a guest that binds the device with tt-kmd. |
| `examples/ttsim_matmul.py` | Runnable virtual prototype: a PyTorch matmul on the device through ttnn. Copies `examples/tt_matmul_demo.py` into the guest as the workload. |
| `examples/ttsim_tiny_llama.py` | Runnable virtual prototype: Tenstorrent's TinyLlama demo on the device through TT-Forge. |
| `examples/ttsim_cards.py` | Runnable virtual prototype: a multi-chip system (`TTSIM_SYSTEM=n300`, `t3000`, …), whose chips the guest enumerates with ttnn (`examples/tt_cards_demo.py`). |
| `Makefile` | Top-level driver for the builds below. |
| `.devcontainer/conda-build/` | VS Code dev container providing a ready-to-use conda build environment. |

## Conda packages

This repo produces three packages:

- **`simbricks-tenstorrent-sys-py`** — noarch Python package with the *system* components:
  `TenstorrentAccel`, the `TenstorrentLinuxHost` / `TenstorrentUserspaceHost` hosts, and the guest image
  layers in `image`. These describe *what* is being built and carry no simulator dependency, so a system
  description can be written (and shared) without installing the adapter. It also carries the guest
  install scripts.
- **`simbricks-tenstorrent-sim-bm-py`** — noarch Python package with `TTSimDevSim`, the simulator choice
  for a `TenstorrentAccel`. It builds on the system package (both live in the shared
  `simbricks.components.tenstorrent` namespace) and pins it with `==` to the co-built version.
- **`simbricks-tenstorrent-sim-bm-bin`** — the compiled adapter, installed as **`simb_ttsim_bm` in
  `$PREFIX/bin`**, plus `libttsim_wh.so` and `libttsim_bh.so` in `$PREFIX/lib`, built from the `ttsim/`
  submodule. The adapter name is not incidental: `TTSimDevSim` passes `executable="simb_ttsim_bm"` and the
  binary is resolved through `PATH`; without a `lib_path`, `TTSimDevSim` uses the `libttsim_<chip>.so` in
  the `lib/` next to it. The package depends on both python packages at the same version, so installing the
  simulator also pulls in its orchestration glue. It carries ttsim's Apache-2.0 license alongside this
  repo's MIT license.

The `bm` in the names is the *flavor* — a behavioral model. ttsim is functional, not cycle-accurate.

An image-build backend is deliberately **not** packaged. The layers in `image` apply to any SimBricks
layered disk image. The examples use `GuestfsImage` from `simbricks-imagebuild-guestfs`, which has to be
installed alongside.

External dependencies that are *not* built here — `simbricks-lib` (needed to build the adapter) and
`simbricks-orchestration` / `simbricks-utils` (runtime deps of the python packages) — are resolved
automatically from the public SimBricks conda channel (`https://conda.simbricks.io/latest`, wired into the
build via the Makefile's `SIMB_CONDA_CHANNEL`). You do **not** need to install them by hand.

## Prerequisites

- A conda installation with `conda build` available. The easiest path is the bundled dev container
  (`.devcontainer/conda-build/`), based on the SimBricks `conda-build-env` image — "Reopen in Container" in
  VS Code and everything is ready. On creation it also installs `simbricks-lib`, `simbricks-local`,
  `simbricks-qemu-sim-bin`, `simbricks-imagebuild-guestfs` and libguestfs, which covers the examples too,
  and builds the Wormhole `libttsim.so`.
- If not using the dev container: a C++20 toolchain, Python 3.9+ and `make`.
- A `libttsim.so` for the chip you simulate. `make libttsim` initializes the `ttsim/` submodule if needed
  and builds the library into `ttsim/src/_out/<chip>/libttsim.so`, which is where the examples look:

  ```sh
  make libttsim TTSIM_CHIP=wh     # or bh
  ```

## Building the conda packages

```sh
# Build all three packages in dependency order: the python packages first, then
# the binary package (which depends on them and resolves them from the local
# channel). External deps are pulled from the SimBricks channel automatically.
make conda-packages

# Or build them individually.
make ttsim-sys-py-conda
make ttsim-sim-bm-py-conda     # builds ttsim-sys-py-conda first
make ttsim-sim-bm-bin-conda

# Redirect conda-build output if desired.
make conda-packages OUTPUT_FOLDER=./conda-out
```

Build these sequentially (do not pass `-j`), so each build finds the packages produced by the previous one
in the local channel.

## Running the examples

Each example builds its guest image as part of the run: the runner downloads a SimBricks Ubuntu base image
from the SimBricks image registry and applies this repo's layers to it offline with `virt-customize` (see
[Guest software and disk images](#guest-software-and-disk-images)). Built images are cached by content in
`<workdir>/.image-cache` (override with `--image-cache-dir`), so only the first run pays for the build. All
three expect a Wormhole `ttsim/src/_out/wh/libttsim.so` (`make libttsim TTSIM_CHIP=wh`).

`examples/ttsim_kmd.py` boots a guest that binds the device with tt-kmd:

```sh
simbricks-run --verbose --force --global-input-dir /global_input examples/ttsim_kmd.py
```

```
[    0.594510] tenstorrent 0000:00:02.0: Found a Tenstorrent Wormhole device
crw------- 1 root root 249, 0 /dev/tenstorrent/0
TTSIM KMD: PASS /dev/tenstorrent/0 present
```

`examples/ttsim_matmul.py` runs a PyTorch matmul on the accelerator: `ttnn` converts the tensors,
TT-Metalium JIT-compiles the Tensix kernels and pushes them over PCIe through UMD and tt-kmd, and the result
comes back to torch.

```sh
simbricks-run --verbose --force --global-input-dir /global_input examples/ttsim_matmul.py
```

```
TTSIM MATMUL: torch (32, 32) @ (32, 32)
TTSIM MATMUL: pcc=0.999987 (threshold 0.99)
TTSIM MATMUL: PASS
```

The device computes in bfloat16 and accumulates in a different order than torch, so the check is Pearson
correlation against the reference — the criterion tt-metal's own tests use. The example uses a single 32×32
tile; edit `M`/`K`/`N` in `examples/tt_matmul_demo.py` for a larger problem (128, a 4×4 grid of tiles, also
passes).

`examples/ttsim_tiny_llama.py` runs Tenstorrent's
[TinyLlama demo](https://github.com/tenstorrent/tt-forge/blob/1.4.0/demos/tt-xla/nlp/pytorch/tiny_llama_demo.py):
TT-Forge compiles TinyLlama-1.1B in the guest and runs a forward pass on the chip. The model is baked into
the image, so the guest needs no network. Expect a very long run — about 2 GiB of weights are written to the
chip through the adapter — and a large guest (16 GiB of RAM, a 32 GiB image).

```sh
simbricks-run --verbose --force --global-input-dir /global_input examples/ttsim_tiny_llama.py
```

```
TTSIM TINYLLAMA: PASS
```

The demo prints its predictions but no verdict of its own, so the PASS line reflects its exit status.

Three warnings in the log are expected rather than symptoms:

| Warning | Why |
|---|---|
| `Failed to set initial power state: -22` (tt-kmd) | The model does not implement the ARC power-state transition; nothing depends on it. |
| `Board n150 expects 1 units, but harvest mask indicates 0` (UMD) | `ARC_GET_HARVESTING` reports nothing harvested, while a real n150 has one Tensix row fused off. |
| `AICLK failed to settle ... Expected 500, observed 1000` (UMD) | On close UMD asks for the idle clock; the model always reports its nominal 1000 MHz. |

All examples run unsynchronized: `libttsim` is a *functional* model, so a lockstep run costs wall-clock time
without buying accuracy. Set `SYNC = True` in an example for a synchronized run, and treat any timing as
approximate either way.

## Multi-chip systems

A multi-chip system is described the way it is built: cards, each holding one or two chips, and eth cables
between the chips' ports. Every chip then runs in its own `simb_ttsim_bm` process on a *topology-free*
libttsim build (`wh_dist`, `bh_dist`), each cable is a SimBricks channel between two of those processes,
and the host gets one PCIe link per chip that has one. Nothing about the system is compiled into ttsim:
Python derives each chip's identity and eth peers and hands them to its process as a topology file.

```python
from simbricks.components.tenstorrent.simulation.behavioral import cards as tt_card_sims
from simbricks.components.tenstorrent.system import cards as tt_cards

chips = tt_cards.t3000(system)            # or tt_cards.N300(system).chips, tt_cards.quietbox2(system), ...
for chip in chips:
    if chip.has_pcie:                     # one PCIe link from the host per chip that has one
        host_if = sys_pcie.PCIeHostInterface(host)
        host.add_if(host_if)
        sys_pcie.PCIeChannel(host=host_if, dev=chip.pci_if)
tt_card_sims.create_chip_sims(simulation, chips)   # assigns the topology, one simulator per chip
```

| Card | Chips | On PCIe |
|---|---|---|
| `N150` | `chip` (Wormhole) | yes |
| `N300` | `left`, `right` (Wormhole), cabled on the card | `left` only; `right` is reached over eth through it |
| `P150` | `chip` (Blackhole) | yes |
| `P300` | `loc0`, `loc1` (Blackhole), cabled on the card | both |

Chips have named ports (`chip.port("eth14_15")`), and `tt_cards.cable(a, b)` connects two of them; lane
*i* at one end meets lane *i* at the other. `t3000()` (four n300) and `quietbox2()` (two p300) cable
cards exactly like ttsim's compiled-in `wh_x8` and `bh_x4` systems, so every chip's topology equals the
compiled one. Other cablings follow the same rules: chip ids go to the PCIe chips first,
Wormhole chips get mesh coordinate `(chip_id, 0)` unless pinned (`chip.mesh = (x, y)`), and
`assign_topology()` refuses a system ttsim cannot run, such as a Wormhole chip more than one cable away from
a chip on PCIe.

```sh
make libttsim TTSIM_CHIP=wh               # builds wh and wh_dist
TTSIM_SYSTEM=n300 simbricks-run --verbose --force --global-input-dir /global_input \
    --workdir /tmp/ttc examples/ttsim_cards.py
```

```
TTSIM CARDS: 2 devices, 1 on PCIe (enumerated in ...)
TTSIM CARDS: PASS devices=2/2 pcie=1/1 opened=2/2
```

Keep the work directory short: the SimBricks sockets live under it, and a Unix socket path is limited to
107 bytes. `examples/ttsim_cards.py` also builds `n150`, `p150`, `p300`, `two-n300`, `t3000` and `quietbox2`.

Multi-chip systems need two changes to SimBricks' orchestration that are not in 0.6.0: interface types
defined outside SimBricks name their own socket kind (`Interface.SOCK_QUEUE_TYPE`), and unconnected
interfaces, such as a chip's unused ports, get no socket. Until they are released, install the orchestration
package from a SimBricks checkout with them (branch `custom-channel-sockpath`):

```sh
pip uninstall -y simbricks-orchestration
pip install --no-deps -e /path/to/simbricks/symphony/orchestration
```

## Guest software and disk images

The guest has to carry Tenstorrent's software: the tt-kmd kernel module for every use, and a user-mode
stack on top of it for the workloads. `image.py` provides each piece as a layer on a SimBricks layered disk
image. Each layer runs one of the packaged scripts in `data/` as root inside the image being built:

```python
from simbricks.imagebuild.guestfs import GuestfsImage
from simbricks.orchestration.system import disk_images
from simbricks.components.tenstorrent.system import image as tt_image

image = GuestfsImage(system, disk_images.Ubuntu2204CustomKernelDiskImage(system))
tt_image.add_tt_metal(image)          # tt-kmd + TT-Metalium / ttnn / PyTorch
host.add_disk(image)
```

| Layer | Installs | Needs | Disk size |
|---|---|---|---|
| `add_tt_kmd` | tt-kmd, built against the image's newest kernel build tree and autoloaded on boot. | — | the base image's |
| `add_tt_metal` | `add_tt_kmd`, plus ttnn (which bundles the TT-Metalium runtime and UMD), CPU-only PyTorch, and the sfpi RISC-V toolchain tt-metal JIT-compiles kernels with. | — | 16G |
| `add_tt_forge` | `add_tt_kmd`, plus TT-Forge's TT-XLA wheel (`pjrt-plugin-tt`) and its sfpi toolchain. | Python 3.12, i.e. an Ubuntu 24.04 base. | 24G |
| `add_tiny_llama` | `add_tt_forge`, plus the TinyLlama demo and its model, resolvable offline. | As `add_tt_forge`. | 32G |

`add_tt_metal` and `add_tt_forge` each bring their own TT-Metalium runtime, so an image gets one or the
other; `tt-forge.sh` refuses to run on an image that already has the ttnn stack.

Versions are pinned in `image.py` (`TTNN_VERSION`, `TORCH_VERSION`, `PJRT_PLUGIN_TT_VERSION`,
`TT_FORGE_REF`, `TINY_LLAMA_REVISION`, …) and can be overridden per call. They are baked into the script
text, so changing one changes the layer's hash and rebuilds rather than reusing a cached image. tt-kmd is
built from its `main` branch by default, and **new commits on it do not** invalidate a cached image — the
hash covers the ref name, not what it points at. Pass a commit as `ref` when that matters.

The build itself needs network (it clones tt-kmd, installs wheels and downloads the model); the simulated
guest does not, since everything it runs is installed at build time.

### The hosts

- **`TenstorrentLinuxHost`** mounts `/proc` and `/sys` — the payload runs as `init=`, so nothing else has —
  and loads the `tenstorrent` module after boot. Enough for an image with `add_tt_kmd`.
- **`TenstorrentUserspaceHost`** additionally prepares the guest for UMD, the user-mode driver under
  TT-Metalium. UMD maps its host-visible scratch memory out of a **1 GiB hugepage** and finds it by scanning
  `/proc/mounts`; its only alternative needs an IOMMU this platform does not have. Contiguous 1 GiB cannot
  be obtained reliably after boot, so the host reserves the pages on the kernel command line
  (`hugepagesz=1G hugepages=N`, one by default) and mounts `hugetlbfs` at `/dev/hugepages-1G`. Use it for
  images with `add_tt_metal`, `add_tt_forge` or `add_tiny_llama`.

### Guest requirements

- **Kernel config.** tt-kmd needs `CONFIG_HWMON` and `CONFIG_DMA_SHARED_BUFFER`; without them `modpost`
  fails on `hwmon_device_register_with_info`, `dma_buf_export` and `dma_buf_move_notify`. The SimBricks
  custom-kernel base images carry both, so the module builds against the kernel the image already boots.
- **AVX2.** `libtt_metal.so` needs it, and QEMU's default `qemu64` CPU has no AVX at all — importing `ttnn`
  on it dies with SIGILL. `QemuSim` runs QEMU with `-cpu Skylake-Server`, so this only matters with other
  host simulators.

## How the adapter works

### BAR discovery and translation

`libttsim` decodes accesses by absolute physical address against the BARs programmed in its config space;
SimBricks assigns BARs host-side and delivers `(bar, offset)`. At startup the adapter sizes each BAR the
standard PCI way — write all-ones, read the mask back, restore the original — and declares what it found,
including the 64-bit and prefetchable flags, in its device intro. From then on it translates
`(bar, offset) → base + offset` and never writes config space again. Nothing about the chip is compiled in,
so one adapter binary serves every single-chip build. What the current builds report:

| BAR | Base (`wh`) | Base (`bh`) | Size (`wh`) | Size (`bh`) | Type (`wh`) | Type (`bh`) |
|---|---|---|---|---|---|---|
| 0 | `0x1_0000_0000` | `0x1_0000_0000` | 512 MiB | 512 MiB | 64-bit, prefetchable | 64-bit, prefetchable |
| 2 | `0x0_C000_0000` | `0x1_2000_0000` | 1 MiB | 1 MiB | 32-bit | 64-bit, prefetchable |
| 4 | `0x8_0000_0000` | `0x8_0000_0000` | 32 MiB | 32 GiB | 64-bit, prefetchable | 64-bit, prefetchable |

The chip advertises **no interrupts** (`interrupt_pin = 0`, no capability list, no MSI/MSI-X), so the
adapter never sends an interrupt message; guest software polls. The one capability the guest does see is a
PCI Express capability synthesized by QEMU, because `TenstorrentAccel` sets the `pcie` parameter.

### The two invariants in `ttsim_bm.cc`

**`libttsim` is not reentrant**, so it is entered from exactly one place. `PollPcie()` never calls into it —
it copies MMIO requests out of their shared-memory slots into a queue, and `DrainDeferredMmio()` is the sole
caller of the MMIO entry points.

**`libttsim`'s DMA callbacks are synchronous** while SimBricks DMA is request/completion asynchronous.
`DmaPumpUntil()` bridges this with a nested poll loop. Safe because DMA callbacks are never nested:
`libttsim` chunks transfers at 4 KiB and issues them sequentially. DMA is initiated from *both*
`libttsim_clock` (a NoC access to the host window) and from an MMIO write to the BAR2 doorbell, which runs
the DMA engine inline, so the pump must work from inside any `libttsim` call.

A corollary that is easy to get wrong: **an outgoing message slot must never be held across a `libttsim`
call.** Slots are handed out and consumed in ring order, so if a nested DMA sent slot N+1 while we still held
an unsent slot N, the peer would block on N — which we could not send until that DMA completed. Every path
completes its `libttsim` call into a local buffer first, then allocates the slot.

### Time

`libttsim_clock(n)` advances `n` steps and time moves only inside it. The chip reports a 1000 MHz AICLK, so
one step is one nanosecond by default (`--clock-freq-mhz`). Unsynchronized, the adapter runs steps in
batches (`--max-batch-clocks`); synchronized, it runs to whatever deadline SimBricks computes, since nothing
can need its attention before then.

### Command line

`TTSimDevSim` builds the adapter's command line (`TTSimCardChipSim` for a chip of a multi-chip system). To
run it by hand:

```
simb_ttsim_bm [PCI-PARAMS-URL [START-TICK]] --lib PATH [--topology FILE --link TILES=URL...] [OPTION...]
```

`PCI-PARAMS-URL` is the SimBricks interface specification
(`listen:<sock>:<shm>:sync=<bool>:latency=<ps>:sync_interval=<ps>`) and `START-TICK` the initial simulation
time in picoseconds. Options are parsed with cxxopts, so `--opt value` and `--opt=value` both work, integers
may be given in hex (`0x…`), and `simb_ttsim_bm --help` prints the full list:

| Option | Default | `TTSimDevSim` attribute | Purpose |
|---|---|---|---|
| `--lib PATH` | *(required)* | `lib_path` | The `libttsim.so` to load. `TTSimDevSim` defaults to `../lib/libttsim_<chip>.so` relative to the adapter. |
| `--clock-freq-mhz N` | `1000` | `clock_freq_mhz` | Device clock; sets the simulated time per `libttsim_clock` step. |
| `--max-batch-clocks N` | `500` | `max_batch_clocks` | Clock steps per batch in unsynchronized runs. Larger is faster but services MMIO less promptly. |
| `--bar4-size N` | as reported | `bar4_size` | Override BAR4's size, in bytes. |
| `--progress-secs S` | `10` | — | Seconds between progress lines on stderr; `0` disables them. |
| `--topology FILE` | — | *(written by `TTSimCardChipSim`)* | The chip's identity and eth peers, for a topology-free build (`*_dist`), which requires it. |
| `--link TILES=URL` | — | *(one per cabled port)* | An eth cable: this chip's eth tiles on it in lane order, and its SimBricks parameters, e.g. `8,9=listen:…`. Repeatable. |
| `--start-tick N` | `0` | `_start_tick` | `START-TICK`, for a chip without a PCI parameters url. |

With `--link`, the PCI parameters url is optional: most chips of a system have no host link. When the links
come up, both ends exchange which chip and eth tiles each is and expects at the other end, and refuse a
miswired cable. A chip exits when the host or any chip it is cabled to does, and tells its other peers, so a
whole system stops together.

Anything in `TTSimDevSim.extra_args` is appended verbatim, e.g. `dev_sim.extra_args = "--progress-secs 0"`.

## Local development

The Makefile targets are deliberately split so that, while working on this repo, you can build and test the
adapter or the Python packages **directly** — without going through the conda packaging defined here.
Install any *other* SimBricks dependencies from the conda channel and iterate on just the piece you are
changing.

### Adapter

```sh
# Build libttsim for TTSIM_CHIP and ttsim_bm/simb_ttsim_bm (this is also what
# a bare `make` does). Point the SimBricks include/lib dirs at your env (e.g.
# your conda prefix) so it can link.
make ttsim-build \
    SIMBRICKS_INC_DIR="$CONDA_PREFIX/include" \
    SIMBRICKS_LIB_DIR="$CONDA_PREFIX/lib"

# Install the adapter as $(PREFIX)/bin/simb_ttsim_bm and the library as
# $(PREFIX)/lib/libttsim_$(TTSIM_CHIP).so. This builds first, so pass the same
# variables as above.
make ttsim-install PREFIX=/path/to/prefix ...

# Reset the build.
make clean
```

The dev container appends `ttsim_bm/` to `PATH`, so there a fresh `make ttsim-build` is what `TTSimDevSim`
runs, with no install step — unless `simbricks-tenstorrent-sim-bm-bin` is installed too, which comes first
on `PATH`.

### Python packages

```sh
# Editable installs — iterate on the python code without reinstalling.
# The system package is installed first so the simulation package's imports resolve.
make ttsim-python-develop
```

## Make target reference

| Target | Description |
|---|---|
| `ttsim-build` (default) | Build `libttsim` for `$(TTSIM_CHIP)` and the adapter binary. |
| `ttsim-install` | Install the adapter as `$(PREFIX)/bin/simb_ttsim_bm` and the libraries as `$(PREFIX)/lib/libttsim_$(TTSIM_CHIP).so` and `libttsim_$(TTSIM_CHIP)_dist.so` (builds `ttsim-build` first). |
| `libttsim` | Build `ttsim/src/_out/$(TTSIM_CHIP)/libttsim.so` and its topology-free sibling `$(TTSIM_CHIP)_dist` from the `ttsim/` submodule, initializing it if needed. |
| `all` | Build all conda packages (alias for `conda-packages`). |
| `conda-packages` | Build all three conda packages in dependency order. |
| `ttsim-sys-py-conda` | Build the `simbricks-tenstorrent-sys-py` conda package. |
| `ttsim-sim-bm-py-conda` | Build the `simbricks-tenstorrent-sim-bm-py` conda package (builds `ttsim-sys-py-conda` first). |
| `ttsim-sim-bm-bin-conda` | Build the `simbricks-tenstorrent-sim-bm-bin` conda package. |
| `ttsim-python-develop` | Editable (`pip install -e`) installs of both python packages. |
| `pypi-build` / `pypi-publish` | Build / publish the python wheels with poetry. |
| `clean` | Remove the adapter's build artifacts, the python `dist/` dirs and ttsim's `src/_out/`. |

### Useful variables

| Variable | Default | Purpose |
|---|---|---|
| `TTSIM_CHIP` | `wh` | Which `libttsim.so` `make libttsim` builds and `make ttsim-install` installs (`wh` or `bh`). |
| `PREFIX` | `$(pwd)/out` | Install prefix for `ttsim-install`. |
| `SIMBRICKS_INC_DIR` | `$(PREFIX)/include` | SimBricks headers for the adapter build. |
| `SIMBRICKS_LIB_DIR` | `$(PREFIX)/lib` | SimBricks static libs (`libparser.a`, `libpcie.a`, `libbase.a`) the adapter links against. |
| `PYTHON` | `python` | Interpreter used for `ttsim-python-develop`. |
| `SIMB_CONDA_CHANNEL` | `-c https://conda.simbricks.io/latest` | Channel searched by `conda build` for external SimBricks deps. |
| `OUTPUT_FOLDER` | *(unset)* | If set, passed to `conda build --output-folder`. |

## Using it in a virtual prototype

With the packages installed, the Tenstorrent classes are imported from the shared
`simbricks.components.tenstorrent` namespace and wired up like any other SimBricks PCIe device:

```python
from simbricks.components.qemu.simulation import qemu as qemu_sim
from simbricks.components.tenstorrent.simulation.behavioral import ttsim as tt_bm
from simbricks.components.tenstorrent.system import image as tt_image
from simbricks.components.tenstorrent.system import ttsim as tt_sys
from simbricks.imagebuild.guestfs import GuestfsImage
from simbricks.orchestration.helpers import instantiation as inst_helpers
from simbricks.orchestration.simulation import base as sim_base
from simbricks.orchestration.system import base as sys_base
from simbricks.orchestration.system import disk_images
from simbricks.orchestration.system import pcie as sys_pcie

system = sys_base.System()

host = tt_sys.TenstorrentLinuxHost(system)
image = GuestfsImage(system, disk_images.Ubuntu2204CustomKernelDiskImage(system))
tt_image.add_tt_kmd(image)
host.add_disk(image)
host.add_disk(disk_images.LinuxConfigDiskImage(system, host))

accel = tt_sys.TenstorrentAccel(system, chip="wh")
host_if = sys_pcie.PCIeHostInterface(host)
host.add_if(host_if)
sys_pcie.PCIeChannel(host=host_if, dev=accel._pci_if)

simulation = sim_base.Simulation(name="ttsim", system=system)
host_sim = qemu_sim.QemuSim(simulation)
host_sim.add(host)
dev_sim = tt_bm.TTSimDevSim(simulation)   # or lib_path="/path/to/libttsim.so"
dev_sim.add(accel)

instantiations = [inst_helpers.simple_instantiation(simulation)]
```

Complete, runnable experiments are in [`examples/`](examples/); see
[Running the examples](#running-the-examples).

## Status and known issues

- **Blackhole** is implemented (device ID `0xB140`), but only Wormhole is exercised by the examples. Its
  32 GiB BAR4 needs adequate guest MMIO space.
- **Multi-chip** runs one process per chip ([Multi-chip systems](#multi-chip-systems)). `TTSimDevSim` with a
  compiled-in multi-chip build (`wh_x2`, …) still presents only device 0. Eth tunneling reaches chips one
  cable from a PCIe chip, as in ttsim's own systems.
- **Fatal errors.** Any `libttsim` contract violation prints a diagnostic and `_Exit(1)`s the whole adapter
  process; there is no way to catch it. The adapter validates BAR ranges and access sizes at its boundary so
  the common cases produce a readable message first.

## Versioning

`conda-recipes/conda_build_config.yaml`'s `simbricks_version` is the single source of truth for the conda
package versions built here, and for the `==` pins between them (`sim-bm-bin` → `sim-bm-py` and `sys-py`,
`sim-bm-py` → `sys-py`). It MUST stay in sync with the `version` in both `ttsim_sys_py/pyproject.toml` and
`ttsim_sim_bm_py/pyproject.toml`, which drive the versions of the built wheels. External dependencies (e.g.
`simbricks-lib`) are not tied to it; they carry their own `>=` bounds since they release independently.
