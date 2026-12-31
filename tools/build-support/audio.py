#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build keys of the Qualcomm audio processor and the board playback transport."""
import ast
import hashlib
import json
import re
import runpy
import sys
import tomllib
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[2]
AUDIO = PROJECT / 'drivers/soc/audio'
CAPTURE = PROJECT / 'drivers/soc/audio-input'
KERNEL_BUILD_KEYS = ('builder', 'container', 'kdk', 'sdk', 'mac_sdk',
                     'desktop_collection', 'mac17j_segments')
DRIVER_GROUP_FUNCTIONS = {
    'display-abi': ('display_abi',),
    'gpu': ('graphics',),
    'display': ('display_driver',),
    'usb': ('usb_driver', 'usb_host'),
    'storage': ('storage_group', 'platform_standin', 'storage_driver', 'software_aes'),
    'input': ('input_driver',),
    'policy': ('policy_driver',),
    'bluetooth': ('bluetooth_driver',),
    'video': ('video_driver',),
    'sensors': ('sensors_driver',),
    'thermal': ('thermal_driver',),
    'torch': ('extra_driver',),
    'virt': ('extra_driver',),
    'npu': ('extra_driver',),
    'dp': ('extra_driver',),
    'camera': ('extra_driver',),
    'wifi': (),
    'adsp': (),
    'audio': (),
    'power': (),
}
ALL_SCOPED_FUNCTIONS = {fn for fns in DRIVER_GROUP_FUNCTIONS.values() for fn in fns} | {'run_group'}


def drivers_py_digest(group=None, drivers_path=None):
    """Hash tools/build-support/drivers.py with the per-group recipes scoped to group."""
    drivers_path = drivers_path or (PROJECT / 'tools/build-support/drivers.py')
    raw = drivers_path.read_text(encoding='utf-8')
    if group is None:
        return hashlib.sha256(raw.encode('utf-8')).digest()
    # Source text, not ast.unparse: unparse output differs between Python releases, and the key must not.
    tree = ast.parse(raw)
    fn_sources = {}
    common_nodes = []
    for node in tree.body:
        text = ast.get_source_segment(raw, node)
        if isinstance(node, ast.FunctionDef) and node.name in ALL_SCOPED_FUNCTIONS:
            fn_sources[node.name] = text
        elif isinstance(node, ast.If) and ast.get_source_segment(raw, node.test) == "__name__ == '__main__'":
            continue
        else:
            common_nodes.append(text)
    state = hashlib.sha256('\n'.join(common_nodes).encode('utf-8') + b'\0')
    for fn in DRIVER_GROUP_FUNCTIONS.get(group, ()):
        state.update(fn.encode('utf-8') + b'\0' + fn_sources.get(fn, '').encode('utf-8') + b'\0')
    return state.digest()


def is_kernel_abi_patch(patch_path):
    """True unless patch_path touches exclusively implementation-only (.c/.cc/.cpp/.s/.S) files under bsd/."""
    targets = []
    for line in patch_path.read_text(encoding='utf-8', errors='replace').splitlines():
        if line.startswith(('+++ ', '--- ')):
            tok = line[4:].split('\t')[0].strip()
            if tok != '/dev/null':
                targets.append(re.sub(r'^[ab]/', '', tok))
        elif (m := re.match(r'diff --git a/(\S+) b/(\S+)', line)):
            for side in (m[1], m[2]):
                if side != '/dev/null':
                    targets.append(side)
    if not targets:
        return True
    for target in targets:
        suf = Path(target).suffix
        if suf in ('.h', '.hpp', '.defs', '.iig', '.modulemap'):
            return True
        if target.startswith(('osfmk/', 'pexpert/', 'iokit/', 'EXTERNAL_HEADERS/', 'libkern/')):
            return True
        if not (target.startswith('bsd/') and suf in ('.c', '.cc', '.cpp', '.s', '.S')):
            return True
    return False


def hash_kernel_abi_patches(digest, project=None):
    """Hash XNU patches that can affect exported headers or kext ABI, skipping .c-only bsd/ patches."""
    project = project or PROJECT
    pc = runpy.run_path(str(project / 'tools/build-support/product_cache.py'))
    root = project / 'kernel/patches/xnu-12377.121.6'
    abi_patches = {p.relative_to(root).as_posix(): p
                   for p in pc['sources'](root, '*.patch') if is_kernel_abi_patch(p)}
    series_abi = [e for line in (root / 'series').read_text(encoding='utf-8').splitlines()
                  if (e := line.strip()) and not e.startswith('#') and e in abi_patches]
    digest.update(b'series-abi\0' + '\n'.join(series_abi).encode('utf-8') + b'\0')
    pc['hash_paths'](digest, project, [abi_patches[k] for k in sorted(abi_patches)])


def compiler_inputs(group=None):
    # Every native kext compiles against the XNU kernel ABI/recipes, the pinned native glue,
    # the macOS/iOS SDK headers, the desktop collection display ABI, and shared driver headers.
    pin = tomllib.loads((PROJECT / 'pins/kernel-build.lock.toml').read_text())
    meta = {k: pin[k] for k in KERNEL_BUILD_KEYS}
    digest = hashlib.sha256(json.dumps(meta, sort_keys=True).encode())
    pc = runpy.run_path(str(PROJECT / 'tools/build-support/product_cache.py'))
    paths = [
        PROJECT / 'pins/kernel.lock.toml',
        PROJECT / 'tools/build-support/kernel.py',
        PROJECT / 'tools/build-support/kdk-headers.py',
        PROJECT / 'tools/xnu-tree',
        *pc['sources'](PROJECT / 'drivers/common/include', '*.h', recursive=False),
        *pc['sources'](PROJECT / 'drivers/common/irq', '*.h', recursive=False),
        *pc['sources'](PROJECT / 'drivers/common/smmu', '*.h', recursive=False),
        *pc['sources'](PROJECT / 'drivers/common/scm', '*.*', recursive=False),
        *pc['sources'](PROJECT / 'drivers/common/mdt', '*.*', recursive=False),
        *pc['sources'](PROJECT / 'drivers/common/fat', '*.*', recursive=False),
        *pc['sources'](PROJECT / 'drivers/common/rpmh', '*.h', recursive=False),
        *pc['sources'](PROJECT / 'drivers/common/hid', '*.h'),
        *pc['sources'](PROJECT / 'drivers/common/geni', '*.h', recursive=False),
        *pc['sources'](PROJECT / 'drivers/common/tlmm', '*.h', recursive=False),
        PROJECT / 'drivers/common/kext/NativeKextGlue.cpp',
        *pc['sources'](PROJECT / 'drivers/common/log', '*.h', recursive=False),
        *pc['sources'](PROJECT / 'drivers/common/privilege', '*.h', recursive=False),
        PROJECT / 'drivers/common/network/include',
    ]
    pc['hash_paths'](digest, PROJECT, paths)
    digest.update(b'drivers.py\0' + drivers_py_digest(group) + b'\0')
    hash_kernel_abi_patches(digest, PROJECT)
    return digest.digest()


def version():
    board = runpy.run_path(str(PROJECT / 'tools/board.py'))
    digest = hashlib.sha256(json.dumps(board['CONFIG']['audio'], sort_keys=True).encode())
    digest.update(compiler_inputs('audio'))
    pc = runpy.run_path(str(PROJECT / 'tools/build-support/product_cache.py'))
    return pc['hash_paths'](digest, PROJECT, [
        board['PINS']/'vendor-firmware.lock.toml', Path(__file__), board['FIRMWARE']/board['CONFIG']['audio']['amp_profile'],
        PROJECT/'drivers/soc/wifi/Sm8750Wifi/WifiSmmuWindow.h', AUDIO, CAPTURE, PROJECT/'drivers/soc/audio-output',
        PROJECT/'drivers/soc/power/Sm8750Power']).hexdigest()
