#!/bin/bash
#
# Copyright 2026 SimBricks
# SPDX-License-Identifier: MIT
#
# Bake Tenstorrent's TinyLlama demo and its model into a guest image, on top of
# tt-forge.sh, so that it runs without network. Runs as root inside the image
# being built. See simbricks/components/tenstorrent/system/image.py.
#
# In the guest, with /etc/profile.d/*.sh sourced:
#
#     python3.12 "$TINY_LLAMA_DEMO"

set -eux

TINY_LLAMA_MODEL="${TINY_LLAMA_MODEL:-TinyLlama/TinyLlama-1.1B-intermediate-step-1431k-3T}"
TINY_LLAMA_REVISION="${TINY_LLAMA_REVISION:-59f6f375b26bde864a6ca194a9a3044570490064}"
TT_FORGE_REF="${TT_FORGE_REF:-1.4.0}"
TINY_LLAMA_DEMO=/opt/tt-forge/tiny_llama_demo.py
export HF_HOME=/opt/hf
export PATH=$PATH:/usr/local/bin

# transformers brings huggingface_hub and its `hf` command.
PIP_BREAK_SYSTEM_PACKAGES=1 python3.12 -m pip install --no-cache-dir transformers huggingface_hub

# safetensors only: the repository also carries the same weights as a pickle.
hf download "$TINY_LLAMA_MODEL" --revision "$TINY_LLAMA_REVISION" --exclude "*.bin"

# The demo loads the model without a revision, which offline resolves through
# refs/main. A download by commit hash does not write that ref.
CACHE="$HF_HOME/hub/models--$(printf '%s' "$TINY_LLAMA_MODEL" | sed 's|/|--|g')"
mkdir -p "$CACHE/refs"
printf '%s' "$(ls "$CACHE/snapshots")" > "$CACHE/refs/main"

mkdir -p "$(dirname "$TINY_LLAMA_DEMO")"
curl -fsSL -o "$TINY_LLAMA_DEMO" \
    "https://raw.githubusercontent.com/tenstorrent/tt-forge/${TT_FORGE_REF}/demos/tt-xla/nlp/pytorch/tiny_llama_demo.py"

cat > /etc/profile.d/tt-tiny-llama.sh <<PROFILE
export HF_HOME=$HF_HOME
export HF_HUB_OFFLINE=1
export TRANSFORMERS_OFFLINE=1
export TINY_LLAMA_DEMO=$TINY_LLAMA_DEMO
PROFILE

# Fail the build if the model does not resolve offline. The weights are only
# checked for presence, not loaded: that would take several GiB of memory.
HF_HUB_OFFLINE=1 python3.12 -c "
from transformers import AutoConfig, AutoTokenizer
AutoTokenizer.from_pretrained('$TINY_LLAMA_MODEL')
AutoConfig.from_pretrained('$TINY_LLAMA_MODEL')
"
[ -e "$CACHE/snapshots/$(cat "$CACHE/refs/main")/model.safetensors" ]