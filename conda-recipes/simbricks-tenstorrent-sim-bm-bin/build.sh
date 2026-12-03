#!/bin/bash
set -eux

# Build and install the adapter plus one libttsim per chip. Header and static-lib
# dirs default from PREFIX ($PREFIX/include and $PREFIX/lib, from simbricks-lib).
for chip in wh bh; do
    make ttsim-install PREFIX="${PREFIX}" TTSIM_CHIP="${chip}"
done
