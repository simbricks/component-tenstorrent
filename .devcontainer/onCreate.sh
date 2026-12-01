#!/bin/bash

set -euo pipefail
conda config --add channels https://conda.simbricks.io/stable
conda install -y gcc gxx make git simbricks-lib simbricks-local simbricks-qemu-sim-bin simbricks-imagebuild-guestfs
