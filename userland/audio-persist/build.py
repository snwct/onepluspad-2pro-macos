#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build, sign and stage the event-driven CoreAudio volume persistence LaunchAgent."""
import os
from pathlib import Path
import shutil
import subprocess
import sys


def build(work):
    source = Path(__file__).resolve().parent
    obj = work / 'erhai-audio-persist.o'
    root = work / 'install'
    target = root / 'usr/local/libexec/erhai-audio-persist'
    target.parent.mkdir(parents=True, exist_ok=True)
    sdk, cc, ld, signer = (os.environ[k] for k in ('SDK', 'CC', 'LD', 'SIGNER'))
    subprocess.run([cc, '-target', 'arm64e-apple-macos14.0', '-isysroot', sdk,
                    '-Wall', '-Wextra', '-Werror', '-O2', '-fobjc-arc', '-fblocks',
                    '-I', source, '-c', source / 'erhai-audio-persist.m', '-o', obj], check=True)
    subprocess.run([ld, '-arch', 'arm64e', '-platform_version', 'macos', '14.0', '26.1',
                    '-syslibroot', sdk, '-o', target, obj,
                    '-framework', 'Foundation', '-framework', 'CoreFoundation',
                    '-framework', 'CoreAudio', '-lobjc', '-lSystem'], check=True)
    subprocess.run([signer, 'sign', '--config-file', '/dev/null', '--binary-identifier',
                    'org.erhai.audio-persist', target], check=True)
    target.chmod(0o755)
    launch = root / 'Library/LaunchAgents/org.erhai.audio-persist.plist'
    launch.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source / launch.name, launch)
    launch.chmod(0o644)


if __name__ == '__main__':
    build(Path(sys.argv[1]))
