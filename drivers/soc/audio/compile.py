#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the remote processor service and its audio client against this kernel."""
from pathlib import Path
import runpy
import subprocess
import sys

repo = Path('/project')
work = Path('/build/audio')
work.mkdir(exist_ok=True)
local = repo / 'drivers/soc'
audio = local / 'audio/Sm8750Audio'
power = local / 'power'
adsp = power / 'Sm8750Power'
drivers = runpy.run_path(str(repo / 'tools/build-support/drivers.py'))
subprocess.run([sys.executable, local/'audio/board-header.py', repo/'boards/erhai/board.toml', work/'ErhaiAudioBoard.h'], check=True)
subprocess.run([sys.executable, local/'audio-input/board-header.py', repo/'boards/erhai/board.toml', work/'ErhaiMicBoard.h'], check=True)
deps = [work, drivers['INCLUDE']]
targets = sys.argv[1:] or ['ErhaiAdsp', 'ErhaiNpu', 'ErhaiAudio']
if 'ErhaiAdsp' in targets:
    sources = ['Sm8750Adsp.cpp', 'Sm8750Cdsp.cpp', 'Sm8750AdspFirmware.c', 'QcomGlink.c', 'QcomQmp.c',
               'QcomRpmh.c', 'QcomSmem.c', 'QcomSmp2p.c', 'Sm8750Qrtr.c', 'QcomQrtr.c', 'QrtrPorts.c']
    common = repo / 'drivers/common'
    drivers['compile_driver']('ErhaiAdsp', [local/'adsp/ErhaiAdsp.cpp', *(adsp/n for n in sources),
                              common/'fat/FatVolume.c', common/'mdt/QcomMdt.c', common/'scm/Sm8750Scm.c'],
                              [adsp, *deps], descriptor=local/'adsp/ErhaiAdsp.json')
if 'ErhaiNpu' in targets:
    npu = local / 'npu'
    drivers['compile_driver']('ErhaiNpu', [npu/'ErhaiNpu.cpp'], [npu, adsp, *deps],
                              descriptor=npu/'ErhaiNpu.json')
if 'ErhaiAudio' in targets:
    subprocess.run([sys.executable, local/'audio/aw-profile.py', work/'AwProfile.h'], check=True)
    drivers['compile_driver']('ErhaiAudio', [*sorted((local/'audio').glob('*.cpp')), *sorted((local/'audio-input').glob('*.cpp')),
                              *(audio/n for n in ('Sm8750Gpr.c','Sm8750AudioReach.c','AudioSequence.c'))],
                              [local/'audio', local/'audio-input', audio, *deps, adsp], descriptor=local/'audio/ErhaiAudio.json')
