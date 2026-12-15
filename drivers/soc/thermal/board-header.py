#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the board's connector thermistor channels and cmd-db window for Sm8750Thermal."""
import json
from pathlib import Path
import sys
import tomllib

ROLES = ('connector', 'connector2')
board = tomllib.loads(Path(sys.argv[1]).read_text())
connectors = board['thermal']['connectors']
adsp = board['adsp']
rows = [f'    {{{json.dumps(c["name"])}, {json.dumps(c["label"])}, "", {c["reg"]:#x}, Gen::gen{c["gen"]}, '
        f'{c["decimation"]}, {c["settle_us"]}, Role::{role}}},' for c, role in zip(connectors, ROLES, strict=True)]
Path(sys.argv[2]).write_text('\n'.join([
    '// SPDX-License-Identifier: BSD-2-Clause-Patent',
    '// Generated from boards/erhai/board.toml [thermal] and [adsp].',
    '#pragma once',
    '#include <stdint.h>',
    'namespace sm8750thermal::adc {',
    'constexpr ChannelDesc connectors[] = {', *rows, '};',
    '}',
    'namespace sm8750thermal::membw {',
    f'constexpr uint64_t kCmdDbPa = {adsp["cmd_db"]:#x}ULL;',
    f'constexpr uint32_t kCmdDbBytes = {adsp["cmd_db_size"]:#x}u;',
    '}', '']))
