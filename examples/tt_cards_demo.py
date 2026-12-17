#!/usr/bin/env python3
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

"""Guest side of examples/ttsim_cards.py: enumerate the simulated chips.

Checks that the stack sees the system the run built: how many chips, how
many of them on PCIe, and that each chip opens and closes. Prints one
`TTSIM CARDS:` line per step and a final PASS/FAIL line with the counts.

    tt_cards_demo.py EXPECTED_DEVICES EXPECTED_PCIE_DEVICES
"""

import os
import sys
import time

os.environ.setdefault("TT_METAL_SLOW_DISPATCH_MODE", "1")
os.environ.setdefault("TT_METAL_DISABLE_SFPLOADMACRO", "1")

import ttnn  # noqa: E402


def count(*names: str) -> int:
    """ttnn has renamed these across releases; use whichever exists."""
    for name in names:
        fn = getattr(ttnn, name, None)
        if fn is not None:
            return int(fn())
    raise AttributeError(f"ttnn has none of {names}")


def main() -> int:
    want_devices = int(sys.argv[1])
    want_pcie = int(sys.argv[2])

    t0 = time.time()
    devices = count("get_num_devices", "GetNumAvailableDevices")
    pcie = count("get_num_pcie_devices", "GetNumPCIeDevices")
    print(
        f"TTSIM CARDS: {devices} devices, {pcie} on PCIe (enumerated in {time.time() - t0:.1f}s)",
        flush=True,
    )

    opened = 0
    for device_id in range(devices):
        t0 = time.time()
        try:
            device = ttnn.open_device(device_id=device_id)
        except Exception as e:  # report and go on to the next chip
            print(f"TTSIM CARDS: device {device_id} failed to open: {e}", flush=True)
            continue
        try:
            grid = device.compute_with_storage_grid_size()
            print(
                f"TTSIM CARDS: device {device_id} open in {time.time() - t0:.1f}s, "
                f"arch {device.arch()}, grid {grid.x}x{grid.y}",
                flush=True,
            )
            opened += 1
        finally:
            ttnn.close_device(device)

    ok = devices == want_devices and pcie == want_pcie and opened == devices
    verdict = "PASS" if ok else "FAIL"
    print(
        f"TTSIM CARDS: {verdict} devices={devices}/{want_devices} pcie={pcie}/{want_pcie} "
        f"opened={opened}/{devices}",
        flush=True,
    )
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
