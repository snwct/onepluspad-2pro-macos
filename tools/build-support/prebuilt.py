#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pack, verify, and hydrate prebuilt release archives (Tier A + Tier B)."""
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import urllib.request

REPO = Path(__file__).resolve().parents[2]
MANIFEST_FORMAT = 1
MANIFEST_NAME = 'prebuilt-manifest.json'
SUMS_NAME = 'PREBUILT-SHA256SUMS'
ARCHIVE_NAMES = {
    'boot': 'erhai-prebuilt-boot.tar.zst',
    'userland': 'erhai-prebuilt-userland.tar.zst',
    'kernel': 'erhai-prebuilt-kernel.tar.zst',
    'host_tools': 'erhai-prebuilt-host-tools.tar.zst',
}
# The installation environment: a release asset of its own, since it carries the list of the other assets' digests.
INSTALLER_NAME = 'installer.img'
DEFAULT_RELEASE_BASE = 'https://github.com/yzddmr6/onepluspad-2pro-macos/releases/download'

# Paths or suffixes that must never appear in any prebuilt release archive.
FORBIDDEN_SUBSTRINGS = (
    'kernelcollection',
    'boot.bin',
    'boot.img',
    'boot-esp',
    'disk.img',
    'disk.sparse',
    'disk-header.sparse',
    'esp.fat',
    'apple.trustcache',
    'graphics.trustcache',
    'scratch-disk.img',
    'scratch-project.img',
    'macosx',
    'iphoneos',
    'kernel_debug_kit',
    'command_line_tools',
    'cltools',
    'libclang_rt.cc_kext',
    'desktop_collection',
    'iomobileframebufferabi',
    'library/firmware/',
    'firmware/vendor/',
    'wcn7860/',
    'adreno830/',
    'novatek/',
    'vpu35_4v',
    'amss.bin',
    'regdb.bin',
    'board-2.bin',
    'gen80000_',
    'erhai-bt-probe',
    'erhai-abi-probe',
    'erhai-sensors.pack',
    'identity.bin',
)
FORBIDDEN_SUFFIXES = ('.dmg', '.ipsw', '.xip', '.pkg', '.aea', '.fcs.pem', '.mbn', '.mdt')
FORBIDDEN_KERNEL_MARKERS = (
    b'libclang_rt.cc_kext',
    b'LLVM_PROFILE_FILE',
    b'___llvm_profile_register_function',
    b'lprofGetHostName',
)


def sha256_file(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def _zstd(*args):
    subprocess.run(['zstd', '-q', *map(str, args)], check=True)


def _write_deterministic_tar(tar_path, items):
    """Write a deterministic tar from (arcname, src_path, mode_override_or_None) tuples."""
    seen = set()
    with tarfile.open(tar_path, 'w') as tar:
        for arcname, src, mode_override in sorted(items, key=lambda x: x[0]):
            norm = PurePosixPath(arcname).as_posix()
            if norm in seen:
                raise ValueError(f'Duplicate archive member: {norm}')
            if norm.startswith('/') or '..' in PurePosixPath(norm).parts or norm in ('', '.'):
                raise ValueError(f'Unsafe archive member path: {arcname}')
            seen.add(norm)
            src = Path(src)
            info = tarfile.TarInfo(norm)
            info.uid = info.gid = info.mtime = 0
            info.uname = info.gname = 'root'
            if src.is_symlink():
                target = os.readlink(src)
                if target.startswith('/') or '..' in PurePosixPath(target).parts:
                    raise ValueError(f'Unsafe symlink target in archive ({norm} -> {target})')
                info.type = tarfile.SYMTYPE
                info.linkname = target
                info.mode = 0o777
                tar.addfile(info)
            else:
                st = src.stat()
                info.size = st.st_size
                info.mode = mode_override if mode_override is not None else (st.st_mode & 0o777)
                with src.open('rb') as stream:
                    tar.addfile(info, stream)


def _pack_tar_zst(items, dest_zst):
    dest_zst = Path(dest_zst).resolve()
    dest_zst.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest_zst.parent, prefix='.pack-zst-') as tmp:
        tmp_dir = Path(tmp)
        tar_path = tmp_dir / 'archive.tar'
        out_zst = tmp_dir / dest_zst.name
        _write_deterministic_tar(tar_path, items)
        _zstd('-15', '--threads=0', '-f', tar_path, '-o', out_zst)
        out_zst.replace(dest_zst)


def _safe_extract_tar(tar_path, dest_root):
    dest_root = Path(dest_root).resolve()
    dest_root.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tar_path, 'r') as tar:
        members = tar.getmembers()
        for member in members:
            rel = PurePosixPath(member.name)
            if rel.is_absolute() or '..' in rel.parts or not rel.parts:
                raise ValueError(f'Unsafe archive path: {member.name}')
            if member.isdev() or member.isfifo() or member.islnk():
                raise ValueError(f'Unsupported archive entry type: {member.name}')
            if member.issym():
                link = PurePosixPath(member.linkname)
                if link.is_absolute() or '..' in link.parts:
                    raise ValueError(f'Unsafe symlink in archive: {member.name} -> {member.linkname}')
                resolved = (dest_root / rel.parent / link).resolve()
                if not resolved.is_relative_to(dest_root):
                    raise ValueError(f'Symlink escapes extraction root: {member.name} -> {member.linkname}')
        for member in members:
            rel = PurePosixPath(member.name)
            parent = (dest_root / rel.parent).resolve()
            if not parent.is_relative_to(dest_root):
                raise ValueError(f'Extraction path escapes root: {member.name}')
            target = parent / rel.name
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            elif member.issym():
                target.parent.mkdir(parents=True, exist_ok=True)
                if target.is_symlink() or target.exists():
                    target.unlink()
                target.symlink_to(member.linkname)
            elif member.isfile():
                target.parent.mkdir(parents=True, exist_ok=True)
                if target.is_symlink() or target.exists():
                    target.unlink()
                with tar.extractfile(member) as src, target.open('wb') as dst:
                    shutil.copyfileobj(src, dst)
                target.chmod(member.mode & 0o777)


def _host_tools_identity():
    tools = tomllib.loads((REPO / 'pins/image-tools.lock.toml').read_text())
    image_dir = REPO / 'image'

    def pin_id(name):
        pin = tools[name]
        return '\n'.join([pin['commit'], *(sha256_file(image_dir / p) for p in pin.get('patches', []))])

    return {
        'guest_release': tools['guest']['release'],
        'apfsprogs_identity': pin_id('apfsprogs'),
        'linux_apfs_rw_identity': pin_id('linux-apfs-rw'),
        'macho_inventory_sha256': sha256_file(image_dir / 'macho_inventory.c'),
    }


def expected_components(build):
    """Exact repo component versions that a compatible prebuilt release must match."""
    pin = build['PIN']
    installer_mod = runpy.run_path(str(REPO / 'tools/installer-build'))
    utilities_mod = runpy.run_path(str(REPO / 'tools/build-support/utilities.py'))
    wifi_mod = runpy.run_path(str(REPO / 'tools/build-support/wifi.py'))
    rotate_mod = runpy.run_path(str(REPO / 'tools/build-support/rotate.py'))
    return {
        'kernel': build['kernel_version'](),
        'drivers': build['driver_versions'](),
        'firmware_esp': build['firmware_version'](True),
        'boot_parts': build['boot_parts_version'](),
        'stage0': build['stage0_version'](),
        'installer': installer_mod['installer_version'](900),
        'abl_dtb_sha256': pin['linux_boot']['dtb_sha256'],
        'graphics': build['graphics_versions']()['graphics'],
        'utilities': utilities_mod['version'](),
        'wifi_user': wifi_mod['artifacts_version'](),
        'rotate': rotate_mod['version'](),
        'host_tools': _host_tools_identity(),
    }


def _host_tools_valid(directory, identity):
    meta_path = directory / 'host-tools.json'
    if not meta_path.is_file():
        return False
    try:
        meta = json.loads(meta_path.read_text())
    except (OSError, ValueError):
        return False
    for key, val in identity.items():
        if meta.get(key) != val:
            return False
    expected_files = ('mkapfs', 'apfsck', 'macho-inventory', f"apfs-{identity['guest_release']}.ko")
    files = meta.get('files', {})
    if set(files) != set(expected_files):
        return False
    for name in expected_files:
        p = directory / name
        if not p.is_file() or sha256_file(p) != files[name]:
            return False
    return True


def build_host_tools(output, inputs, build):
    """Build static mkapfs, apfsck, macho-inventory, and stripped apfs-<release>.ko inside the pinned container."""
    dest = output / 'prebuilt-host-tools'
    identity = _host_tools_identity()
    if _host_tools_valid(dest, identity):
        return dest
    sys.path.insert(0, str(REPO / 'image'))
    import apfs_vm
    import trust_gate

    image = build['container_image'](inputs, output)
    cpus = build['build_jobs']()
    tools_lock = tomllib.loads((REPO / 'pins/image-tools.lock.toml').read_text())
    volumes_mod = runpy.run_path(str(REPO / 'tools/build-support/volumes.py'))
    work = output / 'prebuilt-host-tools-work'
    work.mkdir(parents=True, exist_ok=True)
    prev_env = dict(os.environ)
    try:
        os.environ.pop('APFS_PREBUILT_DIR', None)
        for name in ('apfsprogs', 'linux-apfs-rw'):
            pin = tools_lock[name]
            archive = inputs / (name + '-' + pin['commit'][:8] + '.tar.gz')
            if archive.is_file():
                os.environ[pin['archive_env']] = str(archive)
        guest_root = volumes_mod['prepare_guest'](work, inputs, tools_lock['guest'], need_headers=True)
        os.environ['APFS_GUEST_ROOT'] = str(guest_root)
        apfs_tools = apfs_vm.Tools(work)
        apfsprogs_src = apfs_tools.source('apfsprogs')
        apfs_rw_src = apfs_tools.source('linux-apfs-rw')
        scanner_path = trust_gate.prepare_scanner(work)
    finally:
        os.environ.clear()
        os.environ.update(prev_env)

    apfsprogs_short = tools_lock['apfsprogs']['commit'][:8]
    apfs_rw_short = tools_lock['linux-apfs-rw']['commit'][:8]
    guest_rel = identity['guest_release']
    with tempfile.TemporaryDirectory(dir=work, prefix='.host-tools-build-') as tmp:
        stage = Path(tmp)
        progs_copy = stage / 'apfsprogs'
        rw_copy = stage / 'linux-apfs-rw'
        shutil.copytree(apfsprogs_src, progs_copy)
        shutil.copytree(apfs_rw_src, rw_copy)
        (rw_copy / 'version.h').write_text(f'#define GIT_COMMIT "{apfs_rw_short}"\n')
        subprocess.run([
            'docker', 'run', '--rm', '--platform', 'linux/amd64', '--network', 'none',
            '--user', f'{os.getuid()}:{os.getgid()}', '--memory', '4g', '--cpus', cpus,
            '-v', f'{stage}:/work', '-v', f'{guest_root}:/guest:ro',
            '-w', '/work', image, 'bash', '-euo', 'pipefail', '-c',
            f'make -s -C /work/apfsprogs/mkapfs clean && '
            f'make -s -C /work/apfsprogs/mkapfs CC=gcc CFLAGS="-O2 -ffile-prefix-map=/work=." LDFLAGS=-static GIT_COMMIT={apfsprogs_short} && '
            f'make -s -C /work/apfsprogs/apfsck clean && '
            f'make -s -C /work/apfsprogs/apfsck CC=gcc CFLAGS="-O2 -ffile-prefix-map=/work=." LDFLAGS=-static GIT_COMMIT={apfsprogs_short} && '
            f'make -s -C /guest/usr/src/linux-headers-{guest_rel} M=/work/linux-apfs-rw -j{cpus} '
            f'KCFLAGS="-ffile-prefix-map=/work=. -ffile-prefix-map=/guest=." modules && '
            f'strip --strip-debug /work/linux-apfs-rw/apfs.ko',
        ], check=True)
        mkapfs_bin = progs_copy / 'mkapfs/mkapfs'
        apfsck_bin = progs_copy / 'apfsck/apfsck'
        module_path = rw_copy / 'apfs.ko'
        for name, binary in (('mkapfs', mkapfs_bin), ('apfsck', apfsck_bin), ('macho-inventory', scanner_path)):
            desc = subprocess.check_output(['file', '-L', str(binary)], text=True)
            if 'statically linked' not in desc:
                raise ValueError(f'Expected statically linked {name}, got: {desc.strip()}')

        with tempfile.TemporaryDirectory(dir=output, prefix='.prebuilt-host-tools-') as out_tmp:
            out_dir = Path(out_tmp)
            ko_name = f'apfs-{guest_rel}.ko'
            copied = [
                ('mkapfs', mkapfs_bin, 0o755),
                ('apfsck', apfsck_bin, 0o755),
                ('macho-inventory', scanner_path, 0o755),
                (ko_name, module_path, 0o644),
            ]
            files = {}
            for name, src, mode in copied:
                dst = out_dir / name
                shutil.copyfile(src, dst)
                dst.chmod(mode)
                files[name] = sha256_file(dst)
            meta = dict(identity, files=files)
            (out_dir / 'host-tools.json').write_text(json.dumps(meta, indent=2, sort_keys=True) + '\n')
            shutil.rmtree(dest, ignore_errors=True)
            out_dir.rename(dest)
    return dest


def _collect_dir_items(src_dir, arc_prefix, *, exclude_rel=()):
    src_dir = Path(src_dir)
    excluded = set(exclude_rel)
    items = []
    for path in sorted(src_dir.rglob('*')):
        if path.is_dir() and not path.is_symlink():
            continue
        rel = path.relative_to(src_dir).as_posix()
        if rel in excluded:
            continue
        items.append((f'{arc_prefix}/{rel}', path, None))
    return items


def _ensure_source_products(output, inputs, build):
    """Ensure every Tier A and Tier B product is up-to-date from source in output."""
    output.mkdir(parents=True, exist_ok=True)
    kernel = output / 'builder/out/k27/kernel.macho'
    kstamp = kernel.parent / 'kernel.inputs.sha256'
    kver = build['kernel_version']()
    if not kernel.is_file():
        build['build_kernel_fresh'](output, inputs)
    elif not kstamp.is_file() or kstamp.read_text() != kver:
        build['update_kernel'](output, inputs)
    versions = build['driver_versions']()
    build['ensure_driver_groups'](output, inputs, build['DRIVER_GROUPS'], versions, persistent=True)
    build['firmware'](output, inputs, esp=True)
    build['stage0'](output, inputs)
    boot_inputs = output / 'boot-inputs'
    boot_inputs.mkdir(exist_ok=True)
    abl_dtb = boot_inputs / 'erhai-abl.dtb'
    if not (abl_dtb.is_file() and sha256_file(abl_dtb) == build['PIN']['linux_boot']['dtb_sha256']):
        abl_dtb.write_bytes(build['linux_release'](inputs, boot_inputs)['dtb'])
    build['graphics'](output, inputs)
    runpy.run_path(str(REPO / 'tools/build-support/utilities.py'))['artifacts'](output, inputs, build, development=False)
    runpy.run_path(str(REPO / 'tools/build-support/wifi.py'))['artifacts'](output, inputs, build)
    runpy.run_path(str(REPO / 'tools/build-support/rotate.py'))['artifacts'](output, inputs, build)
    build_host_tools(output, inputs, build)


def pack(output, inputs, dist, build, *, build_missing=True):
    """Pack all four prebuilt release archives + manifest + SHA256SUMS into dist, then the installation environment with
    their digests in it (installer.img, listed in SHA256SUMS after them), then run the compliance gate."""
    output, inputs, dist = Path(output).resolve(), Path(inputs).resolve(), Path(dist).resolve()
    if build_missing:
        _ensure_source_products(output, inputs, build)
    dist.mkdir(parents=True, exist_ok=True)
    components = expected_components(build)

    # 1. Boot archive: stage0, UEFI ESP firmware, boot manager, ext4 driver, ABL splash DTB, and the
    # ESP loader and board DTB that assembling the boot image would otherwise compile.
    parts = build['boot_parts'](output, inputs)
    boot_items = [
        ('stage0.bin', output / 'stage0.bin', 0o644),
        ('erhai-esp.fd', output / 'erhai-esp.fd', 0o644),
        ('UniXNU.efi', output / 'UniXNU.efi', 0o644),
        ('Ext4Dxe.efi', output / 'Ext4Dxe.efi', 0o644),
        ('boot-inputs/erhai-abl.dtb', output / 'boot-inputs/erhai-abl.dtb', 0o644),
        *(('boot-inputs/' + part.name, part, 0o644) for part in parts),
    ]

    # 2. Userland archive: graphics, release-only utilities (no DEV_BINARIES), wifi binaries/plists (no WCN7860 blobs), rotate.
    utilities_mod = runpy.run_path(str(REPO / 'tools/build-support/utilities.py'))
    wifi_mod = runpy.run_path(str(REPO / 'tools/build-support/wifi.py'))
    rotate_mod = runpy.run_path(str(REPO / 'tools/build-support/rotate.py'))
    userland_items = []
    userland_items += _collect_dir_items(output / 'graphics/NativeAdrenoMetal.bundle', 'graphics/NativeAdrenoMetal.bundle')
    userland_items += [
        ('graphics/adreno-firmware', output / 'graphics/adreno-firmware', 0o755),
        ('graphics/erhai-metal-probe', output / 'graphics/erhai-metal-probe', 0o755),
    ]
    util_root = output / 'utilities/install'
    for path, mode in utilities_mod['install_entries'](util_root, development=False):
        userland_items.append(('utilities/install/' + path.relative_to(util_root).as_posix(), path, mode))
    wifi_root = output / 'wifi/install'
    for path, mode in wifi_mod['install_entries'](wifi_root):
        rel = path.relative_to(wifi_root).as_posix()
        if rel.startswith('Library/Firmware/'):
            continue
        userland_items.append(('wifi/install/' + rel, path, mode))
    rot_root = output / 'rotate/install'
    for path, mode in rotate_mod['install_entries'](rot_root):
        userland_items.append(('rotate/install/' + path.relative_to(rot_root).as_posix(), path, mode))

    # 3. Kernel + 33 unlinked persistent kext objects (no Apple KC, no IOMobileFramebufferABI.h).
    kernel_items = [
        ('builder/out/k27/kernel.macho', output / 'builder/out/k27/kernel.macho', 0o644),
    ]
    seen_kext_paths = set()
    for group in build['DRIVER_GROUPS']:
        for _, path in build['_driver_artifacts'](output, group, persistent=True):
            rel = path.relative_to(output).as_posix()
            if rel in seen_kext_paths:
                continue
            seen_kext_paths.add(rel)
            if path.is_dir():
                kernel_items += _collect_dir_items(path, rel)
            else:
                kernel_items.append((rel, path, 0o644))

    # 4. Host APFS tools (static mkapfs/apfsck/macho-inventory + pinned apfs-<release>.ko).
    host_tools_dir = output / 'prebuilt-host-tools'
    host_items = _collect_dir_items(host_tools_dir, '.')
    host_items = [(arc.removeprefix('./'), src, mode) for arc, src, mode in host_items]

    archives_meta = {}
    for role, items in (('boot', boot_items), ('userland', userland_items),
                        ('kernel', kernel_items), ('host_tools', host_items)):
        filename = ARCHIVE_NAMES[role]
        dest_zst = dist / filename
        _pack_tar_zst(items, dest_zst)
        archives_meta[role] = {
            'filename': filename,
            'bytes': dest_zst.stat().st_size,
            'sha256': sha256_file(dest_zst),
        }

    manifest = {
        'format': MANIFEST_FORMAT,
        'version': (REPO / 'VERSION').read_text().strip(),
        'container_image': build['PIN']['container']['image'],
        'container_registry': build['PIN']['container'].get('registry', ''),
        'guest_release': components['host_tools']['guest_release'],
        'components': components,
        'archives': archives_meta,
    }
    manifest_path = dist / MANIFEST_NAME
    manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')

    sums = ''.join(f'{sha256_file(dist / name)}  {name}\n' for name in sorted([MANIFEST_NAME, *ARCHIVE_NAMES.values()]))
    (dist / SUMS_NAME).write_text(sums)
    if build_missing:
        subprocess.run([sys.executable, REPO / 'tools/installer-build', '--inputs', inputs, '--output', output / 'ram-installer',
                        '--prebuilt-sums', dist / SUMS_NAME], check=True)
    shutil.copyfile(output / 'ram-installer/installer.img', dist / INSTALLER_NAME)
    (dist / SUMS_NAME).write_text(sums + f'{sha256_file(dist / INSTALLER_NAME)}  {INSTALLER_NAME}\n')

    verify_clean_prebuilt(dist)
    return dist


def _scan_member_host_paths(archive_name, member_name, stream, violations):
    """Reject binaries or metadata containing local build-host home paths."""
    home_bytes = (str(Path.home()).rstrip('/') + '/').encode('utf-8', 'ignore')
    tail = b''
    while True:
        chunk = stream.read(1 << 20)
        if not chunk:
            break
        window = tail + chunk
        if home_bytes and home_bytes in window:
            at = window.index(home_bytes)
            sample = window[at:at + 80].split(b'\0', 1)[0].decode('utf-8', 'replace')
            violations.append(f'{archive_name}:{member_name}: embeds build-host path {sample!r}')
            return
        match = re.search(rb'/(?:home|Users)/[A-Za-z0-9._-]+/', window)
        if match:
            sample = window[match.start():match.start() + 80].split(b'\0', 1)[0].decode('utf-8', 'replace')
            violations.append(f'{archive_name}:{member_name}: embeds build-host path {sample!r}')
            return
        tail = window[-128:]


def _check_forbidden_path(archive_name, member_name, violations):
    lower = member_name.lower()
    for token in FORBIDDEN_SUBSTRINGS:
        if token in lower:
            violations.append(f'{archive_name}: forbidden member {member_name!r} (matched {token!r})')
            return
    for suffix in FORBIDDEN_SUFFIXES:
        if lower.endswith(suffix):
            violations.append(f'{archive_name}: forbidden suffix on {member_name!r} ({suffix})')
            return


def _verify_clean_kernel_macho(data, violations):
    if len(data) < 32:
        violations.append('kernel.macho: truncated Mach-O header')
        return
    magic, cputype, _cpusubtype, filetype, ncmds, sizeofcmds, _flags, _reserved = struct.unpack_from('<8I', data, 0)
    if magic != 0xfeedfacf or cputype != 0x0100000c or filetype != 2:
        violations.append(f'kernel.macho: expected arm64 MH_EXECUTE Mach-O, got magic={magic:#x} cpu={cputype:#x} type={filetype}')
        return
    off = 32
    end = min(len(data), 32 + sizeofcmds)
    for _ in range(ncmds):
        if off + 8 > end:
            violations.append('kernel.macho: truncated load command table')
            break
        cmd, cmdsize = struct.unpack_from('<II', data, off)
        if cmdsize < 8 or off + cmdsize > end:
            violations.append('kernel.macho: malformed load command size')
            break
        if cmd == 0x19:  # LC_SEGMENT_64
            if off + 72 > end:
                violations.append('kernel.macho: truncated LC_SEGMENT_64')
                break
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            sect_off = off + 72
            for _ in range(nsects):
                if sect_off + 80 > off + cmdsize:
                    break
                sectname = data[sect_off:sect_off + 16].split(b'\0', 1)[0].decode('ascii', 'replace')
                if sectname.startswith('__llvm_prf_'):
                    violations.append(f'kernel.macho: contains Apple compiler-rt PGO section {sectname!r}')
                sect_off += 80
        off += cmdsize
    for marker in FORBIDDEN_KERNEL_MARKERS:
        if marker in data:
            violations.append(f'kernel.macho: contains forbidden Apple runtime marker {marker.decode()!r}')


def verify_clean_prebuilt(dist):
    """Mandatory compliance & integrity gate for prebuilt release archives."""
    dist = Path(dist).resolve()
    violations = []
    manifest_path = dist / MANIFEST_NAME
    sums_path = dist / SUMS_NAME
    if not manifest_path.is_file():
        raise ValueError(f'Missing {MANIFEST_NAME} in {dist}')
    if not sums_path.is_file():
        raise ValueError(f'Missing {SUMS_NAME} in {dist}')

    manifest = json.loads(manifest_path.read_text())
    if manifest.get('format') != MANIFEST_FORMAT:
        violations.append(f'Unsupported manifest format: {manifest.get("format")!r}')

    # Verify PREBUILT-SHA256SUMS covers manifest + all 4 archives + the installation environment with exact hashes.
    sums = {}
    for line in sums_path.read_text().splitlines():
        if not line.strip():
            continue
        m = re.fullmatch(r'([0-9a-f]{64})  (.+)', line)
        if not m:
            violations.append(f'Malformed line in {SUMS_NAME}: {line!r}')
            continue
        sums[m.group(2)] = m.group(1)
    expected_sum_files = {MANIFEST_NAME, *ARCHIVE_NAMES.values(), INSTALLER_NAME}
    if set(sums) != expected_sum_files:
        violations.append(f'{SUMS_NAME} file set mismatch: got {sorted(sums)}, expected {sorted(expected_sum_files)}')
    for name, want in sums.items():
        path = dist / name
        if not path.is_file():
            violations.append(f'Missing file listed in {SUMS_NAME}: {name}')
        elif sha256_file(path) != want:
            violations.append(f'SHA-256 mismatch for {name}')

    archives = manifest.get('archives', {})
    if set(archives) != set(ARCHIVE_NAMES):
        violations.append(f'Manifest archives mismatch: got {sorted(archives)}, expected {sorted(ARCHIVE_NAMES)}')

    for role, filename in ARCHIVE_NAMES.items():
        entry = archives.get(role, {})
        path = dist / filename
        if entry.get('filename') != filename:
            violations.append(f'Manifest role {role} filename mismatch: {entry.get("filename")!r}')
        if path.is_file():
            if entry.get('sha256') != sha256_file(path) or entry.get('bytes') != path.stat().st_size:
                violations.append(f'Manifest digest/size mismatch for {filename}')

    if violations:
        raise ValueError('Prebuilt compliance gate failed:\n  - ' + '\n  - '.join(violations))

    collection_mod = runpy.run_path(str(REPO / 'tools/build-support/collection.py'))
    utilities_mod = runpy.run_path(str(REPO / 'tools/build-support/utilities.py'))
    wifi_mod = runpy.run_path(str(REPO / 'tools/build-support/wifi.py'))
    rotate_mod = runpy.run_path(str(REPO / 'tools/build-support/rotate.py'))

    with tempfile.TemporaryDirectory(prefix='.verify-prebuilt-') as tmp:
        tmp_dir = Path(tmp)
        for role, filename in ARCHIVE_NAMES.items():
            tar_path = tmp_dir / f'{role}.tar'
            _zstd('-d', '-f', dist / filename, '-o', tar_path)
            with tarfile.open(tar_path, 'r') as tar:
                members = {}
                for member in tar.getmembers():
                    rel = PurePosixPath(member.name)
                    if rel.is_absolute() or '..' in rel.parts or not rel.parts:
                        violations.append(f'{filename}: unsafe member path {member.name!r}')
                        continue
                    if member.isdev() or member.isfifo() or member.islnk():
                        violations.append(f'{filename}: forbidden entry kind {member.name!r}')
                        continue
                    if member.issym():
                        if member.linkname.startswith('/') or '..' in PurePosixPath(member.linkname).parts:
                            violations.append(f'{filename}: unsafe symlink {member.name!r} -> {member.linkname!r}')
                    _check_forbidden_path(filename, member.name, violations)
                    if member.isfile():
                        with tar.extractfile(member) as stream:
                            _scan_member_host_paths(filename, member.name, stream, violations)
                    members[member.name] = member

                if role == 'boot':
                    kc = runpy.run_path(str(REPO / 'tools/boot-build-kc.py'))
                    required = {'stage0.bin', 'erhai-esp.fd', 'UniXNU.efi', 'Ext4Dxe.efi', 'boot-inputs/erhai-abl.dtb',
                                'boot-inputs/' + kc['ESP_SHIM'], 'boot-inputs/' + kc['BOARD_DTB']}
                    missing = sorted(required - set(members))
                    if missing:
                        violations.append(f'{filename}: missing required boot files: {missing}')

                elif role == 'userland':
                    wifi_labels = ['org.erhai.wcn7860-firmware',
                                   *('org.erhai.' + name for name in (*wifi_mod['BIN'][1:], 'sm8750-airportd-kick'))]
                    required = {
                        'graphics/NativeAdrenoMetal.bundle/Contents/Info.plist',
                        'graphics/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal',
                        'graphics/NativeAdrenoMetal.bundle/Contents/Resources/gpu-build.json',
                        'graphics/NativeAdrenoMetal.bundle/Contents/_CodeSignature/CodeResources',
                        'graphics/adreno-firmware',
                        'graphics/erhai-metal-probe',
                        *(f'utilities/install/{rel}' for rel in utilities_mod['REQUIRED_RELEASE']),
                        *(f'wifi/install/usr/local/libexec/{name}' for name in (*wifi_mod['BIN'], 'sm8750-airportd-kick')),
                        *(f'wifi/install/Library/LaunchDaemons/{label}.plist' for label in wifi_labels),
                        f'rotate/install/usr/local/libexec/{rotate_mod["NAME"]}',
                        f'rotate/install/Library/LaunchAgents/{rotate_mod["JOB"]}',
                    }
                    missing = sorted(required - set(members))
                    if missing:
                        violations.append(f'{filename}: missing required userland files: {missing[:10]}')

                elif role == 'kernel':
                    if 'builder/out/k27/kernel.macho' not in members:
                        violations.append(f'{filename}: missing builder/out/k27/kernel.macho')
                    else:
                        kdata = tar.extractfile(members['builder/out/k27/kernel.macho']).read()
                        _verify_clean_kernel_macho(kdata, violations)
                    for mod_name in collection_mod['MODULES']:
                        prefix = 'persistent-kexts' if mod_name == 'NativeUfs' else 'native-kexts'
                        spec_arc = f'{prefix}/{mod_name}.json'
                        if spec_arc not in members:
                            violations.append(f'{filename}: missing kext descriptor {spec_arc}')
                            continue
                        spec = json.loads(tar.extractfile(members[spec_arc]).read().decode())
                        objs_path = spec.get('objects')
                        if objs_path:
                            if not objs_path.startswith('/build/'):
                                violations.append(f'{filename}: {spec_arc} objects path not /build/-relative: {objs_path!r}')
                                continue
                            objs_arc = objs_path.removeprefix('/build/')
                            if objs_arc not in members:
                                violations.append(f'{filename}: missing {objs_arc} referenced by {spec_arc}')
                                continue
                            obj_list = json.loads(tar.extractfile(members[objs_arc]).read().decode())
                            for obj in obj_list:
                                if not obj.startswith('/build/'):
                                    violations.append(f'{filename}: {objs_arc} object not /build/-relative: {obj!r}')
                                    continue
                                obj_arc = obj.removeprefix('/build/')
                                if obj_arc not in members:
                                    violations.append(f'{filename}: missing object {obj_arc} referenced by {objs_arc}')
                    for extra in ('native-kexts/Sm8750UsbHostStackA2.json', 'native-kexts/Sm8750Camera.json.license'):
                        if extra not in members:
                            violations.append(f'{filename}: missing {extra}')

                elif role == 'host_tools':
                    guest_rel = manifest.get('guest_release', '')
                    ko_name = f'apfs-{guest_rel}.ko'
                    required = {'host-tools.json', 'mkapfs', 'apfsck', 'macho-inventory', ko_name}
                    missing = sorted(required - set(members))
                    if missing:
                        violations.append(f'{filename}: missing host tools: {missing}')
                    else:
                        meta = json.loads(tar.extractfile(members['host-tools.json']).read().decode())
                        for name in ('mkapfs', 'apfsck', 'macho-inventory', ko_name):
                            actual = hashlib.sha256(tar.extractfile(members[name]).read()).hexdigest()
                            if meta.get('files', {}).get(name) != actual:
                                violations.append(f'{filename}: host-tools.json digest mismatch for {name}')

    if violations:
        raise ValueError('Prebuilt compliance gate failed:\n  - ' + '\n  - '.join(violations))
    return manifest


def _download_file(url, dest, expected_sha256=None):
    dest = Path(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.is_file() and expected_sha256 and sha256_file(dest) == expected_sha256:
        return dest
    tmp = dest.with_name(dest.name + '.partial')
    # Large release archive transfer socket timeout (2x tools/build stage_file's 60 s).
    try:
        with urllib.request.urlopen(url, timeout=120) as stream, tmp.open('wb') as out:
            shutil.copyfileobj(stream, out)
    except OSError as error:
        tmp.unlink(missing_ok=True)
        raise ValueError(f'Failed to download {url}: {error}') from error
    if expected_sha256 and sha256_file(tmp) != expected_sha256:
        tmp.unlink(missing_ok=True)
        raise ValueError(f'SHA-256 mismatch downloading {url}')
    tmp.replace(dest)
    return dest


def resolve_source(source, inputs):
    """Resolve --prebuilt argument ('auto', URL, or local dir) to a local directory containing verified archives."""
    version = (REPO / 'VERSION').read_text().strip()
    if source == 'auto':
        base = (os.environ.get('ERHAI_PREBUILT_URL') or f'{DEFAULT_RELEASE_BASE}/v{version}').rstrip('/')
    elif source.startswith(('http://', 'https://')):
        base = source.rstrip('/')
    else:
        local = Path(source).resolve()
        if not local.is_dir():
            raise ValueError(f'Prebuilt directory not found: {local}')
        return local

    if base.startswith('http://') and not base.startswith(('http://127.0.0.1', 'http://localhost', 'http://[::1]')):
        print(f'Warning: downloading prebuilt archives over unencrypted HTTP ({base})', file=sys.stderr)

    cache_dir = Path(inputs).resolve() / 'prebuilt' / f'v{version}'
    cache_dir.mkdir(parents=True, exist_ok=True)
    sums_dest = cache_dir / SUMS_NAME
    try:
        sums_path = _download_file(f'{base}/{SUMS_NAME}', sums_dest)
    except ValueError:
        if sums_dest.is_file() and (cache_dir / MANIFEST_NAME).is_file():
            sums_path = sums_dest
        else:
            raise
    sums = {}
    for line in sums_path.read_text().splitlines():
        m = re.fullmatch(r'([0-9a-f]{64})  (.+)', line.strip())
        if m:
            sums[m.group(2)] = m.group(1)
    if MANIFEST_NAME not in sums:
        raise ValueError(f'{base}/{SUMS_NAME} is missing {MANIFEST_NAME}')
    _download_file(f'{base}/{MANIFEST_NAME}', cache_dir / MANIFEST_NAME, expected_sha256=sums[MANIFEST_NAME])
    for filename in (*ARCHIVE_NAMES.values(), INSTALLER_NAME):
        if filename not in sums:
            raise ValueError(f'{base}/{SUMS_NAME} is missing {filename}')
        _download_file(f'{base}/{filename}', cache_dir / filename, expected_sha256=sums[filename])
    return cache_dir


def _check_manifest_compatibility(manifest, build):
    want_ver = (REPO / 'VERSION').read_text().strip()
    want_comp = expected_components(build)
    mismatches = []
    if manifest.get('version') != want_ver:
        mismatches.append(f'version: prebuilt={manifest.get("version")!r}, checkout={want_ver!r}')
    if manifest.get('container_image') != build['PIN']['container']['image']:
        mismatches.append(
            f'container_image: prebuilt={manifest.get("container_image")!r}, '
            f'checkout={build["PIN"]["container"]["image"]!r}'
        )
    got_comp = manifest.get('components', {})
    for key, expected in want_comp.items():
        actual = got_comp.get(key)
        if key == 'drivers' and isinstance(actual, dict):
            bad_groups = sorted(g for g in expected if actual.get(g) != expected[g])
            if bad_groups or set(actual) != set(expected):
                mismatches.append(f'drivers: mismatch in {bad_groups or sorted(set(actual) ^ set(expected))}')
        elif actual != expected:
            mismatches.append(f'{key}: prebuilt differs from this checkout')
    if mismatches:
        raise ValueError(
            'Prebuilt release does not match this repository checkout:\n  - '
            + '\n  - '.join(mismatches)
            + '\nUse the matching release tag, or rebuild locally with --from-source.'
        )


def _write_install_tar(root, entries, dest_tar):
    tmp = dest_tar.with_name(dest_tar.name + '.tmp')
    with tarfile.open(tmp, 'w') as tar:
        for path, mode in entries:
            path.chmod(mode)
            info = tar.gettarinfo(str(path), arcname=path.relative_to(root).as_posix())
            info.uid = info.gid = info.mtime = 0
            info.uname, info.gname = 'root', 'wheel'
            info.mode = mode
            with path.open('rb') as stream:
                tar.addfile(info, stream)
    tmp.replace(dest_tar)


def unpack(dist, output):
    """Unpack the verified archives in DIST into OUTPUT, with the stock Wi-Fi firmware and the install tars beside them."""
    output = Path(output)
    for rel in ('graphics', 'utilities/install', 'wifi/install', 'rotate/install',
                'native-kexts', 'persistent-kexts', 'prebuilt-host-tools'):
        shutil.rmtree(output / rel, ignore_errors=True)

    with tempfile.TemporaryDirectory(dir=output, prefix='.hydrate-') as tmp:
        tmp_dir = Path(tmp)
        for role, filename in ARCHIVE_NAMES.items():
            tar_path = tmp_dir / f'{role}.tar'
            _zstd('-d', '-f', dist / filename, '-o', tar_path)
            target = (output / 'prebuilt-host-tools') if role == 'host_tools' else output
            _safe_extract_tar(tar_path, target)

    # Merge pinned stock WCN7860 Wi-Fi firmware locally from the git clone (never carried in release tarballs).
    wifi_mod = runpy.run_path(str(REPO / 'tools/build-support/wifi.py'))
    wifi_root = output / 'wifi/install'
    wifi_mod['place_firmware'](wifi_root)

    # Rebuild local install.tar archives for wifi, utilities, and rotate.
    utilities_mod = runpy.run_path(str(REPO / 'tools/build-support/utilities.py'))
    rotate_mod = runpy.run_path(str(REPO / 'tools/build-support/rotate.py'))
    _write_install_tar(wifi_root, wifi_mod['install_entries'](wifi_root), output / 'wifi/install.tar')
    _write_install_tar(output / 'utilities/install',
                       utilities_mod['install_entries'](output / 'utilities/install', development=False),
                       output / 'utilities/install.tar')
    _write_install_tar(output / 'rotate/install',
                       rotate_mod['install_entries'](output / 'rotate/install'),
                       output / 'rotate/install.tar')


def hydrate(source, inputs, output, build):
    """Download (if needed), verify, and unpack prebuilt archives into output with valid build stamps."""
    output, inputs = Path(output).resolve(), Path(inputs).resolve()
    output.mkdir(parents=True, exist_ok=True)
    dist = resolve_source(source, inputs)
    manifest = verify_clean_prebuilt(dist)
    _check_manifest_compatibility(manifest, build)

    comp = manifest['components']
    unpack(dist, output)
    (output / 'ram-installer').mkdir(exist_ok=True)
    shutil.copyfile(dist / INSTALLER_NAME, output / 'ram-installer/installer.img')

    # Write build stamps matching the verified manifest components.
    kdir = output / 'builder/out/k27'
    (kdir / 'kernel.inputs.sha256').write_text(comp['kernel'])
    (kdir / 'kernel.from-cache').write_text(comp['kernel'])
    (kdir / 'kernel.toolchain.sha256').unlink(missing_ok=True)
    for group in build['DRIVER_GROUPS']:
        stamp = build['_driver_stamp'](output, group, persistent=True)
        stamp.parent.mkdir(parents=True, exist_ok=True)
        stamp.write_text(comp['drivers'][group])
    (output / 'erhai-esp.inputs.sha256').write_text(comp['firmware_esp'])
    (output / '.stage0-version').write_text(comp['stage0'])
    (output / 'boot-inputs/.parts-version').write_text(comp['boot_parts'])
    (output / 'ram-installer/.installer-version').write_text(comp['installer'])
    (output / 'graphics.inputs.sha256').write_text(f"{comp['graphics']}\nprebuilt")
    (output / 'utilities/.utilities-version').write_text(comp['utilities'])
    (output / 'wifi/.artifacts-version').write_text(comp['wifi_user'])
    (output / 'rotate/.rotate-version').write_text(comp['rotate'])
    print(f'==> Hydrated prebuilt artifacts ({manifest["version"]}) from {dist}', flush=True)
    return output / 'prebuilt-host-tools'
