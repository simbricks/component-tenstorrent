# Copyright 2026 SimBricks
#
# Permission is hereby granted, free of charge, to any person obtaining
# a copy of this software and associated documentation files (the
# "Software"), to deal in the Software without restriction, including
# without limitation the rights to use, copy, modify, merge, publish,
# distribute, sublicense, and/or sell copies of the Software, and to
# permit persons to whom the Software is furnished to do so, subject to
# the following conditions:
#
# The above copyright notice and this permission notice shall be
# included in all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
# EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
# MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
# IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
# CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
# TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
# SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

"""Run a PyTorch matrix multiply on the simulated Tenstorrent accelerator.

The full stack runs in the guest -- ttnn, TT-Metalium (which JIT-compiles the
Tensix kernels), UMD, and tt-kmd -- while the chip itself is libttsim behind the
SimBricks PCIe adapter. The image is built by the run itself: the base image
plus a tt-kmd layer and a TT-Metalium layer.

    rm -rf out   # --force re-uses the run id but does not clear the directory
    simbricks-run --verbose --force --global-input-dir /global_input \\
        examples/ttsim_matmul.py

Expect a long run either way: tt-metal compiles kernels and initializes every
Tensix core before the first operation dispatches.
"""

from __future__ import annotations

import os

from simbricks.components.qemu.simulation import qemu as qemu_sim
from simbricks.components.tenstorrent.simulation.behavioral import ttsim as tt_bm
from simbricks.components.tenstorrent.system import image as tt_image
from simbricks.components.tenstorrent.system import ttsim as tt_sys
from simbricks.imagebuild.guestfs import GuestfsImage
from simbricks.orchestration.helpers import instantiation as inst_helpers
from simbricks.orchestration.helpers import simulation as sim_helpers
from simbricks.orchestration.simulation import base as sim_base
from simbricks.orchestration.system import base as sys_base
from simbricks.orchestration.system import disk_images
from simbricks.orchestration.system import pcie as sys_pcie
from simbricks.orchestration.system.host import app as sys_app
from simbricks.utils import base as utils_base

#: Paths are resolved against this script, not the working directory the run is
#: launched from.
_HERE = os.path.dirname(os.path.abspath(__file__))

TTSIM_LIB = os.environ.get(
    "TTSIM_LIB",
    os.path.normpath(os.path.join(_HERE, "..", "..", "ttsim/src/_out/release_wh/libttsim.so")),
)
#: Image the layers are built on, under the run's global input directory.
BASE_IMAGE = os.environ.get("TTSIM_BASE_IMAGE", "base")
#: What goes into the image. Changing any of these rebuilds it from the last
#: layer that still matches, rather than from the base.
TT_KMD_REF = os.environ.get("TT_KMD_REF", tt_image.TT_KMD_REF)
TTNN_VERSION = os.environ.get("TTNN_VERSION", tt_image.TTNN_VERSION)
TORCH_VERSION = os.environ.get("TORCH_VERSION", tt_image.TORCH_VERSION)

#: Square matrix dimension. 32 is one Tensix tile, the smallest shape ttnn can
#: place on the device without padding.
SIZE = int(os.environ.get("TTSIM_MATMUL_SIZE", "32"))
#: Guest RAM in MiB, on top of which the 1 GiB hugepages are reserved.
MEMORY = int(os.environ.get("TTSIM_MEMORY", "6144"))
#: Clock steps the device runs between SimBricks polls. tt-metal drives a lot of
#: MMIO, and a request arriving mid-batch waits for the batch to finish.
MAX_BATCH_CLOCKS = int(os.environ.get("TTSIM_MAX_BATCH_CLOCKS", "64"))

#: The demo workload, shipped from next to this script into the guest image.
DEMO_SRC = os.path.join(_HERE, "tt_matmul_demo.py")
DEMO_DST = "/usr/local/bin/tt_matmul_demo.py"
#: Wall-clock ceiling on the demo, so a hang ends the run with a diagnosable
#: message rather than sitting until the orchestration's own timeout fires.
TIMEOUT_S = int(os.environ.get("TTSIM_TIMEOUT_S", "7200"))
LOG_LEVEL = os.environ.get("TT_METAL_LOGGER_LEVEL", "Info")

MATMUL_CMD = (
    ". /etc/profile.d/tt-metal.sh;"
    f" export TT_METAL_LOGGER_LEVEL={LOG_LEVEL};"
    f" export TT_DEMO_M={SIZE} TT_DEMO_K={SIZE} TT_DEMO_N={SIZE};"
    # `|| rc=$?` so a non-zero exit cannot abort the script under `set -e`.
    " rc=0;"
    f" timeout {TIMEOUT_S} python3 {DEMO_DST} || rc=$?;"
    f' if [ $rc -eq 124 ]; then echo "TTSIM MATMUL: FAIL timed out after {TIMEOUT_S}s";'
    ' elif [ $rc -ne 0 ]; then echo "TTSIM MATMUL: FAIL exit $rc"; fi'
)


def make_instantiation():
    system = sys_base.System()

    host = tt_sys.TenstorrentMetalHost(system)
    host.name = "host"
    host.memory = MEMORY
    host.cores = 4
    host.cpu_freq = "3GHz"
    image = GuestfsImage(system, disk_images.DistroDiskImage(system, name=BASE_IMAGE))
    tt_image.add_tt_metal(
        image, ref=TT_KMD_REF, ttnn_version=TTNN_VERSION, torch_version=TORCH_VERSION
    )
    image.copy_in(DEMO_SRC, DEMO_DST, mode=0o755)
    host.add_disk(image)
    host.add_disk(disk_images.LinuxConfigDiskImage(system, host))
    host.add_app(sys_app.GenericRawCommandApplication(host, [MATMUL_CMD]))

    accel = tt_sys.TenstorrentAccel(system, chip="wh")
    accel.name = "ttsim"

    host_if = sys_pcie.PCIeHostInterface(host)
    host.add_if(host_if)
    sys_pcie.PCIeChannel(host=host_if, dev=accel._pci_if)

    simulation = sim_base.Simulation(name="ttsim-matmul", system=system)

    host_sim = qemu_sim.QemuSim(simulation)
    host_sim.name = "host"
    host_sim.add(host)
    host_sim.wait_terminate = True

    dev_sim = tt_bm.TTSimDevSim(simulation, lib_path=TTSIM_LIB)
    dev_sim.name = "ttsim"
    dev_sim.max_batch_clocks = MAX_BATCH_CLOCKS
    dev_sim.add(accel)

    if os.environ.get("TTSIM_SYNC", "0") == "1":
        sim_helpers.enable_sync_simulation(
            simulation, amount=500, ratio=utils_base.Time.Nanoseconds
        )
    else:
        sim_helpers.disalbe_sync_simulation(simulation)

    return inst_helpers.simple_instantiation(simulation)


instantiations = [make_instantiation()]
