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

"""Multi-chip Tenstorrent systems built from cards, one simulator per chip.

A system is described the way it is built: cards (`N150`, `N300`, `P150`,
`P300`), each holding one or two `TenstorrentChip`s, and eth cables between the
chips' ports (`TTLinkChannel`). `t3000()` and `quietbox2()` build the two
standard systems. `assign_topology()` then derives what each chip needs to know
about its place in the system: its chip id, board id, mesh coordinate and the
far end of each of its eth tiles. `topology_file_text()` renders that for the
chip's ttsim process (`simb_ttsim_bm --topology`).

The presets reproduce ttsim's compiled-in systems exactly (wh_x2, wh_x8, bh_x2,
bh_x4); defaults for other cablings follow the same rules.
"""

from __future__ import annotations

import dataclasses
import typing as tp

import typing_extensions as tpe

from simbricks.orchestration.system import base as sys_base
from simbricks.orchestration.system import pcie as sys_pcie
from simbricks.utils import base as utils_base

from .ttsim import TT_CHIPS

#: Eth tiles per chip, by arch.
NUM_ETH_TILES = {"wh": 16, "bh": 14}


class TTLinkInterface(sys_base.Interface):
    """A port of a chip: the eth tiles a cable to another chip plugs into.

    `lanes` lists the chip's eth tiles in the cable's lane order: lane i at one
    end of a cable meets lane i at the other.
    """

    INTERFACE_PROTOCOL_TYPE = "ttlink"

    def __init__(self, chip: TenstorrentChip, port: str, lanes: tp.Sequence[int]) -> None:
        super().__init__(chip)
        #: Name of the port on its chip, e.g. "eth14_15".
        self.port: str = port
        self.lanes: list[int] = list(lanes)

    @property
    def chip(self) -> TenstorrentChip:
        chip = self.component
        assert isinstance(chip, TenstorrentChip)
        return chip

    def connect(self, c: sys_base.Channel) -> None:
        utils_base.has_expected_type(c, TTLinkChannel)
        super().connect(c)

    def __repr__(self) -> str:
        return f"{self.chip.name}.{self.port}"

    def toJSON(self) -> dict:
        json_obj = super().toJSON()
        json_obj["port"] = self.port
        json_obj["lanes"] = self.lanes
        return json_obj

    @classmethod
    def fromJSON(cls, system: sys_base.System, json_obj: dict) -> tpe.Self:
        instance = super().fromJSON(system, json_obj)
        instance.port = utils_base.get_json_attr_top(json_obj, "port")
        instance.lanes = list(utils_base.get_json_attr_top(json_obj, "lanes"))
        return instance


class TTLinkChannel(sys_base.Channel):
    """An eth cable between ports of two chips of the same arch, with as many
    lanes at each end. It carries ttsim's eth traffic, not Ethernet: it cannot
    connect to a NIC or a switch."""

    def __init__(self, a: TTLinkInterface, b: TTLinkInterface) -> None:
        for end in (a, b):
            if not isinstance(end, TTLinkInterface):
                raise TypeError(f"a TTLinkChannel connects TTLinkInterfaces, not {end!r}")
        if a.chip is b.chip:
            raise ValueError(f"cable from {a!r} to {b!r} loops back to the same chip")
        if a.chip.arch != b.chip.arch:
            raise ValueError(
                f"cable from {a!r} ({a.chip.arch}) to {b!r} ({b.chip.arch}) joins two archs"
            )
        if len(a.lanes) != len(b.lanes):
            raise ValueError(
                f"cable from {a!r} ({len(a.lanes)} lanes) to {b!r} ({len(b.lanes)} lanes) "
                "has different lane counts at its ends"
            )
        super().__init__(a, b)


def cable(a: TTLinkInterface, b: TTLinkInterface) -> TTLinkChannel:
    """Connect two ports with an eth cable."""
    return TTLinkChannel(a, b)


def port_name(lanes: tp.Sequence[int]) -> str:
    """Default name of a port: its eth tiles in lane order, e.g. "eth14_15"."""
    return "eth" + "_".join(str(t) for t in lanes)


class TenstorrentChip(sys_base.Component):
    """One Tenstorrent chip of a multi-chip system, simulated by its own ttsim
    process (`TTSimCardChipSim`).

    Normally made by a card (`N300`, ...), which sets the per-card defaults. A
    chip with `pcie` has a PCIe interface for the host; the others reach the host
    only over eth through a chip that has one.

    Values the topology would otherwise derive can be pinned: `chip_id`, `mesh`
    (Wormhole only) and the per-card defaults `harvesting_mask`, `board_id`,
    `pcie_usage`.
    """

    def __init__(
        self,
        s: sys_base.System,
        arch: str,
        name: str | None = None,
        pcie: bool = True,
        position: int = 0,
        harvesting_mask: int = 0,
        board_id: int = 0,
        pcie_usage: int = 0,
        card: str | None = None,
    ) -> None:
        super().__init__(s)
        if arch not in TT_CHIPS:
            raise ValueError(f"unknown arch '{arch}', expected one of {list(TT_CHIPS)}")
        self.name = name if name is not None else f"tt-{arch}-{self.id()}"
        self.parameters["arch"] = arch
        self.parameters["pcie"] = pcie
        #: The chip's place on its card (0 or 1); Blackhole's asic location.
        self.parameters["position"] = position
        self.parameters["harvesting_mask"] = harvesting_mask
        self.parameters["board_id"] = board_id
        self.parameters["pcie_usage"] = pcie_usage
        self.parameters["card"] = card
        self.parameters["chip_id"] = None
        self.parameters["mesh"] = None
        #: Set by assign_topology().
        self.parameters["identity"] = None

        self._pci_if: sys_pcie.PCIeDeviceInterface | None = None
        if pcie:
            self._pci_if = sys_pcie.PCIeDeviceInterface(self)
            self.ifs.append(self._pci_if)
        self._ports: dict[str, TTLinkInterface] = {}

    @property
    def arch(self) -> str:
        return self.parameters["arch"]

    @property
    def has_pcie(self) -> bool:
        return self.parameters["pcie"]

    @property
    def pci_if(self) -> sys_pcie.PCIeDeviceInterface:
        if self._pci_if is None:
            raise RuntimeError(f"chip {self.name} has no PCIe interface")
        return self._pci_if

    @property
    def position(self) -> int:
        return self.parameters["position"]

    @property
    def harvesting_mask(self) -> int:
        return self.parameters["harvesting_mask"]

    @harvesting_mask.setter
    def harvesting_mask(self, mask: int) -> None:
        self.parameters["harvesting_mask"] = mask

    @property
    def board_id(self) -> int:
        return self.parameters["board_id"]

    @board_id.setter
    def board_id(self, board_id: int) -> None:
        self.parameters["board_id"] = board_id

    @property
    def pcie_usage(self) -> int:
        return self.parameters["pcie_usage"]

    @pcie_usage.setter
    def pcie_usage(self, usage: int) -> None:
        self.parameters["pcie_usage"] = usage

    @property
    def chip_id(self) -> int | None:
        """Pinned chip id, or None to let assign_topology() choose."""
        return self.parameters["chip_id"]

    @chip_id.setter
    def chip_id(self, chip_id: int | None) -> None:
        self.parameters["chip_id"] = chip_id

    @property
    def mesh(self) -> tuple[int, int] | None:
        """Pinned Wormhole mesh coordinate (x, y), or None for (chip_id, 0)."""
        mesh = self.parameters["mesh"]
        return None if mesh is None else (mesh[0], mesh[1])

    @mesh.setter
    def mesh(self, mesh: tuple[int, int] | None) -> None:
        self.parameters["mesh"] = None if mesh is None else [mesh[0], mesh[1]]

    def add_port(self, lanes: tp.Sequence[int], name: str | None = None) -> TTLinkInterface:
        """Add a port: the chip's eth tiles behind one cable, in lane order."""
        lanes = list(lanes)
        name = name if name is not None else port_name(lanes)
        if name in self._ports:
            raise ValueError(f"chip {self.name} already has a port {name}")
        if not lanes:
            raise ValueError(f"port {name} of chip {self.name} has no lanes")
        num_tiles = NUM_ETH_TILES[self.arch]
        used = {t for p in self._ports.values() for t in p.lanes}
        for t in lanes:
            if not 0 <= t < num_tiles:
                raise ValueError(f"chip {self.name} ({self.arch}) has no eth tile {t}")
            if t in used or lanes.count(t) > 1:
                raise ValueError(f"eth tile {t} of chip {self.name} is in two ports")
        inf = TTLinkInterface(self, name, lanes)
        self.ifs.append(inf)
        self._ports[name] = inf
        return inf

    def port(self, name: str) -> TTLinkInterface:
        if name not in self._ports:
            raise KeyError(f"chip {self.name} has no port {name}; it has {sorted(self._ports)}")
        return self._ports[name]

    @property
    def ports(self) -> list[TTLinkInterface]:
        return list(self._ports.values())

    @property
    def identity(self) -> dict[str, int]:
        """The chip's identity in its system, as assign_topology() set it."""
        identity = self.parameters["identity"]
        if identity is None:
            raise RuntimeError(f"chip {self.name} has no identity yet; call assign_topology()")
        return identity

    def eth_peers(self) -> dict[int, tuple[TenstorrentChip, int]]:
        """The far end, (chip, eth tile), of each of this chip's cabled eth
        tiles, by tile."""
        peers = {}
        for port in self.ports:
            if not port.is_connected():
                continue
            far = port.get_opposing_interface()
            assert isinstance(far, TTLinkInterface)
            for tile, far_tile in zip(port.lanes, far.lanes):
                peers[tile] = (far.chip, far_tile)
        return peers

    def neighbors(self) -> list[TenstorrentChip]:
        """The chips this chip has a cable to."""
        seen: dict[int, TenstorrentChip] = {}
        for chip, _ in self.eth_peers().values():
            seen[chip.id()] = chip
        return list(seen.values())

    def __repr__(self) -> str:
        return f"TenstorrentChip({self.name})"

    def toJSON(self) -> dict:
        json_obj = super().toJSON()
        json_obj["pci_if"] = self._pci_if.id() if self._pci_if is not None else None
        return json_obj

    @classmethod
    def fromJSON(cls, system: sys_base.System, json_obj: dict) -> tpe.Self:
        instance = super().fromJSON(system, json_obj)
        instance._pci_if = None
        instance._ports = {}
        for inf in instance.ifs:
            if isinstance(inf, sys_pcie.PCIeDeviceInterface):
                instance._pci_if = inf
            elif isinstance(inf, TTLinkInterface):
                instance._ports[inf.port] = inf
        return instance


# ----------------------------------------------------------------------------
# Cards


@dataclasses.dataclass(frozen=True)
class _ChipSpec:
    attr: str  # attribute of the card, and suffix of the chip's name
    pcie: bool
    harvesting_mask: int
    pcie_usage: int
    ports: tuple[tuple[int, ...], ...]


class TenstorrentCard:
    """Base for the card builders. A card is not a component of its own: it
    makes its chips, with the card's defaults, and the cable between them.

    The k-th card of a type in a system gets board id BOARD_ID_BASE + k unless
    `board_id` is given; both chips of a card share it.
    """

    ARCH: tp.ClassVar[str]
    BOARD_ID_BASE: tp.ClassVar[int]
    CHIPS: tp.ClassVar[tuple[_ChipSpec, ...]]
    #: On-board cable: ((chip index, port lanes), (chip index, port lanes)).
    ONBOARD: tp.ClassVar[tuple[tuple[int, tuple[int, ...]], tuple[int, tuple[int, ...]]] | None]

    def __init__(self, s: sys_base.System, name: str | None = None, board_id: int | None = None):
        card_type = type(self).__name__
        serial = sum(
            1
            for c in s._all_components.values()
            if isinstance(c, TenstorrentChip)
            and c.parameters["card"] == card_type
            and c.position == 0
        )
        self.name: str = name if name is not None else f"{card_type.lower()}-{serial}"
        self.board_id: int = board_id if board_id is not None else self.BOARD_ID_BASE + serial
        self.chips: list[TenstorrentChip] = []
        for position, spec in enumerate(self.CHIPS):
            chip = TenstorrentChip(
                s,
                self.ARCH,
                name=f"{self.name}.{spec.attr}",
                pcie=spec.pcie,
                position=position,
                harvesting_mask=spec.harvesting_mask,
                board_id=self.board_id,
                pcie_usage=spec.pcie_usage,
                card=card_type,
            )
            for lanes in spec.ports:
                chip.add_port(lanes)
            setattr(self, spec.attr, chip)
            self.chips.append(chip)
        if self.ONBOARD is not None:
            (ia, la), (ib, lb) = self.ONBOARD
            cable(self.chips[ia].port(port_name(la)), self.chips[ib].port(port_name(lb)))


class N150(TenstorrentCard):
    """Wormhole n150: one chip, on PCIe."""

    ARCH = "wh"
    BOARD_ID_BASE = 0x0000018000000001
    CHIPS = (_ChipSpec("chip", True, 0x40, 0, ()),)
    ONBOARD = None
    chip: TenstorrentChip


class N300(TenstorrentCard):
    """Wormhole n300: two chips; only the left one is on PCIe, the right one is
    reached through it."""

    ARCH = "wh"
    BOARD_ID_BASE = 0x01000146118320AE
    CHIPS = (
        _ChipSpec("left", True, 0x41, 0, ((8, 9), (0, 1), (6, 7), (14, 15))),
        _ChipSpec("right", False, 0x5, 0, ((0, 1), (6, 7))),
    )
    ONBOARD = ((0, (8, 9)), (1, (0, 1)))
    left: TenstorrentChip
    right: TenstorrentChip


class P150(TenstorrentCard):
    """Blackhole p150: one chip, on PCIe."""

    ARCH = "bh"
    BOARD_ID_BASE = 0x0000040000000001
    CHIPS = (_ChipSpec("chip", True, 0xC0, 1, ()),)
    ONBOARD = None
    chip: TenstorrentChip


class P300(TenstorrentCard):
    """Blackhole p300: two chips (`loc0`, `loc1`), both on PCIe."""

    ARCH = "bh"
    BOARD_ID_BASE = 0x0000044000000001
    CHIPS = (
        _ChipSpec("loc0", True, 0x2080, 1, ((2, 3), (4, 5))),
        _ChipSpec("loc1", True, 0x110, 4, ((9, 8), (4, 2))),
    )
    ONBOARD = ((0, (2, 3)), (1, (9, 8)))
    loc0: TenstorrentChip
    loc1: TenstorrentChip


# ----------------------------------------------------------------------------
# Standard systems


def t3000(s: sys_base.System, name: str = "t3000") -> list[TenstorrentChip]:
    """Wormhole T3000 / LoudBox: four n300 cards in a 4x2 mesh. Returns the
    chips in chip id order: the four PCIe chips, then the four behind them."""
    cards = [N300(s, name=f"{name}.n300-{k}") for k in range(4)]
    left = [c.left for c in cards]
    right = [c.right for c in cards]
    cable(left[0].port("eth14_15"), left[1].port("eth14_15"))
    cable(left[0].port("eth6_7"), left[2].port("eth6_7"))
    cable(left[1].port("eth0_1"), left[3].port("eth0_1"))
    cable(left[2].port("eth14_15"), left[3].port("eth14_15"))
    cable(right[0].port("eth6_7"), right[1].port("eth6_7"))
    cable(right[2].port("eth6_7"), right[3].port("eth6_7"))

    chips = left + right
    harvesting = (0x220, 0x201, 0x280, 0x201, 0x240, 0x201, 0x201, 0x210)
    mesh = ((1, 0), (1, 1), (2, 0), (2, 1), (0, 0), (0, 1), (3, 0), (3, 1))
    for chip_id, chip in enumerate(chips):
        chip.chip_id = chip_id
        chip.harvesting_mask = harvesting[chip_id]
        chip.mesh = mesh[chip_id]
    return chips


def quietbox2(s: sys_base.System, name: str = "qb2") -> list[TenstorrentChip]:
    """Blackhole QuietBox 2: two p300 cards in a 2x2 mesh, all four chips on
    PCIe. Returns the chips in chip id order, which counts each card's loc 1
    chip first."""
    cards = [P300(s, name=f"{name}.p300-{k}") for k in range(2)]
    cable(cards[0].loc1.port("eth4_2"), cards[1].loc0.port("eth4_5"))
    cable(cards[0].loc0.port("eth4_5"), cards[1].loc1.port("eth4_2"))

    chips = [cards[0].loc1, cards[0].loc0, cards[1].loc1, cards[1].loc0]
    harvesting = (0x201, 0x12, 0x300, 0x900)
    for chip_id, chip in enumerate(chips):
        chip.chip_id = chip_id
        chip.harvesting_mask = harvesting[chip_id]
    return chips


# ----------------------------------------------------------------------------
# Topology


class TopologyError(ValueError):
    pass


def _chips_of(chips: sys_base.System | tp.Iterable[TenstorrentChip]) -> list[TenstorrentChip]:
    if isinstance(chips, sys_base.System):
        found = [c for c in chips._all_components.values() if isinstance(c, TenstorrentChip)]
    else:
        found = list(chips)
    return sorted(found, key=lambda c: c.id())


def assign_topology(chips: sys_base.System | tp.Iterable[TenstorrentChip]) -> None:
    """Give every chip its identity in the system: chip id, board id, asic
    location, mesh coordinate. Takes the chips of one system, or the system
    itself for all of its chips.

    Chip ids not pinned go to the PCIe chips first, then the others, in the
    order the chips were made. Wormhole chips are located by chip id
    (asic_location) and mesh coordinate, (chip_id, 0) unless pinned; Blackhole
    chips by their position on the card, and have no mesh coordinate.

    Raises TopologyError for a system ttsim cannot run: no chip on PCIe, a chip
    cabled to one outside `chips`, duplicate ids or locations, or a Wormhole
    chip without PCIe that is more than one cable away from one with PCIe
    (eth tunneling goes one hop).
    """
    chips = _chips_of(chips)
    if not chips:
        raise TopologyError("no chips")
    members = {c.id() for c in chips}
    for chip in chips:
        for far in chip.neighbors():
            if far.id() not in members:
                raise TopologyError(f"{chip.name} is cabled to {far.name}, which is not given")
    if not any(c.has_pcie for c in chips):
        raise TopologyError("no chip is on PCIe, so the host cannot reach any")

    # chip ids
    ids: dict[int, int] = {}  # component id -> chip id
    taken: dict[int, TenstorrentChip] = {}
    for chip in chips:
        if chip.chip_id is not None:
            if chip.chip_id in taken:
                raise TopologyError(
                    f"{chip.name} and {taken[chip.chip_id].name} both have chip id {chip.chip_id}"
                )
            taken[chip.chip_id] = chip
            ids[chip.id()] = chip.chip_id
    next_id = 0
    for chip in sorted(chips, key=lambda c: not c.has_pcie):  # stable: creation order
        if chip.id() in ids:
            continue
        while next_id in taken:
            next_id += 1
        ids[chip.id()] = next_id
        taken[next_id] = chip

    # identities
    for chip in chips:
        chip_id = ids[chip.id()]
        if chip.arch == "wh":
            mesh = chip.mesh if chip.mesh is not None else (chip_id, 0)
            asic_location = chip_id
        else:
            if chip.mesh not in (None, (0, 0)):
                raise TopologyError(f"{chip.name}: Blackhole chips have no mesh coordinate")
            mesh = (0, 0)
            asic_location = chip.position
        chip.parameters["identity"] = {
            "chip_id": chip_id,
            "board_id": chip.board_id,
            "asic_location": asic_location,
            "harvesting_mask": chip.harvesting_mask,
            "pcie": int(chip.has_pcie),
            "pcie_usage": chip.pcie_usage,
            "mesh_x": mesh[0],
            "mesh_y": mesh[1],
            "routing_disabled": 0,
        }

    # checks across chips
    locations: dict[tuple[int, int], TenstorrentChip] = {}
    meshes: dict[tuple[int, int], TenstorrentChip] = {}
    for chip in chips:
        ident = chip.identity
        loc = (ident["board_id"], ident["asic_location"])
        if loc in locations:
            raise TopologyError(
                f"{chip.name} and {locations[loc].name} are both asic {loc[1]} "
                f"of board 0x{loc[0]:016x}"
            )
        locations[loc] = chip
        if chip.arch == "wh":
            mesh = (ident["mesh_x"], ident["mesh_y"])
            if not (0 <= mesh[0] < 64 and 0 <= mesh[1] < 64):
                raise TopologyError(f"{chip.name}: mesh coordinate {mesh} out of range")
            if mesh in meshes:
                raise TopologyError(
                    f"{chip.name} and {meshes[mesh].name} both have mesh coordinate {mesh}"
                )
            meshes[mesh] = chip
            if not chip.has_pcie and not any(n.has_pcie for n in chip.neighbors()):
                raise TopologyError(
                    f"{chip.name} has no PCIe and no cable to a chip with PCIe; "
                    "Wormhole eth tunneling goes one hop"
                )


def topology_file_text(chip: TenstorrentChip) -> str:
    """The chip's topology file for `simb_ttsim_bm --topology`: its identity and
    the far end of each cabled eth tile, one line per libttsim call."""
    ident = chip.identity
    lines = [
        f"chip_identity chip_id={ident['chip_id']} board_id=0x{ident['board_id']:016x} "
        f"asic_location={ident['asic_location']} harvesting_mask=0x{ident['harvesting_mask']:x} "
        f"pcie={ident['pcie']} pcie_usage={ident['pcie_usage']} mesh_x={ident['mesh_x']} "
        f"mesh_y={ident['mesh_y']} routing_disabled={ident['routing_disabled']}"
    ]
    for tile, (far_chip, far_tile) in sorted(chip.eth_peers().items()):
        far = far_chip.identity
        lines.append(
            f"eth_peer eth_tile={tile} remote_chip_id={far['chip_id']} "
            f"remote_eth_tile={far_tile} remote_board_id=0x{far['board_id']:016x} "
            f"remote_asic_location={far['asic_location']} remote_mesh_x={far['mesh_x']} "
            f"remote_mesh_y={far['mesh_y']} remote_pcie={far['pcie']} "
            f"remote_logical_eth_id={far_tile}"
        )
    return "\n".join(lines) + "\n"
