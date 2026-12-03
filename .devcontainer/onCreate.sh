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
sudo chmod 666 /dev/kvm
conda config --add channels https://conda.simbricks.io/stable
conda install -y gcc gxx simbricks-lib simbricks-local simbricks-qemu-sim-bin==0.6.0 simbricks-imagebuild-guestfs
make ttsim-python-develop
make libttsim
