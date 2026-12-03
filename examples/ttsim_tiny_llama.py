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

"""Run Tenstorrent's TinyLlama demo on the simulated Tenstorrent accelerator.

TT-Forge compiles the PyTorch model in the guest and runs one forward pass of
TinyLlama-1.1B on the chip, which is libttsim behind the SimBricks PCIe adapter.
The image is built by the run itself: the base image plus the tt-kmd, TT-Forge
and TinyLlama layers. The model is baked into the image, so the guest needs no
network.

    simbricks-run --verbose --force --global-input-dir /global_input \\
        examples/ttsim_tiny_llama.py

Expect a very long run: on top of kernel compilation and core initialization,
about 2 GiB of weights are written to the chip through the PCIe adapter.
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

#: Chip to simulate; selects the libttsim.so build below.
CHIP = "bh"

#: Built from the ttsim submodule by `make libttsim TTSIM_CHIP=...`.
TTSIM_LIB = os.path.normpath(
    os.path.join(_HERE, "..", "ttsim", "src", "_out", CHIP, "libttsim.so")
)

#: Run the device and the host in lockstep. Off here: `libttsim` is a functional
#: model, so the synchronized run costs wall-clock time without buying accuracy.
SYNC = False

#: Wall-clock ceiling for the demo, in seconds.
DEMO_TIMEOUT = 6 * 60 * 60

#: Run as one shell script in the guest, so the environment the profile scripts
#: set up carries over to the lines below them.
TINY_LLAMA_CMDS = [
    ". /etc/profile.d/tt-forge.sh",
    ". /etc/profile.d/tt-tiny-llama.sh",
    # `|| rc=$?` so a non-zero exit cannot abort the script under `set -e`.
    "rc=0",
    f'timeout {DEMO_TIMEOUT} python3.12 "$TINY_LLAMA_DEMO" || rc=$?',
    # The demo prints its predictions but no verdict of its own.
    'if [ $rc -eq 0 ]; then echo "TTSIM TINYLLAMA: PASS"; fi',
    f'if [ $rc -eq 124 ]; then echo "TTSIM TINYLLAMA: FAIL timed out after {DEMO_TIMEOUT}s"; fi',
    'if [ $rc -ne 0 ] && [ $rc -ne 124 ]; then echo "TTSIM TINYLLAMA: FAIL exit $rc"; fi',
]


def make_instantiation():
    system = sys_base.System()

    host = tt_sys.TenstorrentUserspaceHost(system)
    host.name = "host"
    # Guest RAM in MiB, on top of which the 1 GiB hugepages are reserved. The
    # weights are 4 GiB on disk and are held more than once while the model is
    # cast, moved to the device and compiled.
    host.memory = 16384
    host.cores = 4
    host.cpu_freq = "3GHz"
    # 24.04, not 22.04: the TT-Forge wheel needs Python 3.12.
    image = GuestfsImage(system, disk_images.Ubuntu2404CustomKernelDiskImage(system))
    tt_image.add_tiny_llama(image)
    host.add_disk(image)
    host.add_disk(disk_images.LinuxConfigDiskImage(system, host))
    host.add_app(sys_app.GenericRawCommandApplication(host, TINY_LLAMA_CMDS))

    accel = tt_sys.TenstorrentAccel(system, chip=CHIP)
    accel.name = "ttsim"

    host_if = sys_pcie.PCIeHostInterface(host)
    host.add_if(host_if)
    sys_pcie.PCIeChannel(host=host_if, dev=accel._pci_if)

    simulation = sim_base.Simulation(name="ttsim-tiny-llama", system=system)

    host_sim = qemu_sim.QemuSim(simulation)
    host_sim.name = "host"
    host_sim.add(host)
    host_sim.wait_terminate = True

    dev_sim = tt_bm.TTSimDevSim(simulation, lib_path=TTSIM_LIB)
    dev_sim.name = "ttsim"
    # Clock steps the device runs between SimBricks polls. tt-metal drives a lot
    # of MMIO, and a request arriving mid-batch waits for the batch to finish.
    dev_sim.max_batch_clocks = 64
    dev_sim.add(accel)

    if SYNC:
        sim_helpers.enable_sync_simulation(
            simulation, amount=500, ratio=utils_base.Time.Nanoseconds
        )
    else:
        sim_helpers.disalbe_sync_simulation(simulation)

    return inst_helpers.simple_instantiation(simulation)


instantiations = [make_instantiation()]