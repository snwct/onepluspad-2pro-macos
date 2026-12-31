#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the board's native driver objects against this build of XNU."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tomllib

PROJECT = Path('/project')
SUPPORT = PROJECT / 'tools/build-support'
WORK = Path.cwd()
INPUTS = Path('/build/driver-inputs')
MACOS_SDK = Path(os.environ.get('MACOS_SDK', '/macos-sdk'))
DRIVERS = PROJECT / 'drivers'
TURNIPMETAL = Path('/turnipmetal')
BOARD = runpy.run_path(str(PROJECT / 'tools/board.py'))
COMMON_INCLUDES = [
    DRIVERS / 'common/include',
    DRIVERS / 'common/irq',
    DRIVERS / 'common/smmu',
    DRIVERS / 'common/scm',
    DRIVERS / 'common/mdt',
    DRIVERS / 'common/fat',
    DRIVERS / 'common/rpmh',
    DRIVERS / 'common/hid',
]
OUTPUT = Path('/build/native-kexts')
INCLUDE = OUTPUT / 'include'
PIN = tomllib.loads((PROJECT / 'pins/kernel-build.lock.toml').read_text())
GLUE = DRIVERS / 'common/kext/NativeKextGlue.cpp'


def run(*args, **kwargs):
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def stage_common_headers():
    INCLUDE.mkdir(parents=True, exist_ok=True)
    for src in (DRIVERS / 'common/smmu/Sm8750SmmuLock.h', DRIVERS / 'common/smmu/DramStage1.h',
                DRIVERS / 'common/log/LogLine.h',
                DRIVERS / 'soc/frametrace/FrameTrace.h', DRIVERS / 'soc/gpu/GpuFrame.h'):
        dst = INCLUDE / src.name
        if not dst.is_file() or dst.read_bytes() != src.read_bytes():
            dst.write_bytes(src.read_bytes())
    wifi_board = INCLUDE / 'ErhaiWifiBoard.h'
    tmp_board = INCLUDE / '.ErhaiWifiBoard.h.tmp'
    run(sys.executable, DRIVERS / 'soc/wifi/board-header.py', BOARD['TOML'], tmp_board)
    if not wifi_board.is_file() or wifi_board.read_bytes() != tmp_board.read_bytes():
        tmp_board.replace(wifi_board)
    else:
        tmp_board.unlink()


def replace_exact(text, old, new, label):
    if text.count(old) != 1:
        raise ValueError(f'Unexpected {label} source (expected 1 match for {old!r})')
    return text.replace(old, new)


def _compile_objects(name, sources, target, includes=(), defines=(),
                     c_recipe='bsd/DEVELOPMENT/bsd_init.o.json'):
    tree = WORK / 'out/x12377/build/xnu/native-obj/DEVELOPMENT_ARM64_BCM2837'
    recipes = {
        suffix: json.JSONDecoder().raw_decode((tree / rel).read_text())[0]
        for suffix, rel in (('.cpp', 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'), ('.c', c_recipe))
    }
    target = Path(target)
    target.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, CCC_OVERRIDE_OPTIONS='+-Wno-error=missing-designated-field-initializers')
    env.pop('SDKROOT', None)
    jobs = max(1, int(os.environ.get('JOBS', '8')))

    def build_one(src):
        source = Path(src).resolve()
        destination = target / (source.stem + '.o')
        record = recipes['.c' if source.suffix == '.c' else '.cpp']
        command, arguments, index = ['/usr/bin/ccache'], record['arguments'], 0
        while index < len(arguments):
            value = arguments[index]
            if value == record['file']:
                command.append(str(source))
            elif value == '-o':
                command += ['-o', str(destination)]
                index += 1
            elif value in ('-MF', '-MJ', '-MT', '-MQ'):
                index += 1
            elif value == '-Xclang' and arguments[index + 1].startswith('-W'):
                index += 1
            elif value not in ('-MD', '-MMD', '-MP', '-g') and not value.startswith('-W'):
                command.append(value)
            index += 1
        for include in (*includes, *COMMON_INCLUDES):
            command += ['-I', str(include)]
        tag_name = re.sub(r'^(Sm8750|Adreno830|Erhai)', '', name) or name
        command += [f'-DSM8750_KEXT_NAME="{tag_name}"']
        for define in defines:
            command += ['-U', define[2:]] if define.startswith('U:') else ['-D', define]
        command += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-c99-designator',
                    '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
                    '-Wframe-larger-than=2048',   # a kernel stack is 16 KiB; Linux's CONFIG_FRAME_WARN on arm64
                    '-Wno-unnecessary-virtual-specifier', '-Wno-missing-designated-field-initializers']
        result = subprocess.run(command, cwd=record['directory'], capture_output=True, text=True, env=env)
        if result.returncode:
            raise SystemExit(result.stdout + result.stderr)
        return str(destination)

    if len(sources) > 1 and jobs > 1:
        with ThreadPoolExecutor(max_workers=min(jobs, len(sources))) as pool:
            objects = list(pool.map(build_one, sources))
    else:
        objects = [build_one(s) for s in sources]
    (target / 'objects.json').write_text(json.dumps(objects, indent=1) + '\n')
    print(f'{name}: {len(objects)} object(s) in {target}')


def compile_driver(name, sources, includes=(), defines=(), descriptor=None, destination=OUTPUT):
    stage_common_headers()
    if MACOS_SDK.is_dir():
        sdk_headers()
    target = destination / name
    shutil.rmtree(target, ignore_errors=True)
    _compile_objects(name, [*sources, GLUE], target, includes=includes, defines=defines)
    objects = target / 'objects.json'
    if name == 'Sm8750Gpu':
        run('python3', SUPPORT / 'coalesce-weak.py', objects, target / 'coalesced')
        objects = target / 'coalesced/objects.json'
    if descriptor is None:
        raise ValueError(f'Missing in-tree descriptor for {name}')
    spec = json.loads(Path(descriptor).read_text())
    if name in ('NativeUfs', 'Sm8750Dwc3'):
        spec.setdefault('libraries', {})['org.erhai.driver.ARMPlatformStandIn'] = '1.0.0'
    spec['objects'] = str(objects)
    (destination / (name + '.json')).write_text(json.dumps(spec, indent=2) + '\n')


def _ensure_link(dst, src):
    if dst.is_symlink() and os.readlink(dst) == str(src):
        return
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    dst.symlink_to(src)


def sdk_headers():
    stage_common_headers()
    sdk = MACOS_SDK
    headers = sdk / 'System/Library/Frameworks/Kernel.framework/Headers'
    (INCLUDE / 'IOKit').mkdir(parents=True, exist_ok=True)
    for group in ('storage', 'graphics', 'hidsystem', 'hid', 'hidevent'):
        _ensure_link(INCLUDE / 'IOKit' / group, headers / 'IOKit' / group)
    _ensure_link(INCLUDE / 'IOKit/network', DRIVERS / 'common/network/include')
    _ensure_link(INCLUDE / 'HIDDriverKit', headers / 'HIDDriverKit')
    _ensure_link(INCLUDE / 'TargetConditionals.h', sdk / 'usr/include/TargetConditionals.h')
    return headers


def display_abi():
    INCLUDE.mkdir(parents=True, exist_ok=True)
    pin = PIN['desktop_collection']
    base = INPUTS / 'desktop_collection.bin'
    base.unlink(missing_ok=True)
    run('python3', SUPPORT / 'decompress-kernelcache.py',
        INPUTS / 'apple' / pin['build'] / pin['member'], base, '--sha256', pin['sha256'])
    header = INCLUDE / 'IOMobileFramebufferABI.h'
    header.unlink(missing_ok=True)
    run('python3', SUPPORT / 'kc/gen-iomfb-abi.py', base, header)


def graphics():
    # The core that owns memory, order and timelines is TurnipMetal's; the Adreno 830 under it is here.
    gpu = DRIVERS / 'soc/gpu'
    a = gpu / 'Sm8750Gpu/adreno830'
    soc = a / 'platform/sm8750'
    pm4 = gpu / 'Sm8750Gpu/kits/AdrenoPM4'
    board = gpu / 'Sm8750Gpu/board'
    core = TURNIPMETAL / 'kernel'
    smmu = core / 'ArmSmmu4K'
    units = 'Ring SmmuContext GmuContext GpuContext GmuMemory Pwrup Firmware FirmwareDefaults Sha256'.split()
    sources = [*sorted(core.glob('*.cpp')), *(a / ('NativeAdreno' + n + '.cpp') for n in units)]
    sources += [a / 'Adreno830Status.cpp']
    sources += [a / ('A830' + n + '.cpp') for n in
                'Smmu GmuFirmware Gmu Votes Hfi Rings Cp Zap Irq Fence SelfTest PowerState Recovery Dcvs'.split()]
    sources += [a / 'Adreno830Start.cpp']
    sources += [soc / ('Sm8750' + n + '.c') for n in 'GpuPower Rpmh SocInfo AossQmp Tsens'.split()]
    sources += [soc / 'Sm8750BandwidthVotes.cpp']
    sources += [DRIVERS / 'common/scm/Sm8750Scm.c']
    sources += [pm4 / 'AdrenoPM4.c', *sorted(smmu.glob('ArmSmmu4K*.c'))]
    sources += [board / n for n in ['Sm8750Gpu.cpp', 'Sm8750GpuBoard.cpp', 'Sm8750GpuPublished.cpp', 'Sm8750GpuRoutes.cpp']]
    compile_driver('Sm8750Gpu', [*sources, gpu / 'VendorFirmware.cpp'],
                   [TURNIPMETAL, core, a, soc, smmu, pm4, board, INCLUDE, gpu, BOARD['DRIVERS'] / 'gpu'],
                   descriptor=gpu / 'Sm8750Gpu.json')


def display_driver():
    display = DRIVERS / 'soc/display'
    adapter = display / 'dpu'
    run(sys.executable, adapter / 'board-header.py', BOARD['TOML'], INCLUDE / 'ErhaiDpuBoard.h')
    dpu = display / 'Sm8750Dpu'
    sources = ['Sm8750Dpu.cpp', 'DpuFlip.cpp', 'DpuSlices.cpp']
    if 'brightness' in BOARD['CONFIG']['display']['panel']:   # the panel's brightness is a DCS command
        sources.append('DpuBacklight.cpp')
    compile_driver('Sm8750Dpu', [dpu / n for n in sources],
                   [INCLUDE, adapter], ['SM8750_DPU_IOSURFACE_CACHE_MODE=1'], descriptor=adapter / 'Sm8750Dpu.json')
    # GopShot.h, the frame capture layout, is the one of userland/gop-shot.
    compile_driver('NativeGopDisplay', [display / 'NativeGopDisplay/NativeGopDisplay.cpp'],
                   [INCLUDE, display, PROJECT / 'userland/gop-shot', TURNIPMETAL],
                   descriptor=display / 'gop/NativeGopDisplay.json')


def storage_driver(persistent=False):
    includes = [INCLUDE, WORK / 'out/x12377/xnu-m/osfmk']
    defines = ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1']
    if persistent:
        defines.append('NATIVE_UFS_DATA_WRITES=1')
    # The driver publishes no block device of its own (the system disk is NativeRamBlock's), so upstream's link
    # descriptor, with its IOBlockStorageDevice subclass check, does not describe it.
    compile_driver('NativeUfs', [DRIVERS / 'soc/ufs/NativeUfs.cpp'], includes, defines,
                   descriptor=DRIVERS / 'soc/ufs/NativeUfs.json',
                   destination=Path('/build/persistent-kexts') if persistent else OUTPUT)


def usb_host():
    host = DRIVERS / 'soc/usb/host'
    power = DRIVERS / 'soc/power'
    run(sys.executable, host / 'board-header.py', BOARD['TOML'], INCLUDE / 'ErhaiUsbHostBoard.h')
    compile_driver('Sm8750UsbHost', [host / 'Sm8750UsbHost' / n for n in ('Sm8750UsbHost.cpp', 'Usbss.cpp')],
                   [host / 'Sm8750UsbHost', DRIVERS / 'soc/usb/Sm8750Dwc3', power / 'Sm8750Power', INCLUDE,
                    DRIVERS / 'common/tlmm', DRIVERS / 'common/usbss'],
                   descriptor=host / 'Sm8750UsbHost.json')
    abi = host / 'tooling/k27/xhci-abi.py'
    base = INPUTS / 'desktop_collection.bin'
    out = OUTPUT / 'Sm8750XhciHost'
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(exist_ok=True)
    obj = out / 'Sm8750XhciHost.o'
    thunks = out / 'xhci-thunks.o'
    run(sys.executable, abi, 'check-kc', base)
    run(sys.executable, abi, 'header', '--out', out)
    _compile_objects('Sm8750XhciHost', [host / 'Sm8750XhciHost/Sm8750XhciHost.cpp'], out, includes=[out])
    run(sys.executable, abi, 'thunks', obj, '--out', out)
    run('/usr/bin/ccache', '/usr/lib/llvm-21/bin/clang', '-target', 'arm64e-apple-ios', '-c',
        out / 'xhci-thunks.S', '-o', thunks)
    run(sys.executable, abi, 'check-object', obj, '--thunks', thunks)
    run(sys.executable, abi, 'check-imports', base, '--objects', obj, thunks, '--descriptor', host / 'Sm8750XhciHost.json')
    (out / 'objects.json').write_text(json.dumps([str(obj), str(thunks)]))
    spec = json.loads((host / 'Sm8750XhciHost.json').read_text())
    spec['objects'] = str(out / 'objects.json')
    (OUTPUT / 'Sm8750XhciHost.json').write_text(json.dumps(spec, indent=2))
    shutil.copyfile(host / 'Sm8750UsbHostStackA2.json', OUTPUT / 'Sm8750UsbHostStackA2.json')


def usb_driver():
    config = BOARD['CONFIG']['usb']
    (INCLUDE / 'ErhaiUsbRepeater.inc').write_text(''.join(
        f'{{0x{reg:02x}, 0x{value:02x}}},\n' for reg, value in config['repeater']['tuning']))
    name, mac = config['gadget']['name'], bytes.fromhex(config['gadget']['mac'].replace(':', ''))
    if len(mac) != 5:
        raise ValueError('[usb.gadget] mac is the first five bytes')
    headers = MACOS_SDK / 'System/Library/Frameworks/Kernel.framework/Headers'
    usb = DRIVERS / 'soc/usb'
    compile_driver('Sm8750Dwc3', [usb / 'Sm8750Dwc3/Sm8750Dwc3.cpp', usb / 'Sm8750Dwc3/Sm8750UsbNet.cpp'],
                   [usb / 'Sm8750Dwc3', DRIVERS / 'soc/bluetooth', INCLUDE, headers],
                   ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', f'ERHAI_USB_NAME="{name}"', f'ERHAI_USB_SERIAL="{name.upper()}DBG"',
                    f'ERHAI_USB_MAC={",".join(map(hex, mac))}'], descriptor=usb / 'Sm8750Dwc3.json')

    usb_host()


def input_driver():
    board = BOARD['CONFIG']['input']
    (INCLUDE / 'ErhaiInputBoard.h').write_text(
        '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
        '#pragma once\n'
        f'#define ERHAI_INPUT_PON_PPID {board["pon_ppid"]:#x}u\n'
        f'#define ERHAI_INPUT_PON_POWER_BIT {board["pon_power_bit"]:#x}u\n'
        f'#define ERHAI_INPUT_PON_VOL_UP_BIT {board["pon_vol_up_bit"]:#x}u\n'
        f'#define ERHAI_INPUT_PON_VOL_DOWN_BIT {board["pon_vol_down_bit"]:#x}u\n'
        f'#define ERHAI_INPUT_GPIO_PPID {board["gpio_ppid"]:#x}u\n'
        f'#define ERHAI_INPUT_GPIO_VOL_DOWN_BIT {board["gpio_vol_down_bit"]:#x}u\n'
        f'#define ERHAI_INPUT_GPIO_VOL_UP_BIT {board["gpio_vol_up_bit"]:#x}u\n'
        f'#define ERHAI_INPUT_NEAR_VOLUME_BIT {board["near_volume_bit"]:#x}u\n')
    tree = DRIVERS / 'soc/input'
    inp = tree / 'ErhaiButtons'
    compile_driver('ErhaiButtons', [inp / 'ErhaiButtons.cpp'], [inp, INCLUDE],
                   ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', 'ERHAI_INPUT_BOARD=1'],
                   descriptor=tree / 'ErhaiButtons.json')


def platform_standin():
    plat = DRIVERS / 'common/platform'
    compile_driver('ARMPlatformStandIn', [plat / 'ARMPlatformStandIn.cpp',
                   plat / 'UsbCableKeys.cpp',
                   plat / 'UsbHostStandIn.cpp',
                   DRIVERS / 'common/smmu/Sm8750SmmuLock.cpp',
                   plat / 'SepManagerStandIn.cpp',
                   plat / 'KeyStoreStandIn.cpp',
                   plat / 'DiagnosticDataReadOnly.cpp',
                   plat / 'WifiModuleVendor.cpp'],
                   descriptor=plat / 'ARMPlatformStandIn.json')


def policy_driver():
    policy = DRIVERS / 'common/policy/Sm8750Policy'
    compile_driver('Sm8750Policy', [policy / 'Sm8750Policy.cpp'], [policy, INCLUDE],
                   ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
                   descriptor=DRIVERS / 'common/policy/Sm8750Policy.json')


def bluetooth_driver():
    bt = DRIVERS / 'soc/bluetooth'
    work = Path('/build/bluetooth')
    work.mkdir(parents=True, exist_ok=True)
    board_header = work / 'ErhaiWifiBoard.h'
    run(sys.executable, DRIVERS / 'soc/wifi/board-header.py', BOARD['TOML'], board_header)
    includes = [work, bt, DRIVERS / 'soc/power/Sm8750Power', INCLUDE]
    sources = [bt / 'Sm8750Bluetooth.cpp', bt / 'BtFirmware.c', bt / 'QbtTty.c',
               DRIVERS / 'common/fat/FatVolume.c']
    compile_driver('Sm8750Bluetooth', sources, includes, ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
                   descriptor=bt / 'Sm8750Bluetooth.json')


def video_driver():
    video = DRIVERS / 'soc/video'
    stage_common_headers()
    run(sys.executable, video / 'video-pin.py', BOARD['TOML'],
        BOARD['PINS'] / 'vendor-firmware.lock.toml', INCLUDE / 'ErhaiVideoBoard.h')
    sources = [video / name for name in ('Sm8750Video.cpp',
               'vt/Sm8750VideoVTParavirt.cpp', 'vt/Sm8750VideoVTHost.cpp',
               'vt/Sm8750VideoVTEncHost.cpp')]
    sources += [DRIVERS / 'common/mdt/QcomMdt.c', DRIVERS / 'common/scm/Sm8750Scm.c']
    compile_driver('Sm8750Video', sources, [video, video / 'vt', INCLUDE],
                   ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'], descriptor=video / 'Sm8750Video.json')


def sensors_driver():
    sdk_headers()
    folder = DRIVERS / 'soc/sensors'
    sensors, auto = folder / 'Sm8750Sensors', folder / 'Sm8750Rotate'
    run(sys.executable, folder / 'board-header.py', BOARD['TOML'], INCLUDE / 'ErhaiSensorsBoard.h')
    sources = [sensors / 'Sm8750Sensors.cpp', *sorted(sensors.glob('*.c')), auto / 'AutoStream.c',
               DRIVERS / 'common/fat/FatVolume.c']
    compile_driver('Sm8750Sensors', sources, [sensors, auto, INCLUDE],
                   ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'], descriptor=folder / 'Sm8750Sensors.json')


def extra_driver(name):
    if name in ('torch', 'virt', 'dp', 'npu'):
        run(sys.executable, DRIVERS / 'soc' / name / 'compile.py')
        return
    camera = DRIVERS / 'soc/camera'
    stage_common_headers()
    run(sys.executable, camera / 'board-header.py', BOARD['TOML'], INCLUDE / 'ErhaiCameraBoard.h')
    compile_driver('Sm8750Camera', [camera / 'Sm8750Camera.cpp'], [camera, BOARD['DRIVERS'] / 'camera', INCLUDE],
                   ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'], descriptor=camera / 'Sm8750Camera.json')


def thermal_driver():
    thermal = DRIVERS / 'soc/thermal'
    stage_common_headers()
    run(sys.executable, thermal / 'board-header.py', BOARD['TOML'], INCLUDE / 'ErhaiThermalConnectors.h')
    compile_driver('Sm8750Thermal', [thermal / 'Sm8750Thermal.cpp'], [INCLUDE],
                   ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'], descriptor=thermal / 'Sm8750Thermal.json')


def software_aes():
    crypto = DRIVERS / 'common/crypto'
    compile_driver('SoftwareAES', [crypto / 'NativeAES.cpp'], [crypto], defines=['NATIVE_AES_DARWIN26=1'],
                   descriptor=crypto / 'SoftwareAES.json')


def storage_group(persistent=False):
    platform_standin()
    storage_driver(persistent=persistent)
    compile_driver('NativeRamBlock', [DRIVERS / 'common/ramblock/NativeRamBlock.cpp'],
                   [INCLUDE, WORK / 'out/x12377/xnu-m/osfmk'], ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
                   descriptor=DRIVERS / 'common/ramblock/NativeRamBlock.json')
    # drivers/common, like the storage drivers: the same stamp (tools/build storage_version) covers it.
    software_aes()
    run(sys.executable, DRIVERS / 'common/boot-mailbox/compile.py')


def run_group(name):
    if name == 'storage-ro':
        storage_group(persistent=False)
    elif name == 'storage-rw':
        storage_group(persistent=True)
    elif name == 'display':
        display_driver()
    elif name == 'input':
        input_driver()
    elif name == 'usb':
        usb_driver()
    elif name == 'gpu':
        graphics()
    elif name == 'thermal':
        thermal_driver()
    elif name == 'policy':
        policy_driver()
    elif name == 'video':
        video_driver()
    elif name == 'sensors':
        sensors_driver()
    elif name == 'bluetooth':
        bluetooth_driver()
    elif name in ('torch', 'virt', 'dp', 'npu', 'camera'):
        extra_driver(name)
    else:
        raise ValueError(f'Unknown driver group: {name}')


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == '--groups':
        sdk_headers()
        for group in sys.argv[2].split(','):
            if group:
                run_group(group)
    elif sys.argv[1:] == ['--prepare-only']:
        if MACOS_SDK.is_dir():
            sdk_headers()
        display_abi()
    else:
        sys.exit('Usage: drivers.py --prepare-only | --groups GROUP[,GROUP...]')
