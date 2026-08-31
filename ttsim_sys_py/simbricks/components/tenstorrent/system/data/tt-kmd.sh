#!/bin/bash
#
# Copyright 2026 SimBricks
# SPDX-License-Identifier: MIT
#
# Build and install Tenstorrent's kernel-mode driver (tt-kmd) into a guest
# image, so the guest binds the simulated accelerator with the real driver
# rather than vfio-pci.
#
# Runs as root inside the image being built -- offline under virt-customize, or
# in a booted guest under packer; either way with a network. It is an image
# layer, not a boot-time step: see simbricks/components/tenstorrent/system/
# image.py, which is what puts it into an image.
#
# Builds against the kernel already in the image. The SimBricks base image ships
# a trimmed 5.15.93 that builds in everything needed to mount root, so it boots
# in ~1 s of guest time and needs no initrd -- which is what a synchronized run
# pays for on every boot. Its config now also carries CONFIG_HWMON and
# CONFIG_DMA_SHARED_BUFFER, the two options tt-kmd needs; earlier images had to
# install the modular distro kernel instead and paid ~12 s of guest time per
# boot for it.

set -eux
export DEBIAN_FRONTEND=noninteractive

TT_KMD_REPO="${TT_KMD_REPO:-https://github.com/tenstorrent/tt-kmd.git}"
TT_KMD_REF="${TT_KMD_REF:-main}"

apt-get update
apt-get install -y --no-install-recommends build-essential git pciutils kmod

# The newest kernel with a build tree -- the same one the image boots, which is
# the newest /boot/vmlinuz-* the builder extracts as the boot artifact.
KDIR=$(printf '%s\n' /lib/modules/*/build | sort -V | tail -1)
[ -d "$KDIR" ] || { echo "ERROR: no kernel build tree under /lib/modules" >&2; exit 1; }
KVER=$(basename "$(dirname "$KDIR")")
echo "building tt-kmd against $KVER"

rm -rf /tmp/tt-kmd
git clone "$TT_KMD_REPO" /tmp/tt-kmd
git -C /tmp/tt-kmd checkout "$TT_KMD_REF"
# Record what was built, so the image is self-describing.
git -C /tmp/tt-kmd rev-parse HEAD > /etc/tt-kmd.gitrev

# Fails at the modpost stage on a kernel configured without CONFIG_HWMON or
# CONFIG_DMA_SHARED_BUFFER, with undefined hwmon_device_register_with_info /
# dma_buf_export / dma_buf_move_notify.
make -C /tmp/tt-kmd modules KDIR="$KDIR"

install -D -m 644 /tmp/tt-kmd/tenstorrent.ko \
    "/lib/modules/$KVER/kernel/drivers/misc/tenstorrent.ko"
depmod -a "$KVER"

# Autoload on boot, and the udev rule that gives /dev/tenstorrent/* sane
# permissions (the payload runs as root, but userspace tooling expects it).
echo tenstorrent > /etc/modules-load.d/simbricks-tenstorrent.conf
install -D -m 644 /tmp/tt-kmd/udev-50-tenstorrent.rules \
    /etc/udev/rules.d/50-tenstorrent.rules
if [ -f /tmp/tt-kmd/modprobe.d-tenstorrent.conf ]; then
    install -D -m 644 /tmp/tt-kmd/modprobe.d-tenstorrent.conf \
        /etc/modprobe.d/tenstorrent.conf
fi

modinfo "/lib/modules/$KVER/kernel/drivers/misc/tenstorrent.ko" | head -12
rm -rf /tmp/tt-kmd

apt-get -y clean
rm -rf /var/lib/apt/lists/*
