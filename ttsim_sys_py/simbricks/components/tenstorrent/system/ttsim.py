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

from __future__ import annotations

from simbricks.orchestration.system import base as sys_base
from simbricks.orchestration.system import pcie as sys_pcie
from simbricks.orchestration.system.host import base as sys_host

TT_CHIPS = ("wh", "bh")


class TenstorrentAccel(sys_pcie.PCIeSimpleDevice):
    """A Tenstorrent accelerator as seen by the host: a plain PCIe endpoint.

    The real card is a PCI Express endpoint, so `pcie` is set by default and
    QEMU synthesizes the PCI Express capability the model itself does not
    expose. Pass `pcie=False` for a conventional PCI device.
    """

    def __init__(self, s: sys_base.System, chip: str = "wh", pcie: bool = True) -> None:
        super().__init__(s)
        if chip not in TT_CHIPS:
            raise ValueError(f"unknown chip '{chip}', expected one of {list(TT_CHIPS)}")
        self.parameters["chip"] = chip
        self.parameters["pcie"] = pcie

    @property
    def chip(self) -> str:
        return self.parameters["chip"]


class TenstorrentHost(sys_host.LinuxHost):
    """Base for hosts with a Tenstorrent accelerator attached.

    The payload runs as `init=`, so systemd never starts and nothing has mounted
    the pseudo filesystems the driver and UMD need.
    """

    def prepare_pre_cp(self, inst) -> list[str]:
        return super().prepare_pre_cp(inst) + [
            "mount -t proc proc /proc || true",
            "mount -t sysfs sysfs /sys || true",
        ]


class TenstorrentLinuxHost(TenstorrentHost):
    """Linux host that binds the in-kernel `tenstorrent` driver (tt-kmd).

    The driver must already be present in the guest image; add the layer that
    builds it with image.add_tt_kmd().
    """

    #: Fallback for images where depmod never ran, so modprobe finds nothing.
    KMD_MODULE_PATH = "/lib/modules/$(uname -r)/kernel/drivers/misc/tenstorrent.ko"

    def prepare_post_cp(self, inst) -> list[str]:
        return super().prepare_post_cp(inst) + [
            f"modprobe tenstorrent || insmod {self.KMD_MODULE_PATH} || true",
        ]


class TenstorrentUserspaceHost(TenstorrentLinuxHost):
    """Linux host that can run the TT-Metalium user-mode stack (ttnn / tt-forge / PyTorch).

    UMD maps its host-visible scratch memory ("sysmem") out of a 1 GiB hugepage;
    its only alternative needs an IOMMU this platform does not have. Contiguous
    1 GiB cannot be obtained reliably after boot, so the pages are reserved on
    the kernel command line, and UMD locates them by scanning /proc/mounts.

    Needs the TT-Metalium stack in the guest image; add it with
    image.add_tt_metal().
    """

    HUGEPAGE_MOUNT = "/dev/hugepages-1G"
    NR_HUGEPAGES = "/sys/kernel/mm/hugepages/hugepages-1048576kB/nr_hugepages"

    def __init__(self, sys: sys_base.System, hugepages: int = 1) -> None:
        super().__init__(sys)
        self.parameters["hugepages"] = hugepages
        self.kcmd_append = f"hugepagesz=1G hugepages={hugepages}"

    @property
    def hugepages(self) -> int:
        return self.parameters["hugepages"]

    def prepare_pre_cp(self, inst) -> list[str]:
        return super().prepare_pre_cp(inst) + [
            "mkdir -p /dev/shm && mount -t tmpfs tmpfs /dev/shm || true",
            f"mkdir -p {self.HUGEPAGE_MOUNT}",
            f"mount -t hugetlbfs -o pagesize=1G,mode=0777 nodev {self.HUGEPAGE_MOUNT} || true",
            f"cat {self.NR_HUGEPAGES} || echo 'no 1G hugepage support'",
            "grep hugetlbfs /proc/mounts || echo 'no hugetlbfs mounted'",
        ]
