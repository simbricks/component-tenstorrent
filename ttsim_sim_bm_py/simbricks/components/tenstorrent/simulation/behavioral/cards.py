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

"""One ttsim process per chip of a multi-chip system (system.cards)."""

from __future__ import annotations

import os
import shutil
import typing as tp

import typing_extensions as tpe

from simbricks.components.tenstorrent.system import cards as tt_cards
from simbricks.orchestration.instantiation import base as inst_base
from simbricks.orchestration.instantiation import socket as inst_socket
from simbricks.orchestration.simulation import base as sim_base
from simbricks.orchestration.system import base as sys_base
from simbricks.orchestration.system import pcie as sys_pcie
from simbricks.utils import base as utils_base


class TTSimCardChipSim(sim_base.Simulator):
    """Runs one chip of a multi-chip system (a `TenstorrentChip`) in its own
    ttsim process.

    The adapter (`simb_ttsim_bm`) runs a topology-free libttsim build
    (`libttsim_<arch>_dist.so`) and gets the chip's place in the system from a
    topology file this simulator writes when the run is prepared. Each cabled
    port becomes a `--link`; the PCIe interface, if the chip has one and it is
    connected, the usual PCI parameters url.

    Of two cabled chips, the one with the lower chip id listens, so start order
    follows chip ids and never cycles.
    """

    def __init__(
        self,
        simulation: sim_base.Simulation,
        lib_path: str | None = None,
        name: str = "",
    ) -> None:
        super().__init__(simulation=simulation, executable="simb_ttsim_bm", name=name)
        #: Path to a topology-free libttsim.so, e.g.
        #: ttsim/src/_out/wh_dist/libttsim.so. If None, the
        #: libttsim_<arch>_dist.so installed next to the adapter, in ../lib.
        self.lib_path: str | None = lib_path
        #: Device clock; one step of libttsim_clock is 1 ns by default.
        self.clock_freq_mhz: int = 1000
        #: Clock steps run between SimBricks polls on unsynchronized links.
        self.max_batch_clocks: int = 500
        if not name:
            self.name = f"TTSimCardChipSim-{self._id}"

    def full_name(self) -> str:
        return "ttsim." + self.name

    def resreq_cores(self) -> int:
        return 1

    def resreq_mem(self) -> int:
        # As TTSimDevSim: a large DRAM reservation, touched lazily.
        return 4096

    def start_delay(self) -> int:
        # The adapter creates its listening sockets right after libttsim_init,
        # and the runner waits for those anyway.
        return 1

    def add(self, chip: tt_cards.TenstorrentChip) -> None:
        utils_base.has_expected_type(chip, tt_cards.TenstorrentChip)
        if len(self._components) >= 1:
            raise RuntimeError("TTSimCardChipSim simulates exactly one chip")
        super().add(chip)

    @property
    def chip(self) -> tt_cards.TenstorrentChip:
        chips = self.filter_components_by_type(ty=tt_cards.TenstorrentChip)
        if len(chips) != 1:
            raise RuntimeError(f"{self.name} simulates no chip; add() one")
        return chips[0]

    def supported_socket_types(self, interface: sys_base.Interface) -> set[inst_socket.SockType]:
        if isinstance(interface, sys_pcie.PCIeDeviceInterface):
            return {inst_socket.SockType.LISTEN}
        if isinstance(interface, tt_cards.TTLinkInterface):
            far = interface.get_opposing_interface()
            assert isinstance(far, tt_cards.TTLinkInterface)
            if self.chip.identity["chip_id"] < far.chip.identity["chip_id"]:
                return {inst_socket.SockType.LISTEN}
            return {inst_socket.SockType.CONNECT}
        return set()

    def topology_path(self, inst: inst_base.Instantiation) -> str:
        return inst.env.tmp_simulation_files(f"{self.full_name()}-{self._id}.topology")

    async def prepare(self, inst: inst_base.Instantiation) -> None:
        await super().prepare(inst)
        path = self.topology_path(inst)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(tt_cards.topology_file_text(self.chip))

    def run_cmd(self, inst: inst_base.Instantiation) -> str:
        chip = self.chip
        cmd = self._executable
        if chip.has_pcie and chip.pci_if.is_connected():
            cmd += f" {self.get_interface_url(inst, chip.pci_if)}"
        cmd += f" --start-tick {self._start_tick}"
        cmd += f" --lib {self.lib_path or self._installed_lib(chip.arch)}"
        cmd += f" --topology {self.topology_path(inst)}"
        for port in chip.ports:
            if port.is_connected():
                lanes = ",".join(str(t) for t in port.lanes)
                cmd += f" --link {lanes}={self.get_interface_url(inst, port)}"
        cmd += f" --clock-freq-mhz {self.clock_freq_mhz}"
        cmd += f" --max-batch-clocks {self.max_batch_clocks}"
        if self.extra_args:
            cmd += " " + self.extra_args
        return cmd

    def _installed_lib(self, arch: str) -> str:
        exe = shutil.which(self._executable)
        if exe is None:
            raise RuntimeError(f"{self._executable} not found on PATH")
        lib = os.path.normpath(
            os.path.join(os.path.dirname(exe), "..", "lib", f"libttsim_{arch}_dist.so")
        )
        if not os.path.isfile(lib):
            raise RuntimeError(f"{lib} not found; set TTSimCardChipSim.lib_path")
        return lib

    def toJSON(self) -> dict:
        json_obj = super().toJSON()
        json_obj["lib_path"] = self.lib_path
        json_obj["clock_freq_mhz"] = self.clock_freq_mhz
        json_obj["max_batch_clocks"] = self.max_batch_clocks
        return json_obj

    @classmethod
    def fromJSON(cls, simulation: sim_base.Simulation, json_obj: dict) -> tpe.Self:
        instance = super().fromJSON(simulation, json_obj)
        instance.lib_path = utils_base.get_json_attr_top(json_obj, "lib_path")
        instance.clock_freq_mhz = utils_base.get_json_attr_top(json_obj, "clock_freq_mhz")
        instance.max_batch_clocks = utils_base.get_json_attr_top(json_obj, "max_batch_clocks")
        return instance


def create_chip_sims(
    simulation: sim_base.Simulation,
    chips: sys_base.System | tp.Iterable[tt_cards.TenstorrentChip],
    lib_path: str | None = None,
) -> list[TTSimCardChipSim]:
    """Assign the chips their topology and give each its own simulator, in chip
    id order. `chips` is a system (for all of its chips) or the chips of one."""
    chips = tt_cards._chips_of(chips)
    tt_cards.assign_topology(chips)
    sims = []
    for chip in sorted(chips, key=lambda c: c.identity["chip_id"]):
        sim = TTSimCardChipSim(
            simulation, lib_path=lib_path, name=f"chip{chip.identity['chip_id']}"
        )
        sim.add(chip)
        sims.append(sim)
    return sims
