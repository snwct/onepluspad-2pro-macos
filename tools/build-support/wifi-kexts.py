#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the WCN7860 native modules (Sm8750Wifi, Sm8750WifiEthernet, Sm8750AirLink) against XNU."""
from pathlib import Path
import runpy
import subprocess
import sys

PROJECT = Path('/project')
ERHAI = PROJECT / 'drivers/soc/wifi'
WORK = Path('/build/wifi')
WIFI = ERHAI / 'Sm8750Wifi'
AWDL_ABI = ERHAI / 'tooling/awdl-abi.py'
AIRLINK = ERHAI / 'Sm8750AirLink'
AIRLINK_GEN = WORK / 'airlink-abi'
OBJCOPY = '/usr/lib/llvm-21/bin/llvm-objcopy'
DISPATCH = '__ZN15OSMetaClassBase25_RESERVEDOSMetaClassBase3Ev=__ZN15OSMetaClassBase8DispatchE5IORPC'
driver = runpy.run_path(str(PROJECT / 'tools/build-support/drivers.py'))
BASE_KC = driver['INPUTS'] / 'desktop_collection.bin'

WORK.mkdir(exist_ok=True)
subprocess.run([sys.executable, ERHAI / 'board-header.py', PROJECT / 'boards/erhai/board.toml',
                WORK / 'ErhaiWifiBoard.h'], check=True)
includes = [WORK, WIFI, ERHAI / 'include', driver['INCLUDE']]
driver['compile_driver']('Sm8750Wifi', [WIFI / 'Sm8750Wifi.cpp', ERHAI / 'WifiFirmware.cpp', WIFI / 'WifiQrtr.c',
                        WIFI / 'WifiProfileFile.c'], includes, descriptor=ERHAI / 'Sm8750Wifi.json')
driver['compile_driver']('Sm8750WifiEthernet', [WIFI / 'Sm8750WifiEthernet.cpp'], includes,
                         descriptor=ERHAI / 'Sm8750WifiEthernet.json')

# Verify pinned 26C5035r IO80211Family/IOSkywalkFamily/corecapture ABI against the donor KC,
# generate Sm8750AirLink base-class headers, compile, remap OSMetaClassBase::Dispatch, and verify objects.
subprocess.run([sys.executable, AWDL_ABI, 'check-kc', BASE_KC], check=True)
subprocess.run([sys.executable, AWDL_ABI, 'header', '--out', AIRLINK_GEN], check=True)
airlink_includes = [AIRLINK_GEN, AIRLINK, ERHAI / 'include', driver['INCLUDE']]
driver['compile_driver'](
    'Sm8750AirLink',
    [AIRLINK / 'Sm8750AirLinkController.cpp', AIRLINK / 'Sm8750AirLinkInterface.cpp',
     AIRLINK / 'Sm8750AirLinkInfra.cpp', AIRLINK / 'Sm8750SkywalkQueues.cpp'],
    airlink_includes,
    descriptor=ERHAI / 'Sm8750AirLink.json',
)

airlink_objs = driver['OUTPUT'] / 'Sm8750AirLink'
for name in ('Sm8750AirLinkController.o', 'Sm8750AirLinkInterface.o',
             'Sm8750AirLinkInfra.o', 'Sm8750SkywalkQueues.o'):
    obj = airlink_objs / name
    remapped = obj.with_suffix('.26C5035r.o')
    subprocess.run([OBJCOPY, f'--redefine-sym={DISPATCH}', obj, remapped], check=True)
    remapped.replace(obj)

subprocess.run([sys.executable, AWDL_ABI, 'check-object', '--class', 'Sm8750AirLinkController',
                airlink_objs / 'Sm8750AirLinkController.o'], check=True)
subprocess.run([sys.executable, AWDL_ABI, 'check-object', '--class', 'Sm8750AirLinkInterface',
                airlink_objs / 'Sm8750AirLinkInterface.o'], check=True)
subprocess.run([sys.executable, AWDL_ABI, 'check-object', '--class', 'Sm8750AirLinkInfra',
                airlink_objs / 'Sm8750AirLinkInfra.o'], check=True)
subprocess.run([sys.executable, AWDL_ABI, 'check-imports',
                '--descriptor', ERHAI / 'Sm8750AirLink.json',
                '--kernel', driver['WORK'] / 'out/k27/kernel.macho', BASE_KC,
                airlink_objs / 'Sm8750AirLinkController.o',
                airlink_objs / 'Sm8750AirLinkInterface.o',
                airlink_objs / 'Sm8750AirLinkInfra.o',
                airlink_objs / 'Sm8750SkywalkQueues.o'], check=True)
