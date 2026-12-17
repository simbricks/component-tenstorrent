#!/bin/bash
set -eux

# Build and install the adapter plus two libttsims per chip: the single-chip
# build (libttsim_<chip>.so) and the topology-free one for a chip of a
# multi-chip system (libttsim_<chip>_dist.so). Header and static-lib dirs
# default from PREFIX ($PREFIX/include and $PREFIX/lib, from simbricks-lib).
for chip in wh bh; do
    make ttsim-install PREFIX="${PREFIX}" TTSIM_CHIP="${chip}"
done
