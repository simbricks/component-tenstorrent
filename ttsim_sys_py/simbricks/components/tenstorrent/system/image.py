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

"""Guest images for the Tenstorrent stack, as layers on the SimBricks base image.

The experiment script picks the image class that builds them -- GuestfsImage for
an offline virt-customize build, PackerImage to run the same layers in a booted
guest -- and these helpers only append layers, so this package depends on
neither builder:

    from simbricks.imagebuild.guestfs import GuestfsImage
    from simbricks.components.tenstorrent.system import image as tt_image

    image = GuestfsImage(system, disk_images.DistroDiskImage(system, name="base"))
    tt_image.add_tt_kmd(image)
    host.add_disk(image)

The layers build against the kernel already in the base image, whose config
carries the two options tt-kmd needs (CONFIG_HWMON, CONFIG_DMA_SHARED_BUFFER).
Nothing here installs a kernel, and the resulting image needs no initrd: that
trimmed kernel mounts root on its own, and QemuSim pulls its vmlinuz out of the
image during prepare.
"""

from __future__ import annotations

import pathlib
import shlex

from simbricks.orchestration.system import image_layers

_DATA = pathlib.Path(__file__).parent / "data"

#: Where tt-kmd is cloned from, and the revision built into the image. Pinning a
#: ref keeps builds reproducible -- and keeps the image's content hash honest,
#: since that hash is what lets a later run reuse a cached image rather than
#: rebuild it.
TT_KMD_REPO = "https://github.com/tenstorrent/tt-kmd.git"
TT_KMD_REF = "main"

#: The ttnn wheel bundles the whole TT-Metalium runtime. torch is the CPU build:
#: it is only the reference implementation and the source of the input tensors.
TTNN_VERSION = "0.75.0"
TORCH_VERSION = "2.5.1"

#: Headroom. The stack itself fits: torch, ttnn and the sfpi toolchain add ~1.6
#: GiB to a base image with 6.5 GiB free. The margin is for the peak during the
#: build -- pip downloads and unpacks wheels before anything is pruned -- and for
#: the JIT kernel cache tt-metal writes at run time, when the guest has no way to
#: ask for more disk. A sparse qcow2 costs nothing for space it does not use.
TT_METAL_DISK_SIZE = "16G"

#: Where the matmul demo lands in the guest; TenstorrentMatmulApp runs it there.
MATMUL_DEMO_PATH = "/usr/local/bin/tt_matmul_demo.py"


def _script(name: str, env: dict[str, str]) -> str:
    """The packaged script with @env exported into it.

    Baked into the text rather than passed at build time: a layer's hash is
    computed from what it does to the image, so a changed version has to be
    visible in the script itself or the cache would hand back the old image.
    """
    lines = (_DATA / name).read_text().splitlines(keepends=True)
    # After the shebang, which has to stay the first line.
    exports = "".join(f"export {k}={shlex.quote(v)}\n" for k, v in sorted(env.items()))
    return lines[0] + exports + "".join(lines[1:])


def add_tt_kmd(
    image: image_layers.LayeredDiskImage,
    repo: str = TT_KMD_REPO,
    ref: str = TT_KMD_REF,
) -> image_layers.LayeredDiskImage:
    """Build and install tt-kmd, so the guest binds the accelerator with the real
    kernel driver. What TenstorrentLinuxHost and everything above it needs."""
    image.run_script_str(
        "tt-kmd.sh", _script("tt-kmd.sh", {"TT_KMD_REPO": repo, "TT_KMD_REF": ref})
    )
    return image


def add_tt_metal(
    image: image_layers.LayeredDiskImage,
    ttnn_version: str = TTNN_VERSION,
    torch_version: str = TORCH_VERSION,
    disk_size: str | None = TT_METAL_DISK_SIZE,
) -> image_layers.LayeredDiskImage:
    """Install the TT-Metalium / ttnn / PyTorch stack and the matmul demo.

    Layers onto an image that already has tt-kmd. @disk_size grows the image
    before any layer runs -- it is not a layer itself, since the build
    materializes a single image; pass None to keep whatever the caller set.
    """
    if disk_size is not None:
        image.disk_size = disk_size
    image.run_script_str(
        "tt-metal.sh",
        _script("tt-metal.sh", {"TTNN_VERSION": ttnn_version, "TORCH_VERSION": torch_version}),
    )
    image.copy_in((_DATA / "tt_matmul_demo.py").as_posix(), MATMUL_DEMO_PATH, mode=0o755)
    return image


def add_tt_stack(
    image: image_layers.LayeredDiskImage,
    repo: str = TT_KMD_REPO,
    ref: str = TT_KMD_REF,
    ttnn_version: str = TTNN_VERSION,
    torch_version: str = TORCH_VERSION,
    disk_size: str | None = TT_METAL_DISK_SIZE,
) -> image_layers.LayeredDiskImage:
    """tt-kmd plus the TT-Metalium stack: what TenstorrentMetalHost needs."""
    add_tt_kmd(image, repo=repo, ref=ref)
    return add_tt_metal(
        image,
        ttnn_version=ttnn_version,
        torch_version=torch_version,
        disk_size=disk_size,
    )
