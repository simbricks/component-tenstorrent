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
from simbricks.orchestration.system.host import app as sys_app
from simbricks.orchestration.system.host import base as sys_host

#: PCI identity reported by the chip model, used to bind a guest driver.
TT_PCI_VENDOR_ID = 0x1E52
TT_PCI_DEVICE_ID_WORMHOLE = 0x401E
TT_PCI_DEVICE_ID_BLACKHOLE = 0xB140

TT_DEVICE_IDS = {
    "wh": TT_PCI_DEVICE_ID_WORMHOLE,
    "bh": TT_PCI_DEVICE_ID_BLACKHOLE,
}


class TenstorrentAccel(sys_pcie.PCIeSimpleDevice):
    """A Tenstorrent accelerator as seen by the host: a plain PCIe endpoint.

    Deliberately not a `SimplePCIeNIC` -- the chip has no Ethernet interface
    exposed to SimBricks, so it carries only the single PCIe interface that
    `PCIeSimpleDevice` provides.

    The real card is a PCI Express endpoint, so the `pcie` parameter is set by
    default: host simulators that understand it (QEMU) then give the device a
    PCI Express capability, which is what `lspci` needs to report a link and
    what a driver reading link speed/width expects to find. The capability is
    synthesized by the host simulator -- the SimBricks PCIe intro cannot carry
    capabilities -- so its contents describe the emulated slot, not the model.
    Pass `pcie=False` to present the device as conventional PCI instead.

    This is the single place the chip type is configured: hosts and applications
    read it back off the device they are attached to.
    """

    def __init__(self, s: sys_base.System, chip: str = "wh", pcie: bool = True) -> None:
        super().__init__(s)
        if chip not in TT_DEVICE_IDS:
            raise ValueError(f"unknown chip '{chip}', expected one of {list(TT_DEVICE_IDS)}")
        # `parameters` is serialized by the base class, so nothing stored here
        # needs a toJSON/fromJSON pair of its own.
        self.parameters["chip"] = chip
        self.parameters["pcie"] = pcie

    @property
    def chip(self) -> str:
        return self.parameters["chip"]

    @property
    def pci_device_id(self) -> int:
        return TT_DEVICE_IDS[self.chip]

    @property
    def lspci_filter(self) -> str:
        """`vendor:device` in the form `lspci -d` expects."""
        return f"{TT_PCI_VENDOR_ID:04x}:{self.pci_device_id:04x}"


def attached_accel(host: sys_host.Host) -> TenstorrentAccel:
    """The accelerator on the other end of one of `host`'s PCIe interfaces."""
    for host_if in sys_base.Interface.filter_by_type(
        host.interfaces(), sys_pcie.PCIeHostInterface
    ):
        if not host_if.is_connected():
            continue
        component = host_if.get_opposing_interface().component
        if isinstance(component, TenstorrentAccel):
            return component
    raise Exception(f"no TenstorrentAccel connected to host {host.name}")


class TenstorrentHost(sys_host.LinuxHost):
    """Base for hosts with a Tenstorrent accelerator attached.

    The SimBricks payload runs as `init=`, so systemd never starts and nothing
    has mounted the pseudo filesystems: lspci needs /proc/bus/pci, and every
    driver's sysfs surface needs /sys. Doing it here rather than in an
    application keeps applications to what they actually run, and means it
    happens exactly once no matter how many are added.
    """

    @property
    def accel(self) -> TenstorrentAccel:
        return attached_accel(self)

    def prepare_pre_cp(self, inst) -> list[str]:
        return super().prepare_pre_cp(inst) + [
            "mount -t proc proc /proc || true",
            "mount -t sysfs sysfs /sys || true",
        ]


class TenstorrentVfioHost(TenstorrentHost):
    """Linux host that hands the accelerator to userspace through vfio-pci.

    The chip model exposes no interrupts and no capability list, so a userspace
    driver that mmaps the BARs is the shortest path to exercising it. IOMMU-less
    operation is enabled because the simulated platform has no IOMMU.
    """

    def prepare_pre_cp(self, inst) -> list[str]:
        accel = self.accel
        return super().prepare_pre_cp(inst) + [
            "modprobe vfio || true",
            "modprobe vfio-pci || true",
            "echo 1 > /sys/module/vfio/parameters/enable_unsafe_noiommu_mode || true",
            f"echo {TT_PCI_VENDOR_ID:04x} {accel.pci_device_id:04x}"
            " > /sys/bus/pci/drivers/vfio-pci/new_id || true",
        ]


class TenstorrentLinuxHost(TenstorrentHost):
    """Linux host that binds the in-kernel `tenstorrent` driver (tt-kmd).

    The driver must already be present in the guest image; add the layer that
    builds it with image.add_tt_kmd(). Use TenstorrentVfioHost instead to drive
    the device from userspace without the kernel driver.
    """

    #: Fallback for images where depmod never ran, so modprobe finds nothing.
    KMD_MODULE_PATH = "/lib/modules/$(uname -r)/kernel/drivers/misc/tenstorrent.ko"

    def prepare_post_cp(self, inst) -> list[str]:
        return super().prepare_post_cp(inst) + [
            f"modprobe tenstorrent || insmod {self.KMD_MODULE_PATH} || true",
        ]


class TenstorrentMetalHost(TenstorrentLinuxHost):
    """Linux host that can run the TT-Metalium user-mode stack (ttnn / PyTorch).

    Adds what UMD needs on top of a plain tt-kmd host. UMD maps its host-visible
    scratch memory ("sysmem") out of a 1 GiB hugepage -- the alternative path it
    offers, mapping ordinary pages, requires an IOMMU that this simulated
    platform does not have. 1 GiB of physically contiguous memory cannot be
    obtained reliably after boot, so the pages are reserved on the kernel command
    line; UMD then locates them by scanning /proc/mounts for a hugetlbfs mount of
    that page size.

    Needs the TT-Metalium stack in the guest image; add it with
    image.add_tt_stack().
    """

    #: Where UMD conventionally expects the 1 GiB hugetlbfs mount.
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
            # Python and tt-metal both expect a working /dev/shm; without
            # systemd nothing has mounted it.
            "mkdir -p /dev/shm && mount -t tmpfs tmpfs /dev/shm || true",
            f"mkdir -p {self.HUGEPAGE_MOUNT}",
            f"mount -t hugetlbfs -o pagesize=1G,mode=0777 nodev {self.HUGEPAGE_MOUNT} || true",
            # Belt and braces: if the boot-time reservation did not take, try
            # once at runtime. Usually fails on a fragmented heap, which is
            # exactly why the kernel command line does it first.
            f"echo {self.hugepages} > {self.NR_HUGEPAGES} || true",
            f"cat {self.NR_HUGEPAGES} || echo 'no 1G hugepage support'",
            "grep hugetlbfs /proc/mounts || echo 'no hugetlbfs mounted'",
        ]


class TenstorrentApp(sys_app.BaseLinuxApplication):
    """Base for applications that address the accelerator by its PCI id.

    These live here rather than in an experiment script because instantiations
    are serialized and rebuilt in another process, which resolves classes by
    dotted module path -- a class defined in the script itself cannot be
    reconstructed.
    """

    @property
    def lspci_filter(self) -> str:
        return attached_accel(self.host).lspci_filter


class TenstorrentEnumerateApp(TenstorrentApp):
    """Check that the guest sees the accelerator and which driver claims it.

    Uses only tools present in a stock image: proving enumeration and BAR sizing
    needs nothing beyond lspci, and it is the first thing that breaks if the
    device intro the adapter sends is wrong.
    """

    def run_cmds(self, inst) -> list[str]:
        ids = self.lspci_filter
        return [
            "echo '=== ttsim device ==='",
            f"lspci -vv -nn -d {ids}",
            "echo '=== driver / resources ==='",
            f"SLOT=$(lspci -d {ids} -n | cut -d' ' -f1 | head -1);"
            ' echo "slot=$SLOT";'
            ' readlink -f /sys/bus/pci/devices/0000:$SLOT/driver'
            ' || echo "no driver bound";'
            ' head -6 /sys/bus/pci/devices/0000:$SLOT/resource',
            # Report a single unambiguous line the checker can grep for.
            f"if lspci -d {ids} | grep -q .; then"
            " echo 'TTSIM SMOKE: PASS device present';"
            " else echo 'TTSIM SMOKE: FAIL device missing'; fi",
        ]


class TenstorrentKmdApp(TenstorrentApp):
    """Check that tt-kmd binds the simulated device and exposes a chardev.

    This is the functional gate for the Tenstorrent stack: the real driver
    probing the model end to end exercises far more of the device than
    enumeration does -- BAR mapping, the ARC handshake and telemetry reads all
    happen during probe. The driver itself is loaded by TenstorrentLinuxHost.
    """

    def run_cmds(self, inst) -> list[str]:
        return [
            "echo '=== driver binding ==='",
            f"lspci -k -d {self.lspci_filter}",
            "echo '=== chardev ==='",
            "ls -l /dev/tenstorrent/ 2>&1 || echo 'no /dev/tenstorrent'",
            "echo '=== kernel log ==='",
            "dmesg | grep -i -E 'tenstorrent|tt-kmd' || echo 'no driver messages'",
            # Single unambiguous verdict line.
            "if [ -e /dev/tenstorrent/0 ]; then"
            " echo 'TTSIM KMD: PASS /dev/tenstorrent/0 present';"
            " else echo 'TTSIM KMD: FAIL no chardev'; fi",
        ]


class TenstorrentMatmulApp(TenstorrentApp):
    """Run a PyTorch matrix multiply on the simulated accelerator via ttnn.

    Exercises the entire Tenstorrent stack: ttnn -> TT-Metalium (which
    JIT-compiles Tensix kernels with the bundled RISC-V toolchain) -> UMD ->
    tt-kmd -> PCIe -> the adapter -> libttsim. The demo script itself lives in
    the guest image at /usr/local/bin/tt_matmul_demo.py.

    Expects a TenstorrentMetalHost, which loads tt-kmd and provides the hugepage
    and /dev/shm mounts UMD needs. Add a TenstorrentKmdApp before this one when
    you want the driver-level diagnostics alongside the run.
    """

    def __init__(
        self,
        h: sys_host.LinuxHost,
        size: int = 32,
        timeout_s: int = 7200,
        log_level: str = "Info",
    ) -> None:
        super().__init__(h)
        self.parameters.update(size=size, timeout_s=timeout_s, log_level=log_level)

    def run_cmds(self, inst) -> list[str]:
        size = self.parameters["size"]
        timeout_s = self.parameters["timeout_s"]
        return [
            "echo '=== matmul ==='",
            # `timeout` so a hang ends the run with a diagnosable message rather
            # than sitting until the orchestration's own timeout fires.
            ". /etc/profile.d/tt-metal.sh;"
            " env | grep -E '^(TT_|ARCH_NAME)' | sort;"
            f" export TT_METAL_LOGGER_LEVEL={self.parameters['log_level']};"
            f" export TT_DEMO_M={size} TT_DEMO_K={size} TT_DEMO_N={size};"
            # `|| rc=$?` rather than `; rc=$?` so a non-zero exit cannot abort
            # the script if the guest runner ever adds `set -e`.
            " rc=0;"
            f" timeout {timeout_s} python3 /usr/local/bin/tt_matmul_demo.py || rc=$?;"
            f' if [ $rc -eq 124 ]; then echo "TTSIM MATMUL: FAIL timed out after {timeout_s}s";'
            ' elif [ $rc -ne 0 ]; then echo "TTSIM MATMUL: FAIL exit $rc"; fi',
        ]
