#!/bin/bash

set -euo pipefail
sudo apt-get update && sudo apt-get install -y --no-install-recommends \
        libguestfs-tools \
        isc-dhcp-client \
        linux-image-generic \
        xorriso \
        make \
        git
sudo chmod 0644 /boot/vmlinuz-*
conda config --add channels https://conda.simbricks.io/stable
conda install -y gcc gxx simbricks-lib simbricks-local simbricks-qemu-sim-bin simbricks-imagebuild-guestfs
