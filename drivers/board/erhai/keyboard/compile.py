#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the pogo serial transport and its physical HID clients."""
from pathlib import Path
import runpy
import subprocess
import sys

repo = Path('/project')
local = Path(__file__).resolve().parent
work = Path('/build/keyboard')
work.mkdir(exist_ok=True)
subprocess.run([sys.executable, local/'board-header.py', repo/'boards/erhai/board.toml', work/'KeyboardBoard.h'], check=True)
drivers = runpy.run_path(str(repo/'tools/build-support/drivers.py'))
drivers['compile_driver']('ErhaiKeyboard', [local/'ErhaiKeyboard.cpp', local/'KeyboardUart.cpp', local/'QupDma.cpp', local/'ChargerService.cpp'],
                          [local, work, repo/'drivers/common/tlmm', drivers['INCLUDE']], descriptor=local/'ErhaiKeyboard.json')
