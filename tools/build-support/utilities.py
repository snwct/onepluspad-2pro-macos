#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build, sign and stage native desktop utilities."""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import runpy
import shutil
import subprocess
import sys
import tarfile
import tomllib
import zipfile

PROJECT = Path(__file__).resolve().parents[2]
BINARIES = ('usr/local/bin/gop-shot', 'usr/local/bin/erhai-torch', 'usr/local/bin/erhai-pen', 'usr/local/bin/erhai-npu',
            'usr/local/bin/erhai-camera', 'Applications/ErhaiCamera.app/Contents/MacOS/ErhaiCamera',
            'Applications/ErhaiStatus.app/Contents/MacOS/ErhaiStatus', 'Applications/ErhaiPen.app/Contents/MacOS/ErhaiPen',
            'usr/local/bin/erhai-bench', 'usr/local/bin/boot-switch', 'usr/local/libexec/sm8750-usb-shell',
            'usr/local/libexec/erhai-osk', 'Library/Input Methods/ErhaiTouchKeyboard.app/Contents/MacOS/ErhaiTouchKeyboard',
            'usr/local/libexec/erhai-panel-rate', 'usr/local/libexec/erhai-cover', 'usr/local/libexec/erhai-thermald',
            'usr/local/libexec/ErhaiCameraExtension.systemextension/Contents/MacOS/ErhaiCameraExtension',
            'System/Library/Video/Plug-Ins/Sm8750VideoService.bundle/Contents/MacOS/Sm8750VideoService',
            'System/Library/Audio/Plug-Ins/HAL/ErhaiAOPAudioPlugin.driver/Contents/MacOS/ErhaiAOPAudioPlugin')
DEV_BINARIES = ('usr/local/bin/erhai-bt-probe', 'usr/local/bin/erhai-abi-probe')
REQUIRED_RELEASE = (*BINARIES, 'Applications/ErhaiCamera.app/Contents/Info.plist',
                    'Applications/ErhaiStatus.app/Contents/Info.plist',
                    'Applications/ErhaiStatus.app/Contents/Resources/AppIcon.icns',
                    'Applications/ErhaiStatus.app/Contents/Resources/en.lproj/Localizable.strings',
                    'Applications/ErhaiStatus.app/Contents/Resources/zh-Hans.lproj/Localizable.strings',
                    'Applications/ErhaiStatus.app/Contents/Resources/zh-Hant.lproj/Localizable.strings',
                    'Applications/ErhaiPen.app/Contents/Info.plist',
                    'Applications/ErhaiPen.app/Contents/_CodeSignature/CodeResources',
                    'Library/Input Methods/ErhaiTouchKeyboard.app/Contents/Info.plist',
                    'Library/Input Methods/ErhaiTouchKeyboard.app/Contents/_CodeSignature/CodeResources',
                    'Library/Input Methods/ErhaiTouchKeyboard.app/Contents/Resources/en.lproj/InfoPlist.strings',
                    'Library/Input Methods/ErhaiTouchKeyboard.app/Contents/Resources/zh-Hans.lproj/InfoPlist.strings',
                    'usr/local/libexec/ErhaiCameraExtension.systemextension/Contents/Info.plist',
                    'usr/local/libexec/ErhaiCameraExtension.systemextension/Contents/_CodeSignature/CodeResources',
                    'System/Library/Video/Plug-Ins/Sm8750VideoService.bundle/Contents/Info.plist',
                    'System/Library/Video/Plug-Ins/Sm8750VideoService.bundle/Contents/_CodeSignature/CodeResources',
                    'System/Library/Audio/Plug-Ins/HAL/ErhaiAOPAudioPlugin.driver/Contents/Info.plist',
                    'System/Library/Audio/Plug-Ins/HAL/ErhaiAOPAudioPlugin.driver/Contents/_CodeSignature/CodeResources',
                    'Library/LaunchDaemons/org.erhai.sm8750-usb-shell.plist',
                    'Library/LaunchDaemons/org.erhai.thermald.plist',
                    'Library/LaunchDaemons/org.erhai.camera.extension.plist',
                    'Library/LaunchAgents/org.erhai.osk.plist', 'Library/LaunchAgents/org.erhai.touchkeyboard.plist',
                    'Library/LaunchAgents/org.erhai.panel-rate.plist',
                    'Library/LaunchAgents/org.erhai.pen.plist', 'Library/LaunchAgents/org.erhai.cover.plist')
REQUIRED = (*REQUIRED_RELEASE, *DEV_BINARIES)


def install_entries(directory, development=False):
    executables = set(BINARIES + (DEV_BINARIES if development else ()))
    entries = []
    for p in sorted(directory.rglob('*')):
        if not p.is_file():
            continue
        rel = p.relative_to(directory).as_posix()
        if not development and rel in DEV_BINARIES:
            continue
        entries.append((p, 0o755 if rel in executables else 0o644))
    return entries


def erhaistatus_pin():
    """The pinned ErhaiStatus release: url, filename, sha256 and version."""
    return tomllib.loads((PROJECT / 'pins/erhaistatus.lock.toml').read_text())['erhaistatus']


def stage_erhaistatus(work, root, signer):
    """The pinned release, unpacked into Applications and re-signed with Accessibility for the scroll-direction event
    tap, granted by the signature as userland/bt-probe gets Bluetooth."""
    app = root / 'Applications/ErhaiStatus.app'
    shutil.rmtree(app, ignore_errors=True)
    with zipfile.ZipFile(work / erhaistatus_pin()['filename']) as archive:
        archive.extractall(root / 'Applications')
    entitlements = work / 'ErhaiStatus.entitlements.plist'
    entitlements.write_bytes(plistlib.dumps({'com.apple.private.tcc.allow': ['kTCCServiceAccessibility']}))
    (app / 'Contents/MacOS/ErhaiStatus').chmod(0o755)
    subprocess.run([signer, 'sign', '--config-file', '/dev/null', '--entitlements-xml-file', entitlements, app],
                   check=True)


def version():
    """Content key covering every source, header, pin and tool that builds the native utilities."""
    pin = tomllib.loads((PROJECT / 'pins/kernel-build.lock.toml').read_text())
    files = runpy.run_path(str(PROJECT / 'tools/board.py'))
    board = files['CONFIG']
    layout = runpy.run_path(str(PROJECT / 'tools/installer/layout.py'))
    meta = {
        'container': pin['container'],
        'mac_sdk': pin['mac_sdk'],
        'boot_switch': {
            **{key: board['boot']['stage0'].get(key) for key in (
                'sdam_offset', 'sdam_stage_offset', 'sdam_of_suffix', 'sdam_header_offset', 'sdam_header_value')},
            'esp_label': board.get('boot', {}).get('menu', {}).get('esp_label') or layout['ESP_NAME'],
        },
        'erhaistatus': erhaistatus_pin(),
        'product': board['adt']['product']['string']['product-name'],
    }
    state = hashlib.sha256(json.dumps(meta, sort_keys=True).encode())
    pc = runpy.run_path(str(PROJECT / 'tools/build-support/product_cache.py'))
    paths = [
        PROJECT / 'VERSION',
        PROJECT / 'tools/project_identity.py',
        PROJECT / 'tools/build-support/utilities.py',
        PROJECT / 'boot/stage0/handoff.h',
        PROJECT / 'boot/guard/boot_guard.h',
        PROJECT / 'tools/boot-switch/boot-switch.c',
        PROJECT / 'tools/boot-switch/build.py',
        *(PROJECT / 'userland' / name for name in ('gop-shot', 'torch', 'stylus', 'npu', 'bench', 'camera', 'camera-extension', 'usb-shell', 'osk', 'panel-rate', 'cover', 'thermald', 'bt-probe', 'abi-probe', 'video-service', 'aop-audio-plugin')),
        PROJECT / 'drivers/soc/frametrace/FrameTrace.h',
        PROJECT / 'drivers/common/include/Sm8750BoardServices.h',
        PROJECT / 'drivers/common/include/Sm8750CdspContract.h',
        *pc['sources'](PROJECT / 'drivers/soc/camera', '*.h', recursive=False),
        files['DRIVERS'] / 'camera',
        # The video service's Info.plist is the video driver's decoder list, built from its sources.
        PROJECT / 'drivers/soc/video',
    ]
    pc['hash_paths'](state, PROJECT, paths)
    return state.hexdigest()


def _object_paths(work, name, src_files):
    # A source index stays unique even for identical names in different directories.
    return [work / f'{name}-{index}.o' for index in range(len(src_files))]


def _container_compile():
    work = Path('/build/utilities')
    root = work / 'install'
    (root / 'usr/local/bin').mkdir(parents=True, exist_ok=True)
    sdk = os.environ['MACOS_SDK']
    cc = '/usr/lib/ccache/clang'
    ld = '/opt/apple-toolchain/bin/aarch64-apple-darwin-ld'
    signer = '/usr/local/bin/rcodesign'
    for name, folder, src_files, frameworks in [
        ('gop-shot', 'gop-shot', ('gop-shot.c', 'Decompress.m'),
         ('CoreFoundation', 'CoreGraphics', 'ImageIO', 'Foundation', 'Metal')),
        ('erhai-torch', 'torch', ('erhai-torch.c',), ('CoreFoundation', 'IOKit')),
        ('erhai-pen', 'stylus', ('erhai-pen.c',), ('CoreFoundation', 'IOKit')),
        ('erhai-npu', 'npu', ('erhai-npu.c', 'mobilenetv2_ref.c'), ('CoreFoundation', 'IOKit')),
        ('erhai-bench', 'bench', ('erhai-bench.c',), ('CoreFoundation', 'CoreGraphics', 'IOKit')),
        ('erhai-panel-rate', 'panel-rate', ('erhai-panel-rate.c',), ('CoreFoundation', 'CoreGraphics', 'ColorSync', 'IOKit')),
        ('erhai-cover', 'cover', ('erhai-cover.m',), ('CoreBluetooth', 'CoreFoundation', 'Foundation', 'IOKit')),
    ]:
        source = PROJECT / 'userland' / folder
        objects = _object_paths(work, name, src_files)
        for src, obj in zip(src_files, objects):
            subprocess.run([cc, '-target', 'arm64e-apple-macos14.0', '-isysroot', sdk, '-std=c11',
                            *(['-fobjc-arc'] if src.endswith('.m') else []),
                            '-D_DARWIN_C_SOURCE', '-O2', '-I', source, '-c', source / src, '-o', obj], check=True)
        binary, = (root / path for path in BINARIES if path.endswith('/' + name))
        binary.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([ld, '-arch', 'arm64e', '-platform_version', 'macos', '14.0', '26.1',
                        '-syslibroot', sdk, '-o', binary, *objects,
                        *(v for f in frameworks for v in ('-framework', f)), '-lSystem',
                        *(['-lobjc'] if any(src.endswith('.m') for src in src_files) else [])], check=True)
        entitlements = source / 'entitlements.plist'
        subprocess.run([signer, 'sign', '--config-file', '/dev/null', '--binary-identifier', 'org.erhai.' + name,
                        *(['--entitlements-xml-file', entitlements] if entitlements.exists() else []), binary], check=True)
    agents = root / 'Library/LaunchAgents'
    agents.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(PROJECT / 'userland/panel-rate/org.erhai.panel-rate.plist', agents / 'org.erhai.panel-rate.plist')
    shutil.copyfile(PROJECT / 'userland/cover/org.erhai.cover.plist', agents / 'org.erhai.cover.plist')
    subprocess.run([sys.executable, PROJECT / 'userland/camera/build.py', work], check=True,
                   env=dict(os.environ, SDK=sdk, CC=cc, LD=ld, SIGNER=signer))
    subprocess.run([sys.executable, PROJECT / 'userland/camera-extension/build.py', work], check=True,
                   env=dict(os.environ, SDK=sdk, CC=cc, LD=ld, SIGNER=signer))
    subprocess.run([sys.executable, PROJECT / 'userland/usb-shell/build.py', work], check=True,
                   env=dict(os.environ, SDK=sdk, CC=cc, LD=ld, SIGNER=signer))
    subprocess.run([sys.executable, PROJECT / 'userland/stylus/build.py', work], check=True,
                   env=dict(os.environ, SDK=sdk, CC=cc, LD=ld, SIGNER=signer))
    subprocess.run([sys.executable, PROJECT / 'userland/osk/build.py', work], check=True,
                   env=dict(os.environ, SDK=sdk, CC=cc, LD=ld, SIGNER=signer))
    subprocess.run([sys.executable, PROJECT / 'userland/thermald/build.py', work], check=True,
                   env=dict(os.environ, SDK=sdk, CC=cc, LD=ld, SIGNER=signer))
    stage_erhaistatus(work, root, signer)
    subprocess.run([sys.executable, PROJECT / 'userland/bt-probe/build.py', work], check=True,
                   env=dict(os.environ, SDK=sdk, CC=cc, LD=ld, SIGNER=signer))
    subprocess.run([sys.executable, PROJECT / 'userland/video-service/build.py', work], check=True,
                   env=dict(os.environ, SDK=sdk, CC=cc, LD=ld, SIGNER=signer))
    subprocess.run([sys.executable, PROJECT / 'userland/aop-audio-plugin/build.py', work], check=True,
                   env=dict(os.environ, SDK=sdk, CC=cc, LD=ld, SIGNER=signer))
    abi_src = PROJECT / 'userland/abi-probe/erhai-abi-probe.c'
    abi_obj = work / 'erhai-abi-probe.o'
    abi_bin = root / 'usr/local/bin/erhai-abi-probe'
    subprocess.run([cc, '-target', 'arm64e-apple-macos14.0', '-isysroot', sdk, '-std=c11',
                    '-D_DARWIN_C_SOURCE', '-Wall', '-Wextra', '-Werror', '-O2',
                    '-c', abi_src, '-o', abi_obj], check=True)
    subprocess.run([ld, '-arch', 'arm64e', '-platform_version', 'macos', '14.0', '26.1',
                    '-syslibroot', sdk, '-o', abi_bin, abi_obj, '-lSystem'], check=True)
    subprocess.run([signer, 'sign', '--config-file', '/dev/null', '--binary-identifier',
                    'org.erhai.abi-probe', abi_bin], check=True)
    abi_bin.chmod(0o755)
    subprocess.run([sys.executable, PROJECT / 'tools/boot-switch/build.py', work], check=True,
                   env=dict(os.environ, SDK=sdk, CC=cc, LD=ld, SIGNER=signer))


def artifacts(output, inputs, build, development=False):
    work = output / 'utilities'
    work.mkdir(exist_ok=True)
    root = work / 'install'
    stamp = work / '.utilities-version'
    key = version()
    needed = REQUIRED if development else REQUIRED_RELEASE
    if (stamp.is_file() and stamp.read_text() == key and (work / 'install.tar').is_file()
            and all((root / rel).is_file() for rel in needed)):
        return root
    pc = runpy.run_path(str(PROJECT / 'tools/build-support/product_cache.py'))
    cache_root = pc['resolve'](inputs)
    if pc['restore_tree'](cache_root, 'utilities', key,
                          [('install', root), ('install.tar', work / 'install.tar')]) is not None:
        if all((root / rel).is_file() for rel in needed):
            stamp.write_text(key)
            return root
        pc['evict'](cache_root, 'utilities', key)
    shutil.rmtree(root, ignore_errors=True)
    # The container has no network: the pinned release is staged here.
    pin = erhaistatus_pin()
    build['stage_file'](pin, inputs, work / pin['filename'])
    build['graphics_compile'](output, inputs, 'utilities.py', build['container_image'](inputs, output))
    tar_tmp = work / 'install.tar.tmp'
    with tarfile.open(tar_tmp, 'w') as tar:
        for path, mode in install_entries(root):
            path.chmod(mode)
            info = tar.gettarinfo(path, arcname=path.relative_to(root).as_posix())
            info.uid = info.gid = info.mtime = 0
            info.uname, info.gname = 'root', 'wheel'
            with path.open('rb') as stream:
                tar.addfile(info, stream)
    tar_tmp.replace(work / 'install.tar')
    stamp.write_text(key)
    pc['store_tree'](cache_root, 'utilities', key, [('install', root), ('install.tar', work / 'install.tar')])
    return root


def trust(output, base_trustcache, development=False):
    tc = runpy.run_path(str(PROJECT / 'tools/build-support/trustcache.py'))
    names = BINARIES + (DEV_BINARIES if development else ())
    hashes = [tc['cdhash'](output / 'utilities/install' / name) for name in names]
    if any(not h or len(h) != 20 for h in hashes):
        raise ValueError('Missing utility CDHash')
    return tc['trust_bundle'](hashes, base_trustcache, namespace='org.erhai.utilities')


if __name__ == '__main__':
    _container_compile()
