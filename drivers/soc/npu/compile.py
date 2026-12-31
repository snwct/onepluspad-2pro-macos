#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile Sm8750Npu using the pinned build environment."""
from pathlib import Path
import runpy
here = Path(__file__).resolve().parent
drivers = runpy.run_path('/project/tools/build-support/drivers.py')
drivers['compile_driver']('Sm8750Npu', [here / 'Sm8750Npu.cpp'],
                          [here, drivers['INCLUDE']], descriptor=here / 'Sm8750Npu.json')
