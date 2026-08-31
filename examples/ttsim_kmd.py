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

"""Boot a Linux guest that binds the simulated accelerator with Tenstorrent's
real kernel driver, tt-kmd.

The image is built by the run itself: the SimBricks base image plus a layer that
compiles tt-kmd against the kernel already in it.

    simbricks-run --verbose --force --global-input-dir /global_input \\
        examples/ttsim_kmd.py

Set TTSIM_SYNC=1 to run the device and the host in lockstep.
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
TT_KMD_REF = os.environ.get("TT_KMD_REF", tt_image.TT_KMD_REF)

#: The driver's own probe output is already on the guest console, so all this
#: has to do is confirm the chardev and print one grep-able verdict.
KMD_CHECK = [
    "ls -l /dev/tenstorrent/ 2>&1 || echo 'no /dev/tenstorrent'",
    (
        "if [ -e /dev/tenstorrent/0 ]; then"
        " echo 'TTSIM KMD: PASS /dev/tenstorrent/0 present';"
        " else echo 'TTSIM KMD: FAIL no chardev'; fi"
    ),
]


def make_instantiation():
    system = sys_base.System()

    host = tt_sys.TenstorrentLinuxHost(system)
    host.name = "host"
    host.memory = 4096
    host.cores = 2
    host.cpu_freq = "3GHz"
    image = GuestfsImage(system, disk_images.DistroDiskImage(system, name=BASE_IMAGE))
    tt_image.add_tt_kmd(image, ref=TT_KMD_REF)
    host.add_disk(image)
    host.add_disk(disk_images.LinuxConfigDiskImage(system, host))
    host.add_app(sys_app.GenericRawCommandApplication(host, KMD_CHECK))

    accel = tt_sys.TenstorrentAccel(system, chip="wh")
    accel.name = "ttsim"

    host_if = sys_pcie.PCIeHostInterface(host)
    host.add_if(host_if)
    sys_pcie.PCIeChannel(host=host_if, dev=accel._pci_if)

    simulation = sim_base.Simulation(name="ttsim-kmd", system=system)

    host_sim = qemu_sim.QemuSim(simulation)
    host_sim.name = "host"
    host_sim.add(host)
    host_sim.wait_terminate = True

    dev_sim = tt_bm.TTSimDevSim(simulation, lib_path=TTSIM_LIB)
    dev_sim.name = "ttsim"
    if "TTSIM_MAX_BATCH_CLOCKS" in os.environ:
        dev_sim.max_batch_clocks = int(os.environ["TTSIM_MAX_BATCH_CLOCKS"])
    if "TTSIM_EXTRA_ARGS" in os.environ:
        dev_sim.extra_args = os.environ["TTSIM_EXTRA_ARGS"]
    dev_sim.add(accel)

    if os.environ.get("TTSIM_SYNC", "0") == "1":
        sim_helpers.enable_sync_simulation(
            simulation, amount=500, ratio=utils_base.Time.Nanoseconds
        )
    else:
        sim_helpers.disalbe_sync_simulation(simulation)

    return inst_helpers.simple_instantiation(simulation)


instantiations = [make_instantiation()]
