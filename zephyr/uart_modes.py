# SPDX-License-Identifier: Apache-2.0
"""Resolve the UART APIs needed by enabled Wirelink nodes for Kconfig."""
import os
import pickle
import sys
from pathlib import Path

# Use the same EDT and Python modules as Zephyr's dt_* Kconfig functions.
sys.path.insert(0, str(Path(os.environ["srctree"]) / "scripts/dts/python-devicetree/src"))
with open(os.environ["EDT_PICKLE"], "rb") as source:
    edt = pickle.load(source)

modes = set()
for node in edt.compat2okay["wirelink,uart"]:
    mode = node.props["mode"].val
    if mode == "auto":
        uart = node.props["uart"].val
        mode = "dma" if "dmas" in uart.props else "irq"
    modes.add(mode)
print(" ".join(sorted(modes)))
