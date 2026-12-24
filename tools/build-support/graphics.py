#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and sign the Metal driver's bundle, its firmware loader and its probe in the build container."""
import os
from pathlib import Path
import subprocess
import sys

SUPPORT = Path(__file__).resolve().parent
USERLAND = SUPPORT.parents[1] / 'userland'
BASE = Path('/build')
GFX = BASE / 'graphics'
SDK = Path(os.environ['MACOS_SDK'])
CC = Path('/usr/lib/llvm-21/bin/clang')
LD = Path('/opt/apple-toolchain/bin/aarch64-apple-darwin-ld')


def run(*args):
    subprocess.run([str(a) for a in args], check=True)


def program(name, identifier, sources, libraries, *flags):
    target = ['-target', 'arm64e-apple-macos14.0', '-isysroot', SDK, '-O2', '-Wall', '-Wextra', '-Werror', *flags]
    objects = []
    for source in sources:
        objects.append(GFX / f'{name}-{source.stem}.o')
        run('/usr/bin/ccache', CC, *target, '-c', source, '-o', objects[-1])
    run(LD, '-arch', 'arm64e', '-platform_version', 'macos', '14.0', '26.1', '-syslibroot', SDK, '-e', '_main',
        '-o', GFX / name, *objects, *libraries, '-lSystem')
    run('rcodesign', 'sign', '--config-file', '/dev/null', '--binary-identifier', identifier, GFX / name)


def frameworks(*names):
    return [argument for name in names for argument in ('-framework', name)]


def main():
    run(sys.executable, SUPPORT / 'nativemetal.py', '--output', GFX / 'NativeAdrenoMetal.bundle')
    program('adreno-firmware', 'org.unixnu.adreno-firmware', [USERLAND / 'firmware-loader/main.c'],
            frameworks('CoreFoundation', 'IOKit'))
    program('erhai-metal-probe', 'org.erhai.metal-probe', [USERLAND / 'metal-probe/main.m', USERLAND / 'metal-probe/registry.m'],
            ['-lz', *frameworks('Foundation', 'Metal', 'IOKit', 'IOSurface', 'Security', 'CoreFoundation'), '-lobjc'],
            '-fobjc-arc', '-fblocks')


if __name__ == '__main__':
    main()
