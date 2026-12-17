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

"""A multi-chip Tenstorrent system built from cards, one ttsim process per chip.

Pick the system with TTSIM_SYSTEM:

    n150, p150        one card, one chip
    n300              one card, two chips, only one on PCIe (default)
    p300              one card, two chips, both on PCIe
    two-n300          two n300 cards cabled together
    t3000             four n300 cards (Wormhole T3000 / LoudBox)
    quietbox2         two p300 cards (Blackhole QuietBox 2)

Each chip runs in its own simb_ttsim_bm process on a topology-free libttsim
build, its eth cables are SimBricks channels between those processes, and the
host gets one PCIe link per chip that has one. The guest enumerates the chips
with ttnn and opens each (tt_cards_demo.py).

    TTSIM_SYSTEM=n300 simbricks-run --verbose --force \\
        --global-input-dir /global_input --workdir /tmp/ttc examples/ttsim_cards.py

Keep the work directory short: the SimBricks sockets live under it, and a Unix
socket path is limited to 107 bytes.
"""

from __future__ import annotations

import os

from simbricks.components.qemu.simulation import qemu as qemu_sim
from simbricks.components.tenstorrent.simulation.behavioral import cards as tt_card_sims
from simbricks.components.tenstorrent.system import cards as tt_cards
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

_HERE = os.path.dirname(os.path.abspath(__file__))

TTSIM_SYSTEM = os.environ.get("TTSIM_SYSTEM", "n300")

#: The topology-free libttsim builds, one per arch.
TTSIM_LIBS = {
    arch: os.path.normpath(
        os.path.join(_HERE, "..", "ttsim", "src", "_out", f"{arch}_dist", "libttsim.so")
    )
    for arch in ("wh", "bh")
}

#: Run the chips and the host in lockstep. Off: libttsim is a functional model.
SYNC = False

DEMO_SRC = os.path.join(_HERE, "tt_cards_demo.py")
DEMO_DST = "/usr/local/bin/tt_cards_demo.py"

#: tt-metal's name for each arch; the image's profile defaults to Wormhole.
ARCH_NAMES = {"wh": "wormhole_b0", "bh": "blackhole"}


def build_chips(system: sys_base.System, which: str) -> list[tt_cards.TenstorrentChip]:
    if which == "n150":
        return tt_cards.N150(system).chips
    if which == "p150":
        return tt_cards.P150(system).chips
    if which == "n300":
        return tt_cards.N300(system).chips
    if which == "p300":
        return tt_cards.P300(system).chips
    if which == "t3000":
        return tt_cards.t3000(system)
    if which == "quietbox2":
        return tt_cards.quietbox2(system)
    if which == "two-n300":
        # The first two cards of a T3000: left chips cabled to each other, and
        # right chips too, laid out as in the T3000 mesh.
        a, b = tt_cards.N300(system), tt_cards.N300(system)
        tt_cards.cable(a.left.port("eth14_15"), b.left.port("eth14_15"))
        tt_cards.cable(a.right.port("eth6_7"), b.right.port("eth6_7"))
        a.left.mesh, b.left.mesh, a.right.mesh, b.right.mesh = (1, 0), (1, 1), (0, 0), (0, 1)
        return [a.left, b.left, a.right, b.right]
    raise ValueError(f"unknown TTSIM_SYSTEM '{which}'")


def make_instantiation():
    system = sys_base.System()
    chips = build_chips(system, TTSIM_SYSTEM)
    arch = chips[0].arch
    pcie_chips = [c for c in chips if c.has_pcie]

    # UMD wants a 1 GiB hugepage of host memory per PCIe chip.
    host = tt_sys.TenstorrentUserspaceHost(system, hugepages=len(pcie_chips))
    host.name = "host"
    host.memory = 5120 + 1024 * len(pcie_chips)
    host.cores = 4
    host.cpu_freq = "3GHz"
    image = GuestfsImage(system, disk_images.Ubuntu2204CustomKernelDiskImage(system))
    tt_image.add_tt_metal(image)
    image.copy_in(DEMO_SRC, DEMO_DST, mode=0o755)
    host.add_disk(image)
    host.add_disk(disk_images.LinuxConfigDiskImage(system, host))
    host.add_app(
        sys_app.GenericRawCommandApplication(
            host,
            [
                ". /etc/profile.d/tt-metal.sh",
                f"export ARCH_NAME={ARCH_NAMES[arch]}",
                "rc=0",
                f"timeout 7200 python3 {DEMO_DST} {len(chips)} {len(pcie_chips)} || rc=$?",
                'if [ $rc -eq 124 ]; then echo "TTSIM CARDS: FAIL timed out after 7200s"; fi',
            ],
        )
    )
    for chip in pcie_chips:
        host_if = sys_pcie.PCIeHostInterface(host)
        host.add_if(host_if)
        sys_pcie.PCIeChannel(host=host_if, dev=chip.pci_if)

    simulation = sim_base.Simulation(name=f"ttsim-cards-{TTSIM_SYSTEM}", system=system)

    host_sim = qemu_sim.QemuSim(simulation)
    host_sim.name = "host"
    host_sim.add(host)
    host_sim.wait_terminate = True

    for sim in tt_card_sims.create_chip_sims(simulation, chips, lib_path=TTSIM_LIBS[arch]):
        # As in ttsim_matmul.py: tt-metal drives a lot of MMIO, and eth tunnels
        # it to the chips behind; a message arriving mid-batch waits for it.
        sim.max_batch_clocks = 64

    if SYNC:
        sim_helpers.enable_sync_simulation(simulation, sync_period="500ns")
    else:
        sim_helpers.disalbe_sync_simulation(simulation)

    return inst_helpers.simple_instantiation(simulation)


instantiations = [make_instantiation()]
