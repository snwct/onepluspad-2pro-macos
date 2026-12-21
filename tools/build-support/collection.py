#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Link the board's native objects in provider order and verify the resulting fileset."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import runpy
import struct
import subprocess
import sys
import tempfile
import tomllib

SUPPORT = Path(__file__).resolve().parent
REPO = SUPPORT.parents[1]
KC_DIR = SUPPORT / 'kc'
KEEP = REPO / 'kernel/config/desktop-kc-keep.txt'
XHCI_ABI = REPO / 'drivers/soc/usb/host/tooling/k27/xhci-abi.py'
# The driver build runs in a container that mounts the build directory here and records its object paths under it.
CONTAINER_BUILD = Path('/build')
MODULES = ('ARMPlatformStandIn', 'NativeUfs', 'NativeRamBlock', 'NativeGopDisplay',
           'SoftwareAES', 'ErhaiBootMailbox', 'Sm8750Gpu', 'Sm8750Video', 'Sm8750Dpu', 'ErhaiButtons',
           'Sm8750Thermal', 'ErhaiTouch', 'Sm8750Policy', 'Sm8750Dwc3', 'Sm8750Wifi', 'Sm8750WifiEthernet', 'Sm8750AirLink',
           'Sm8750Bluetooth', 'ErhaiAdsp', 'ErhaiNpu', 'ErhaiAudio', 'ErhaiAudioOutput', 'ErhaiPower', 'ErhaiPump', 'ErhaiPenCharger',
           'ErhaiBacklight',
           'ErhaiKeyboard', 'Sm8750Sensors', 'Sm8750UsbHost', 'Sm8750UsbHostStackA2', 'Sm8750XhciHost', 'Sm8750Torch',
           'Sm8750Dp', 'Sm8750Camera')


TOPCASE = 'com.apple.driver.AppleTopCaseDriverV2'
MT_DRIVER = 'com.apple.driver.AppleTopCaseHIDEventDriver'
MT_RULE = 'Magic Trackpad USB macOS Event Driver - TopCase - 613'
COVER_RULE = 'Erhai cover multitouch'

SANDBOX = 'com.apple.security.sandbox'
SANDBOX_SYSCTLBYNAME = '_k27_sandbox_sysctlbyname'

CODE = '__TEXT_EXEC'
# A moved code segment keeps its offset in the collection's 16 KiB page, so the low 12 bits that
# ADD and LDR add to an ADRP page stay valid.
PAGE = 0x4000


def _defined_kernel_symbols(kc, names):
    old = kc.macho('com.apple.kernel')
    return {value for name, kind, sect, desc, value in kc.symbols(old)
            if name in names and (kind & 0x0e) == 0x0e and not (kind & 0xe0)}


def _bundle_ranges(kc, bundle):
    return [(s['va'], s['va'] + s['size']) for s in kc.macho(bundle)['segments']
            if s['size'] and s['name'] != '__LINKEDIT']


def _in_ranges(va, ranges):
    return any(low <= va < high for low, high in ranges)


def sandbox_sysctlbyname_slot(kc):
    """Locate com.apple.security.sandbox's sole chained pointer to _sysctlbyname."""
    targets = _defined_kernel_symbols(kc, {'_sysctlbyname', '_kernel_sysctlbyname'})
    if not targets:
        raise ValueError('com.apple.kernel does not define _sysctlbyname')
    sandbox = _bundle_ranges(kc, SANDBOX)
    sites = [site for site, value, target, *_ in kc.chained_sites()
             if target in targets and _in_ranges(site, sandbox)]
    if len(sites) != 1:
        raise ValueError(f'{SANDBOX} has {len(sites)} pointers to _sysctlbyname, expected one')
    print(f'Sandbox _sysctlbyname slot {sites[0]:#x} -> {SANDBOX_SYSCTLBYNAME}')
    return sites[0]


def extra_rebinds(path, fileset_kc):
    kc = fileset_kc.Kernelcache(Path(path).read_bytes())
    return [(sandbox_sysctlbyname_slot(kc), SANDBOX_SYSCTLBYNAME)]


def cover_personality(entries):
    # Inherit parser and preference defaults from the pinned donor at build time.
    # Only the UART cover has a mechanical switch without force or an actuator.
    entry = next(e for e in entries if e['CFBundleIdentifier'] == TOPCASE)
    rules = entry['IOKitPersonalities']
    stock = rules[MT_RULE]
    rules[COVER_RULE] = dict(stock,
        IOParentMatch={'IOProviderClass': 'ErhaiCoverHID'},
        IOProbeScore=stock.get('IOProbeScore', 0) + 1,
        DefaultMultitouchProperties=dict(stock['DefaultMultitouchProperties'],
                                         ForceSupported=False, ActuationSupported=False))


def check_trackpad(bundles, executables):
    by_id = {b['CFBundleIdentifier']: b for b in bundles}
    rules = by_id[TOPCASE]['IOKitPersonalities']
    for name in (MT_RULE, COVER_RULE):
        rule = rules[name]
        if (rule['CFBundleIdentifier'] != MT_DRIVER or MT_DRIVER not in executables
                or rule['IOClass'] != 'AppleMultitouchTrackpadHIDEventDriver'
                or rule['IOProviderClass'] != 'IOHIDInterface' or rule['VendorID'] != 0x05ac
                # The pinned 613 rule omits Transport. If specified it must
                # accept ErhaiCoverHID::newTransportString's USB profile.
                or rule.get('Transport', 'USB') != 'USB'
                or 613 not in rule['ProductIDArray']
                or {'DeviceUsage': 2, 'DeviceUsagePage': 1} not in rule['DeviceUsagePairs']):
            raise ValueError(f'Invalid trackpad binding: {name}')
    stock = rules[MT_RULE]
    stock_defaults = stock['DefaultMultitouchProperties']
    if ('IOParentMatch' in stock or stock_defaults.get('ForceSupported') is not True
            or stock_defaults.get('ActuationSupported') is not True):
        raise ValueError('Modified stock 613 trackpad capabilities')
    cover = rules[COVER_RULE]
    defaults = cover['DefaultMultitouchProperties']
    if (cover['IOParentMatch'] != {'IOProviderClass': 'ErhaiCoverHID'}
            or cover['IOProbeScore'] <= rules[MT_RULE].get('IOProbeScore', 0)
            or defaults['ForceSupported'] is not False or defaults['ActuationSupported'] is not False):
        raise ValueError('Invalid cover-specific trackpad capabilities')
    print(f'{MT_RULE} and {COVER_RULE} backed by {MT_DRIVER} fileset entry')


def readback(path, expected, codeless):
    sys.path.insert(0, str(KC_DIR))
    from fileset_kc import Kernelcache
    collection = Kernelcache(path.read_bytes())
    info = next(s for s in collection.segments if s['name'] == '__PRELINK_INFO')['sections'][0]
    start = info['fileoff']
    plist = plistlib.loads(collection.data[start:start + info['size']].rstrip(b'\0'))
    bundles = plist['_PrelinkInfoDictionary']
    check_trackpad(bundles, collection.entries)
    names = {b['CFBundleIdentifier'] for b in bundles}
    for b in bundles:
        missing = set(b.get('OSBundleLibraries', {})) - names
        if missing:
            raise ValueError(f'{b["CFBundleIdentifier"]}: missing libraries {missing}')
    if (set(KEEP.read_text().split()) | codeless) - names or expected - set(collection.entries):
        raise ValueError('Requested bundle missing from the kernel collection')
    segments = sorted((s['va'], s['va'] + s['size'], bundle, s['name']) for bundle in collection.entries
                      for s in collection.macho(bundle)['segments'] if s['size'] and s['name'] != '__LINKEDIT')
    for left, right in zip(segments, segments[1:]):
        if left[1] > right[0]:
            raise ValueError(f'Overlapping segments {left} and {right}')
    print(f'{len(collection.entries)} entries and {len(segments)} private segments; all requested bundles present')


def load_copyrights(specs, driver_root):
    # Local descriptors own bundle attribution, including imported drivers whose
    # code and link descriptors come from upstream. The upstream paths of a tree
    # imported with an ORIGIN.toml hold upstream's descriptors, not local ones.
    upstream = [origin.parent / path.removeprefix('package/') for origin in driver_root.rglob('ORIGIN.toml')
                for path in tomllib.loads(origin.read_text())['paths']]
    metadata = {}
    for path in driver_root.rglob('*.json'):
        if any(path.is_relative_to(directory) for directory in upstream):
            continue
        descriptor = json.loads(path.read_text())
        if 'bundle' in descriptor:
            metadata[descriptor['bundle']] = descriptor
    copyrights = {}
    for path in specs:
        identifier = json.loads(path.read_text())['bundle']
        try:
            authors = metadata[identifier]['copyright']
        except KeyError:
            raise ValueError(f'{identifier}: missing copyright in local driver descriptor') from None
        if not isinstance(authors, str):
            raise ValueError(f'{identifier}: copyright must be a string')
        copyrights[identifier] = {'copyright': authors}
    return copyrights


def verify_bluetooth_stack(path, bluetooth, standin):
    """Verify the linked Bluetooth family, singleton gating, and inert hardware personalities."""
    sys.path.insert(0, str(KC_DIR))
    from fileset_kc import Kernelcache
    collection = Kernelcache(path.read_bytes())
    info = next(s for s in collection.segments if s['name'] == '__PRELINK_INFO')['sections'][0]
    start = info['fileoff']
    entries = {row['CFBundleIdentifier']: row for row in plistlib.loads(collection.data[start:start + info['size']].rstrip(b'\0'))['_PrelinkInfoDictionary']}
    executables = set(collection.entries)
    problems = []
    for bundle_id, entry in entries.items():
        absent = sorted(set(entry.get('OSBundleLibraries', {})) - set(entries))
        if absent:
            problems.append(f'{bundle_id}: unresolved library metadata {", ".join(absent)}')
    usb_profile = any(b in entries for b in ('org.erhai.driver.Sm8750UsbHostStack', 'org.erhai.driver.Sm8750UsbHostStackA2'))
    if standin['bundle'] not in executables:
        problems.append('native platform stand-in executable absent')
    for bundle_id in standin.get('stands_in_for', ()):
        if bundle_id in entries:
            problems.append(f'{bundle_id}: Apple-only hardware implementation was retained')
    for bundle_id, patches in bluetooth['patch_personalities'].items():
        if usb_profile and bundle_id != 'com.apple.iokit.IOBluetoothFamily':
            continue
        entry = entries.get(bundle_id)
        if entry is None:
            problems.append(f'{bundle_id}: absent from collection')
            continue
        personalities = entry.get('IOKitPersonalities', {})
        for name, props in personalities.items():
            if bundle_id == 'com.apple.iokit.IOBluetoothFamily' and name == 'IOBluetoothHCIController':
                if props.get('IOProviderClass') != 'IOResources' or props.get('IOResourceMatch') != 'Sm8750BluetoothStack':
                    problems.append('Bluetooth singleton is not gated on Sm8750BluetoothStack')
            elif props.get('IOProviderClass') != 'Sm8750BluetoothUnusedHardware':
                problems.append(f'{bundle_id}/{name}: hardware personality remains active')
        if set(personalities) != set(patches):
            problems.append(f'{bundle_id}: personality set differs from reviewed dependency closure')
    if 'com.apple.iokit.IOBluetoothFamily' not in executables:
        problems.append('BluetoothFamily executable absent (a fake personality is insufficient)')
    if problems:
        raise ValueError('\n'.join(problems))
    print('Bluetooth stack: real Family retained, singleton gated, imported hardware personalities inert')


def _signed(value, bits):
    return value - (1 << bits) if value >> (bits - 1) else value


def pc_relative(word, pc):
    """(target, is_page) of an A64 instruction's PC-relative operand; an ADRP's target is its 4 KiB page."""
    if word & 0x7c000000 == 0x14000000:                                       # B, BL
        return pc + 4 * _signed(word & 0x3ffffff, 26), False
    if word & 0xff000000 == 0x54000000 or word & 0x7e000000 == 0x34000000 or word & 0x3b000000 == 0x18000000:
        return pc + 4 * _signed(word >> 5 & 0x7ffff, 19), False               # B.cond, CBZ/CBNZ, LDR (literal)
    if word & 0x7e000000 == 0x36000000:                                       # TBZ, TBNZ
        return pc + 4 * _signed(word >> 5 & 0x3fff, 14), False
    if word & 0x1f000000 == 0x10000000:                                       # ADR, ADRP
        offset = _signed((word >> 5 & 0x7ffff) << 2 | word >> 29 & 3, 21)
        return ((pc & ~0xfff) + (offset << 12), True) if word >> 31 else (pc + offset, False)
    return None


def move_code(words, old, new, own):
    """The instruction WORDS of a kext's code at OLD, rewritten for NEW (a whole number of 4 KiB pages away).

    A kext of the collection reaches everything outside its own segments through chained pointers (its stubs
    load its GOT) and its other segments OWN ((start, end) pairs) through ADRP: those ADRPs follow the move.
    Any other operand that leaves the code means the kext cannot be moved this way."""
    end = old + 4 * len(words)
    out = list(words)
    for index, word in enumerate(words):
        pc = old + 4 * index
        found = pc_relative(word, pc)
        if found is None:
            continue
        target, page = found
        if (old & ~0xfff if page else old) <= target < end:
            continue
        if not page or not any(start & ~0xfff <= target < stop for start, stop in own):
            raise ValueError(f'the instruction at {pc:#x} reaches {target:#x}, outside its kext')
        offset = (target - ((new + 4 * index) & ~0xfff)) >> 12
        out[index] = word & 0x9f00001f | (offset & 3) << 29 | (offset >> 2 & 0x7ffff) << 5
    return out


def choose_places(moves, region, taken):
    """New starts for MOVES ({name: (start, size)}) inside REGION ((start, end)) and outside TAKEN ((start, end)
    pairs), largest first, each in the smallest gap that holds it at its offset in the page (as kc-build places
    the native kexts)."""
    taken = sorted(taken)
    places = {}
    for name, (start, size) in sorted(moves.items(), key=lambda item: (-item[1][1], item[0])):
        best, cursor = None, region[0]
        for low, high in taken + [(region[1], region[1])]:
            at, end = cursor + (start - cursor) % PAGE, min(low, region[1])
            if at + size <= end and (best is None or end - at < best[0]):
                best = (end - at, at)
            cursor = max(cursor, high)
        if best is None:
            raise ValueError(f'{name}: no gap of {size:#x} bytes for its code')
        places[name] = best[1]
        taken = sorted(taken + [(best[1], best[1] + size)])
    return places


def shift_function_starts(blob, delta):
    """LC_FUNCTION_STARTS data (ULEB128 offsets, the first from the __TEXT segment) with every function DELTA
    bytes away: a kext's functions all lie in its one code segment."""
    values, value, shift = [], 0, 0
    for byte in blob:
        value |= (byte & 0x7f) << shift
        shift += 7
        if not byte & 0x80:
            if not value:
                break
            values.append(value)
            value = shift = 0
    values[0] += delta
    out = bytearray()
    for value in values:
        while value >> 7:
            out.append(value & 0x7f | 0x80)
            value >>= 7
        out.append(value)
    if len(out) >= len(blob):
        raise ValueError('function starts outgrow their space')
    return bytes(out) + bytes(len(blob) - len(out))


def kc_build_module():
    """Load the in-tree kc-build.py module without running main()."""
    sys.path.insert(0, str(KC_DIR))
    spec = importlib.util.spec_from_file_location('kc_build', KC_DIR / 'kc-build.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.__dict__


def evict(path, kernel_path, keep, descriptors):
    """Move the code of the kept kexts that the kernel's segments overlap into space this collection drops.

    kc-build keeps each kept kext at the donor's addresses and copies the kernel over Apple's, where ours is
    larger (its __TEXT_EXEC reaches down into the code of the kexts before Apple's). Those kexts move in the
    donor itself, so that kc27-layout and kc-build see them at their new place: their code is rewritten by
    move_code, and their chained pointers' targets, load command, symbols and function starts follow."""
    build = kc_build_module()
    data = bytearray(path.read_bytes())
    kc = build['fileset_kc'].Kernelcache(bytes(data))
    section = next(s for s in kc.segments if s['name'] == '__PRELINK_INFO')['sections'][0]
    info = plistlib.loads(kc.data[section['fileoff']:section['fileoff'] + section['size']].split(b'\0')[0])
    info = info['_PrelinkInfoDictionary']
    libraries = {e['CFBundleIdentifier']: e.get('OSBundleLibraries', {}) for e in info}
    # The kexts kc-build keeps, by its own rule.
    stand_ins = {name for spec in descriptors if 'objects' in spec for name in spec.get('stands_in_for', [])}
    roots = list(keep) + [library for spec in descriptors for library in spec['libraries']]
    kept = build['dependency_closure'](info, roots, stand_ins) & set(kc.entries)
    held = kept | (stand_ins & set(kc.entries)) | {'com.apple.kernel'}
    kernel = build['Macho'](kernel_path.read_bytes())
    span = [(kc.base + s['va'] - build['NEW_BASE'], kc.base + s['va'] - build['NEW_BASE'] + s['size'], s['name'])
            for s in kernel.segments if s['size'] and s['name'] != '__LINKEDIT']
    segments = {name: [s for s in kc.macho(name)['segments'] if s['size'] and s['name'] != '__LINKEDIT']
                for name in kc.entries}
    moves = {}
    for name in sorted(kept):
        for segment in segments[name]:
            hits = [n for low, high, n in span if low < segment['va'] + segment['size'] and segment['va'] < high]
            if hits and segment['name'] != CODE:
                raise ValueError(f'{name}: the kernel\'s {hits[0]} overlaps its {segment["name"]}, which cannot move')
            if hits:
                moves[name] = segment
    if not moves:
        return

    def words(segment):
        return struct.unpack_from(f'<{segment["size"] // 4}I', kc.data, segment['va'] - kc.base)

    def own(name, code):
        return [(s['va'], s['va'] + s['size']) for s in segments[name] if s is not code]

    region = next(s for s in kc.segments if s['name'] == CODE)
    taken = [(low, high) for low, high, _ in span] + [(s['va'], s['va'] + s['size']) for name in held for s in segments[name]]
    places = choose_places({name: (s['va'], s['size']) for name, s in moves.items()},
                           (region['va'], region['va'] + region['size']), taken)
    moved = {}
    for name, code in moves.items():
        moved[name] = move_code(words(code), code['va'], places[name], own(name, code))
        # Only the kexts that list it as a library can reference it; they must do so through chained pointers.
        for user in sorted(n for n in kept if name in libraries[n]):
            user_code = next(s for s in segments[user] if s['name'] == CODE)
            move_code(words(user_code), user_code['va'], user_code['va'], own(user, user_code))
    # Dropped kexts give up the code they had where the moved code goes, so that kc-build does not clear it.
    for other in sorted(set(kc.entries) - held):
        for s in segments[other]:
            if s['name'] == CODE and any(new < s['va'] + s['size'] and s['va'] < new + moves[name]['size']
                                         for name, new in places.items()):
                data[s['va'] - kc.base:s['va'] - kc.base + s['size']] = bytes(s['size'])
                struct.pack_into('<Q', data, s['command_offset'] + 32, 0)
                struct.pack_into('<Q', data, s['command_offset'] + 48, 0)
    for code in moves.values():
        data[code['va'] - kc.base:code['va'] - kc.base + code['size']] = bytes(code['size'])
    sites = list(kc.chained_sites())
    for name, code in sorted(moves.items()):
        old, size, new = code['va'], code['size'], places[name]
        struct.pack_into(f'<{size // 4}I', data, new - kc.base, *moved[name])
        for site, value, target, *_ in sites:
            if old <= site < old + size:
                raise ValueError(f'{name}: chained pointer at {site:#x} in its code')
            if old <= target < old + size:
                struct.pack_into('<Q', data, site - kc.base, value & ~0x3fffffff | target - old + new - kc.base)
        struct.pack_into('<QQQ', data, code['command_offset'] + 24, new, size, new - kc.base)
        for sect in code['sections']:
            struct.pack_into('<QQI', data, sect['command_offset'] + 32, sect['va'] - old + new, sect['size'],
                             sect['va'] - old + new - kc.base)
        symoff, count, _, _ = kc.macho(name)['symtab']
        for entry in range(symoff, symoff + 16 * count, 16):
            kind, value = data[entry + 4], struct.unpack_from('<Q', data, entry + 8)[0]
            if kind & 0x0e == 0x0e and not kind & 0xe0 and old <= value < old + size:
                struct.pack_into('<Q', data, entry + 8, value - old + new)
        at = kc.entries[name]['fileoff']
        command = at + 32
        for _ in range(struct.unpack_from('<I', data, at + 16)[0]):
            kind, length = struct.unpack_from('<II', data, command)
            if kind == 0x26:  # LC_FUNCTION_STARTS
                offset, length_ = struct.unpack_from('<II', data, command + 8)
                data[offset:offset + length_] = shift_function_starts(bytes(data[offset:offset + length_]), new - old)
            command += length
        print(f'{name}: code {old:#x}-{old + size:#x} moved to {new:#x}, out of the kernel\'s')
    path.write_bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path, help='the build directory holding the kernel, the objects and the Apple collection')
    parser.add_argument('--persistent-data', action='store_true')
    args = parser.parse_args()
    build = args.build.resolve()
    persistent = args.persistent_data
    suffix = '-persistent' if persistent else ''
    target = build / f'kernelcollection{suffix}.bin'
    objects = build / 'native-kexts'
    keep = KEEP.read_text().split()
    specs = [(build / 'persistent-kexts' if persistent and name == 'NativeUfs' else objects) /
             (name + '.json') for name in MODULES]
    copyrights = load_copyrights(specs, REPO / 'drivers')
    kernel = build / 'builder/out/k27/kernel.macho'
    base = build / 'driver-inputs/desktop_collection.bin'
    local = lambda path: build / Path(path).relative_to(CONTAINER_BUILD)  # noqa: E731
    with tempfile.TemporaryDirectory(dir=build) as temp:
        staging = Path(temp)
        routed = staging / 'desktop_collection.ir0.bin'
        subprocess.run([sys.executable, XHCI_ABI, 'route-ir0', base, routed], check=True)
        normalized = staging / 'desktop_collection.normalized.bin'
        subprocess.run([sys.executable, SUPPORT / 'normalize-bluetooth-codeless.py', routed, normalized], check=True)
        # The USB profile gates these two IOResources personalities itself.
        index = MODULES.index('Sm8750Bluetooth')
        bluetooth = json.loads(specs[index].read_text())
        del bluetooth['patch_personalities']['com.apple.iokit.IOUSBHostFamily']
        specs[index] = staging / 'Sm8750Bluetooth.json'
        specs[index].write_text(json.dumps(bluetooth))
        # Stamp every locally linked descriptor, including codeless bundles.
        identity = runpy.run_path(str(REPO / 'tools/project_identity.py'))
        descriptors = [json.loads(path.read_text()) for path in specs]
        identifiers = {spec['bundle'] for spec in descriptors}
        for index, spec in enumerate(descriptors):
            spec['copyright'] = copyrights[spec['bundle']]['copyright']
            spec['version'] = identity['version']()
            for dependency in spec.get('libraries', {}):
                if dependency in identifiers:
                    spec['libraries'][dependency] = identity['version']()
            if 'objects' in spec:
                listing = staging / (spec['name'] + '.objects.json')
                listing.write_text(json.dumps([str(local(path)) for path in json.loads(local(spec['objects']).read_text())]))
                spec['objects'] = str(listing)
            specs[index] = staging / (spec['name'] + '.json')
            specs[index].write_text(json.dumps(spec))
        evict(normalized, kernel, keep, descriptors)
        copyrights_file = staging / 'copyrights.json'
        copyrights_file.write_text(json.dumps(copyrights))
        layout = staging / 'segments.json'
        subprocess.run([sys.executable, KC_DIR / 'kc27-layout.py', normalized, kernel,
                        '--keep-file', KEEP, '--natives', objects], check=True)
        # The layout checker estimates headroom using the current kernel's size.
        # Link the collection at the addresses actually used to link the Mach-O.
        segments = tomllib.loads((REPO / 'pins/kernel-build.lock.toml').read_text())['mac17j_segments']
        layout.write_text(json.dumps(dict(DATA_CONST_START=segments['__DATA_CONST'], DATA_START=segments['__KLDDATA'])))
        candidate = staging / 'collection.bin'
        env = dict(os.environ, KC_NATIVE_PLACEMENT='best-fit', KC_SEGADDRS_JSON=str(layout))
        command = [sys.executable, KC_DIR / 'kc-build273.py', normalized, kernel, candidate,
                   '--copyrights', copyrights_file, '--keep', *keep, '--native', *specs]
        log = build / f'collection{suffix}.log'
        with log.open('w') as report:
            subprocess.run(command, env=env, check=True, stdout=report, stderr=subprocess.STDOUT)
        for line in log.read_text().splitlines():
            if 'problem slots' in line and not line.endswith(': 0 problem slots'):
                raise ValueError(line)
        compacted = staging / 'collection.compact.bin'
        subprocess.run([sys.executable, SUPPORT / 'compact-kc-linkedit.py', candidate, compacted], check=True)
        compacted.replace(candidate)
        verify_bluetooth_stack(candidate, bluetooth, json.loads((OBJECT_STANDIN := specs[MODULES.index('ARMPlatformStandIn')]).read_text()))
        descriptors = [json.loads(path.read_text()) for path in specs]
        readback(candidate, {s['bundle'] for s in descriptors if 'objects' in s},
                 {s['bundle'] for s in descriptors if 'objects' not in s})
        candidate.with_suffix('.natives.json').replace(target.with_suffix('.natives.json'))
        candidate.replace(target)
    print(target)


if __name__ == '__main__':
    main()
