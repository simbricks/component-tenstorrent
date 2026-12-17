# MIT License
#
# Copyright (c) 2026 SimBricks
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

CXX               ?= c++
PYTHON            ?= python

# Inside a conda build this is the host/build prefix.
PREFIX            ?= $(shell pwd)/out

# Where simbricks-lib is installed; in the SimBricks devcontainer, $CONDA_PREFIX.
SIMBRICKS_INC_DIR ?= $(PREFIX)/include
SIMBRICKS_LIB_DIR ?= $(PREFIX)/lib

TTSIM_PY_SIM      := ttsim_sim_bm_py
TTSIM_PY_SYS      := ttsim_sys_py

# Optional: redirect conda-build output, e.g. OUTPUT_FOLDER=./conda-out.
OUTPUT_FOLDER     ?=
OUTPUT_FLAG       := $(if $(OUTPUT_FOLDER),--output-folder $(OUTPUT_FOLDER))
SIMB_CONDA_CHANNEL:= -c https://conda.simbricks.io/latest
BASE_BUILD_CMD    := conda build $(SIMB_CONDA_CHANNEL) -m conda-recipes/conda_build_config.yaml $(OUTPUT_FLAG)

TTSIM_DIR         := ttsim
TTSIM_CHIP        ?= bh
LIBTTSIM          := $(TTSIM_DIR)/src/_out/$(TTSIM_CHIP)/libttsim.so
# The chip's topology-free build, for one chip of a multi-chip system
LIBTTSIM_DIST     := $(TTSIM_DIR)/src/_out/$(TTSIM_CHIP)_dist/libttsim.so

.PHONY: all \
        ttsim-build ttsim-install \
        ttsim-python-develop \
        ttsim-sim-bm-py-conda ttsim-sys-py-conda ttsim-sim-bm-bin-conda \
        conda-packages pypi-build pypi-publish \
        libttsim clean

## --- ttsim_bm SimBricks adapter --------------------------------------------

ttsim-build: libttsim
	$(MAKE) -C ttsim_bm all CXX="$(CXX)" \
	    SIMBRICKS_INC_DIR="$(SIMBRICKS_INC_DIR)" \
	    SIMBRICKS_LIB_DIR="$(SIMBRICKS_LIB_DIR)"

ttsim-install: ttsim-build
	$(MAKE) -C ttsim_bm install-ttsim PREFIX="$(PREFIX)"
	install -d $(PREFIX)/lib
	install -m 755 $(LIBTTSIM) $(PREFIX)/lib/libttsim_$(TTSIM_CHIP).so
	install -m 755 $(LIBTTSIM_DIST) $(PREFIX)/lib/libttsim_$(TTSIM_CHIP)_dist.so

## --- libttsim.so ------------------------------------------------------------

# Built from the ttsim submodule into $(LIBTTSIM).
libttsim:
	cd $(TTSIM_DIR) && ./make.py --inherit-env src/_out/$(TTSIM_CHIP)/libttsim.so \
	    src/_out/$(TTSIM_CHIP)_dist/libttsim.so

## --- Python packages --------------------------------------------------------

ttsim-python-develop:
	$(PYTHON) -m pip install -e ./$(TTSIM_PY_SYS)
	$(PYTHON) -m pip install -e ./$(TTSIM_PY_SIM)

## --- Conda packages ---------------------------------------------------------

ttsim-sys-py-conda:
	$(BASE_BUILD_CMD) conda-recipes/simbricks-tenstorrent-sys-py

ttsim-sim-bm-py-conda: ttsim-sys-py-conda
	$(BASE_BUILD_CMD) conda-recipes/simbricks-tenstorrent-sim-bm-py

ttsim-sim-bm-bin-conda:
	$(BASE_BUILD_CMD) conda-recipes/simbricks-tenstorrent-sim-bm-bin

conda-packages: ttsim-sim-bm-py-conda ttsim-sys-py-conda ttsim-sim-bm-bin-conda

## --- PyPI packages ----------------------------------------------------------

pypi-build:
	poetry build -C $(TTSIM_PY_SIM)
	poetry build -C $(TTSIM_PY_SYS)

pypi-publish: pypi-build
	poetry publish -C $(TTSIM_PY_SIM)
	poetry publish -C $(TTSIM_PY_SYS)

all: conda-packages

clean:
	-$(MAKE) -C ttsim_bm clean
	rm -rf $(TTSIM_PY_SIM)/dist $(TTSIM_PY_SYS)/dist $(TTSIM_DIR)/src/_out
