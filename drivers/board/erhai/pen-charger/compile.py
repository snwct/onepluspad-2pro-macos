#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the board's CPS8601 inductive pen charger driver."""
from pathlib import Path
import runpy
import sys
import tomllib


def write_board_header(board_toml: Path, output: Path) -> None:
    board = tomllib.loads(board_toml.read_text())
    pen = board['stylus']['charger']
    if not (1 <= pen['ocp_threshold'] <= 3000 and 1 <= pen['lvp_threshold'] <= 5000 and
            3000 <= pen['ovp_threshold'] <= 20000 and 1 <= pen['fod_threshold'] <= 0xffff):
        raise ValueError('[stylus.charger] protection thresholds out of CPS8601 range')
    if not (2050 <= pen['hboost_default_mv'] <= 14750 and 2050 <= pen['hboost_attach_mv'] <= 14750):
        raise ValueError('[stylus.charger] hboost voltages must lie in 2050..14750 mV')
    if len(pen['i2c_pins']) != 2:
        raise ValueError('[stylus.charger] i2c_pins must contain [sda, scl]')

    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text('\n'.join([
        '// SPDX-License-Identifier: BSD-2-Clause-Patent',
        '// Generated from boards/erhai/board.toml [stylus.charger].',
        '#pragma once',
        '#include <stdint.h>',
        '#include "PenChargerSession.h"',
        'namespace erhaipencharger {',
        f'constexpr uint64_t kTlmm = {pen["tlmm"]:#x}ULL;',
        f'constexpr uint8_t kI2cAddress = {pen["address"]:#x};',
        f'constexpr unsigned kI2cPins[2] = {{{pen["i2c_pins"][0]}, {pen["i2c_pins"][1]}}};',
        f'constexpr unsigned kIrqGpio = {pen["irq_gpio"]};',
        f'constexpr unsigned kSleepGpio = {pen["sleep_gpio"]};',
        f'constexpr unsigned kScanGpio = {pen["scan_gpio"]};',
        f'constexpr unsigned kSwEnGpio = {pen["sw_en_gpio"]};',
        f'constexpr unsigned kOffStateGpio = {pen["off_state_gpio"]};',
        'constexpr Config kBoardConfig = {',
        f'    {pen["ocp_threshold"]},',
        f'    {pen["ovp_threshold"]},',
        f'    {pen["lvp_threshold"]},',
        f'    {pen["fod_threshold"]},',
        f'    erhaipower::hboostCodeFromMv({pen["hboost_default_mv"]}),',
        f'    erhaipower::hboostCodeFromMv({pen["hboost_attach_mv"]}),',
        '};',
        '}', '']))


def main() -> None:
    if len(sys.argv) == 4 and sys.argv[1] == '--header':
        write_board_header(Path(sys.argv[2]), Path(sys.argv[3]))
        return
    repo = Path('/project')
    here = Path(__file__).resolve().parent
    work = Path('/build/pen-charger')
    write_board_header(repo / 'boards/erhai/board.toml', work / 'ErhaiPenChargerBoard.h')
    drivers = runpy.run_path(str(repo / 'tools/build-support/drivers.py'))
    drivers['compile_driver']('ErhaiPenCharger', [here / 'ErhaiPenCharger.cpp'],
                              [here, work, repo / 'drivers/soc/power', repo / 'drivers/soc/power/pump',
                               repo / 'drivers/common/tlmm'],
                              descriptor=here / 'ErhaiPenCharger.json')


if __name__ == '__main__':
    main()
