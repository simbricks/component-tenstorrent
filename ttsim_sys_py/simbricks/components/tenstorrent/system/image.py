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

    from simbricks.imagebuild.guestfs import GuestfsImage
    from simbricks.components.tenstorrent.system import image as tt_image

    image = GuestfsImage(system, disk_images.DistroDiskImage(system, name="base"))
    tt_image.add_tt_kmd(image)
    host.add_disk(image)

The layers build against the kernel already in the base image, whose config
carries the two options tt-kmd needs (CONFIG_HWMON, CONFIG_DMA_SHARED_BUFFER).

add_tt_metal and add_tt_forge each bring their own TT-Metalium runtime, so an
image gets one or the other.
"""

from __future__ import annotations

import pathlib
import shlex

from simbricks.orchestration.system import image_layers

_DATA = pathlib.Path(__file__).parent / "data"

#: Where tt-kmd is cloned from, and the revision built into the image.
TT_KMD_REPO = "https://github.com/tenstorrent/tt-kmd.git"
TT_KMD_REF = "main"

#: The ttnn wheel bundles the whole TT-Metalium runtime. torch is the CPU build,
#: used only for the input tensors and the reference result.
TTNN_VERSION = "0.75.0"
TORCH_VERSION = "2.5.1"

#: Headroom for pip's peak while unpacking wheels and for the JIT kernel cache
#: tt-metal writes at run time. A sparse qcow2 costs nothing for space it does
#: not use.
TT_METAL_DISK_SIZE = "16G"

#: The TT-XLA wheel, and the tt-forge ref its demo scripts are taken from.
#: tt-forge tags its releases with the wheel's version; keep the two in step.
PJRT_PLUGIN_TT_VERSION = "1.4.0"
TT_FORGE_REF = "1.4.0"
TT_FORGE_DISK_SIZE = "24G"

#: The model tiny_llama_demo.py loads (about 4 GiB of weights), and the hub
#: commit baked into the image.
TINY_LLAMA_MODEL = "TinyLlama/TinyLlama-1.1B-intermediate-step-1431k-3T"
TINY_LLAMA_REVISION = "59f6f375b26bde864a6ca194a9a3044570490064"
TINY_LLAMA_DISK_SIZE = "32G"


def _script(name: str, env: dict[str, str]) -> str:
    """The packaged script with @env exported into it.

    Baked into the text rather than passed at build time, so that changing a
    version changes the layer's hash and invalidates the cached image.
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
    repo: str = TT_KMD_REPO,
    ref: str = TT_KMD_REF,
    ttnn_version: str = TTNN_VERSION,
    torch_version: str = TORCH_VERSION,
    disk_size: str | None = TT_METAL_DISK_SIZE,
) -> image_layers.LayeredDiskImage:
    """Install the TT-Metalium / ttnn / PyTorch stack, on top of tt-kmd.

    @disk_size is applied before any layer runs; pass None to keep the caller's.
    """
    if disk_size is not None:
        image.disk_size = disk_size
    add_tt_kmd(image, repo=repo, ref=ref)
    image.run_script_str(
        "tt-metal.sh",
        _script("tt-metal.sh", {"TTNN_VERSION": ttnn_version, "TORCH_VERSION": torch_version}),
    )
    return image


def add_tt_forge(
    image: image_layers.LayeredDiskImage,
    repo: str = TT_KMD_REPO,
    ref: str = TT_KMD_REF,
    plugin_version: str = PJRT_PLUGIN_TT_VERSION,
    disk_size: str | None = TT_FORGE_DISK_SIZE,
) -> image_layers.LayeredDiskImage:
    """Install the TT-Forge compiler stack (TT-XLA), on top of tt-kmd.

    Needs a base image with Python 3.12, and cannot be combined with
    add_tt_metal. @disk_size as for add_tt_metal.
    """
    if disk_size is not None:
        image.disk_size = disk_size
    add_tt_kmd(image, repo=repo, ref=ref)
    image.run_script_str(
        "tt-forge.sh", _script("tt-forge.sh", {"PJRT_PLUGIN_TT_VERSION": plugin_version})
    )
    return image


def add_tiny_llama(
    image: image_layers.LayeredDiskImage,
    repo: str = TT_KMD_REPO,
    ref: str = TT_KMD_REF,
    plugin_version: str = PJRT_PLUGIN_TT_VERSION,
    forge_ref: str = TT_FORGE_REF,
    model: str = TINY_LLAMA_MODEL,
    revision: str = TINY_LLAMA_REVISION,
    disk_size: str | None = TINY_LLAMA_DISK_SIZE,
) -> image_layers.LayeredDiskImage:
    """Install TT-Forge and Tenstorrent's TinyLlama demo with its model, so the
    demo runs offline: `python "$TINY_LLAMA_DEMO"` in the guest.

    @disk_size as for add_tt_metal.
    """
    if disk_size is not None:
        image.disk_size = disk_size
    add_tt_forge(image, repo=repo, ref=ref, plugin_version=plugin_version, disk_size=None)
    image.run_script_str(
        "tiny-llama.sh",
        _script(
            "tiny-llama.sh",
            {
                "TINY_LLAMA_MODEL": model,
                "TINY_LLAMA_REVISION": revision,
                "TT_FORGE_REF": forge_ref,
            },
        ),
    )
    return image