#!/bin/bash
#
# Copyright 2026 SimBricks
# SPDX-License-Identifier: MIT
#
# Install TT-Forge (the TT-XLA frontend) into a guest image, on top of tt-kmd.sh.
# Runs as root inside the image being built. See
# simbricks/components/tenstorrent/system/image.py.
#
# The pjrt-plugin-tt wheel bundles its own TT-Metalium runtime, so this layer is
# an alternative to tt-metal.sh, not an addition to it.

set -eux
export DEBIAN_FRONTEND=noninteractive
export PATH=$PATH:/usr/local/bin

PJRT_PLUGIN_TT_VERSION="${PJRT_PLUGIN_TT_VERSION:-1.4.0}"

[ ! -e /etc/profile.d/tt-metal.sh ] || { echo "ERROR: image already has the ttnn stack" >&2; exit 1; }

# The wheel is built for CPython 3.12 only.
apt-get update
apt-get install -y --no-install-recommends python3.12 python3-pip libpython3.12t64 ca-certificates
apt-get remove -y python3-yaml python3-idna
apt-get -y autoremove

# Ubuntu marks the system Python as externally managed; this is a throwaway guest.
export PIP_BREAK_SYSTEM_PACKAGES=1
python3.12 -m pip install --no-cache-dir \
    --extra-index-url https://pypi.eng.aws.tenstorrent.com/ \
    "pjrt-plugin-tt==${PJRT_PLUGIN_TT_VERSION}"

# The sfpi RISC-V toolchain: tt-metal JIT-compiles the Tensix kernels with it at
# run time, the wheel does not contain it, and a SimBricks run has no network.
tt-forge-install

cat > /etc/profile.d/tt-forge.sh <<PROFILE
export TT_METAL_SLOW_DISPATCH_MODE=1
export TT_METAL_DISABLE_SFPLOADMACRO=1
export PYTHONUNBUFFERED=1
PROFILE

# Mount point for the 1 GiB hugepages UMD needs; the host class mounts it.
mkdir -p /dev/hugepages-1G

# There is no device during the build, so a failing import is only a warning.
python3.12 -c 'import torch_xla, pjrt_plugin_tt' \
    || echo "WARNING: importing the TT-Forge stack failed (see above)"

echo "${PJRT_PLUGIN_TT_VERSION}" > /etc/tt-forge.version

apt-get -y clean
rm -rf /var/lib/apt/lists/*