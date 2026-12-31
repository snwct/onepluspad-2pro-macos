#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for the shared product cache, scoped board keys, userland stamps and the system disk's store image."""
import ast
import fcntl
import hashlib
import io
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tools/installer'))
sys.path.insert(0, str(REPO / 'tools/build-support'))
sys.path.insert(0, str(REPO / 'image'))
import product_cache
import root_inputs
import system_disk


def cloned_repo(base, copy_dirs):
    """Create a lightweight repository copy where copy_dirs and the top-level files are real copies and the other
    directories, .git included, are symlinks: the build keys list the sources through git, which reads no
    .gitignore through a symlink."""
    dest = Path(base) / 'repo'
    dest.mkdir()
    copy_set = set(copy_dirs)
    for entry in REPO.iterdir():
        target = dest / entry.name
        if entry.is_file():
            shutil.copyfile(entry, target)
        elif entry.name in copy_set:
            shutil.copytree(entry, target, ignore=shutil.ignore_patterns('__pycache__', '*.pyc'))
        else:
            target.symlink_to(entry, target_is_directory=True)
    return dest


class BundleTest(unittest.TestCase):
    def test_update_only(self):
        build = runpy.run_path(str(REPO / 'tools/build'))
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp).resolve()
            layout = 'android-linux-macos'
            args = ['tools/build', 'bundle', '--inputs', tmp, '--output', tmp, '--layout', layout, '--update-only',
                    '--android-gib', '128', '--linux-gib', '128']
            full = output / ('bundle-' + layout)
            full.mkdir()
            (full / 'original').touch()
            update = output / ('update-' + layout)
            update.mkdir()
            (update / 'original').touch()
            for name in ('UniXNU.efi', 'Ext4Dxe.efi'):
                (output / name).touch()

            def invoke(argv, fail=False):
                def run(*cmd, **_kw):
                    if cmd[1] == REPO / 'tools/installer-pack':
                        self.assertIn('--update-only', cmd)
                        self.assertEqual(cmd[cmd.index('--linux-gib') + 1], '128')
                        self.assertTrue((cmd[cmd.index('--esp-files') + 1] / 'EFI/UniXNU/Ext4Dxe.efi').exists())
                        if fail:
                            raise subprocess.CalledProcessError(1, cmd)
                        cmd[cmd.index('--output') + 1].mkdir()
                real = runpy.run_path
                def load(path):
                    return {'check': lambda *a, **kw: []} if str(path).endswith('/preflight.py') else real(path)
                with patch.object(sys, 'platform', 'linux'), patch.object(sys, 'argv', argv), \
                        patch.object(runpy, 'run_path', load), patch.dict(build['main'].__globals__, run=run), \
                        patch.object(sys, 'stdout', io.StringIO()) as log, patch.object(sys, 'stderr', io.StringIO()):
                    build['main']()
                    return log.getvalue()

            for invalid in (args + ['--esp-files', tmp], [args[0], 'desktop', *args[2:]]):
                with self.assertRaises(SystemExit):
                    invoke(invalid)
            preview = invoke(args + ['--dry-run'])
            self.assertIn('--update-only', preview)
            self.assertIn('disk.sparse', preview)
            self.assertIn('tools/installer-build', preview)
            own = invoke(args + ['--dry-run', '--installer-image', str(output / 'own.img')])
            self.assertNotIn('tools/installer-build', own)
            self.assertIn(f'--installer-image {output}/own.img', own)
            with self.assertRaises(subprocess.CalledProcessError):
                invoke(args, fail=True)
            self.assertTrue((update / 'original').exists())
            for log in (preview, invoke(args)):
                self.assertIn('tools/install update', log)
                self.assertIn(str(update), log)
                self.assertNotIn('--erase-android', log)
                self.assertNotIn('--execute', log)
            self.assertTrue(update.is_dir())
            self.assertFalse((update / 'original').exists())
            self.assertTrue((full / 'original').exists())


class SystemDiskOptionsTest(unittest.TestCase):
    def test_the_system_disk_needs_the_esp(self):
        # Only firmware built with --esp reads the tablet's identity; without it macOS boots the Data volume as another Mac.
        build = runpy.run_path(str(REPO / 'tools/build'))
        with tempfile.TemporaryDirectory() as tmp:
            def dispatched(target, *options):
                argv = ['tools/build', target, '--inputs', tmp, '--output', tmp, *options]
                started = []
                with patch.object(sys, 'platform', 'linux'), patch.object(sys, 'argv', argv), \
                        patch.dict(build['main'].__globals__, _dispatch=lambda *a: started.append(a),
                                   product_cache_tools=lambda: {'prune': lambda _: None, 'resolve': lambda _: None}), \
                        patch.object(sys, 'stderr', io.StringIO()) as log:
                    try:
                        build['main']()
                    except SystemExit:
                        # The usage above the message names every option.
                        return log.getvalue().rpartition('error: ')[2]
                self.assertEqual(len(started), 1)
                return None

            seed = ('--data-seed', 'seed.img', '--trust-cache', 'trust.bin')
            for target, options in (('desktop', ()), ('boot', seed)):
                with self.subTest(target=target):
                    self.assertIn('--esp', dispatched(target, *options, '--persistent-data') or 'built')
                    self.assertIn('--persistent-data', dispatched(target, *options, '--esp') or 'built')
                    self.assertIsNone(dispatched(target, *options, '--persistent-data', '--esp'))
            self.assertIsNone(dispatched('boot'))


class ProductCacheTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def test_resolve_is_always_inputs_products(self):
        inputs = self.root / 'inputs'
        inputs.mkdir()
        self.assertEqual(product_cache.resolve(inputs), (inputs / 'products').resolve())

    def test_store_restore_isolation_hardlinks_and_corruption_eviction(self):
        cache = self.root / 'cache'
        src = self.root / 'src'
        (src / 'tree/sub').mkdir(parents=True)
        (src / 'tree/sub/tool').write_bytes(b'binary')
        (src / 'tree/sub/tool').chmod(0o755)
        (src / 'tree/link').symlink_to('sub/tool')
        (src / 'tree/dirlink').symlink_to('sub')
        (src / 'tree/dangling').symlink_to('does/not/exist')
        big = src / 'big.img'
        with big.open('wb') as stream:
            stream.write(b'head')
            stream.seek(8 * 1024 * 1024)
            stream.write(b'tail')
        items = [('tree', src / 'tree'), ('big.img', big)]
        key = 'a' * 64
        self.assertTrue(product_cache.store_tree(
            cache, 'sample', key, items, metadata={'tag': 1},
            hardlink_items=('big.img',), sparse_items=('big.img',), private=True,
        ))
        # Second store for the same key is a no-op.
        self.assertTrue(product_cache.store_tree(
            cache, 'sample', key, items, metadata={'tag': 2}, hardlink_items=('big.img',), private=True,
        ))
        # Hardlinked cached artifact is read-only.
        self.assertEqual(big.stat().st_mode & 0o777, 0o400)
        with self.assertRaises(PermissionError):
            big.open('r+b')

        dst = self.root / 'dst'
        meta = product_cache.restore_tree(
            cache, 'sample', key, [('tree', dst / 'tree'), ('big.img', dst / 'big.img')],
            hardlink_items=('big.img',), sparse_items=('big.img',), private=True,
        )
        self.assertEqual(meta, {'tag': 1})
        self.assertEqual((dst / 'big.img').stat().st_ino, big.stat().st_ino)
        self.assertEqual(os.readlink(dst / 'tree/link'), 'sub/tool')
        self.assertEqual(os.readlink(dst / 'tree/dirlink'), 'sub')
        self.assertEqual(os.readlink(dst / 'tree/dangling'), 'does/not/exist')
        self.assertTrue((dst / 'tree/sub/tool').stat().st_mode & 0o100)
        # Copied files are independent and writable: mutating the restored copy must not affect the cache.
        self.assertNotEqual((dst / 'tree/sub/tool').stat().st_ino, (cache / 'sample' / key / 'tree/sub/tool').stat().st_ino)
        (dst / 'tree/sub/tool').write_bytes(b'mutated')
        self.assertEqual((cache / 'sample' / key / 'tree/sub/tool').read_bytes(), b'binary')

        # Corrupt entry (missing payload file with .complete still present): restore misses AND deletes it,
        # allowing a subsequent store_tree to republish cleanly instead of staying a miss forever.
        entry = cache / 'sample' / key
        (entry / 'tree/sub/tool').unlink()
        self.assertIsNone(product_cache.restore_tree(cache, 'sample', key, [('tree', dst / 't2'), ('big.img', dst / 'b2')]))
        self.assertFalse(entry.exists())
        self.assertTrue(product_cache.store_tree(cache, 'sample', key, items, metadata={'tag': 3}, private=True))
        self.assertEqual(product_cache.restore_tree(cache, 'sample', key, [('big.img', dst / 'b3')], private=True), {'tag': 3})

        # Existing entry without .complete must not make a later store_tree raise; it is replaced cleanly.
        (entry / '.complete').unlink()
        self.assertTrue(product_cache.store_tree(cache, 'sample', key, items, metadata={'tag': 4}, private=True))
        self.assertEqual(product_cache.restore_tree(cache, 'sample', key, [('big.img', dst / 'b4')], private=True), {'tag': 4})

    def test_store_tree_is_best_effort_on_oserror(self):
        cache = self.root / 'ro-cache'
        cache.mkdir()
        src = self.root / 'file.bin'
        src.write_bytes(b'payload')
        key = 'b' * 64
        # Unwritable cache root: returns False, does not raise.
        cache.chmod(0o500)
        self.addCleanup(lambda: cache.chmod(0o700))
        self.assertFalse(product_cache.store_tree(cache, 'sample', key, [('file.bin', src)]))
        # Simulated ENOSPC during copy: returns False and leaves no .tmp-* behind.
        cache.chmod(0o700)
        with patch.object(product_cache.shutil, 'copyfile', side_effect=OSError(28, 'No space left on device')):
            self.assertFalse(product_cache.store_tree(cache, 'sample', key, [('file.bin', src)]))
        self.assertFalse(list((cache / 'sample').glob('.tmp-*')))

    def test_prune_keeps_newest_two_per_category_and_cleans_stale_tmp(self):
        cache = self.root / 'cache'
        src = self.root / 'item.bin'
        src.write_bytes(b'x')

        def put(cat, k, mtime):
            self.assertTrue(product_cache.store_tree(cache, cat, k, [('item.bin', src)]))
            os.utime(cache / cat / k / '.complete', (mtime, mtime))

        k1, k2, k3 = '1' * 64, '2' * 64, '3' * 64
        # Flat category: k1 oldest, k2 middle, k3 newest -> touching k1 via restore_tree makes k1 newest!
        put('root', k1, 1000)
        put('root', k2, 2000)
        put('root', k3, 3000)
        self.assertIsNotNone(product_cache.restore_tree(cache, 'root', k1, [('item.bin', self.root / 'hit.bin')]))
        # Nested categories under drivers/ must be pruned per leaf category, never deleting sibling driver categories.
        put('drivers/gpu', k1, 1000)
        put('drivers/gpu', k2, 2000)
        put('drivers/gpu', k3, 3000)
        put('drivers/thermal', k1, 1000)
        put('drivers/thermal', k2, 2000)
        put('drivers/thermal', k3, 3000)
        # Incomplete entry (no .complete) and dead .tmp-* dir should be removed; flock-held .tmp-* must survive.
        incomplete = cache / 'root' / ('4' * 64)
        incomplete.mkdir(parents=True)
        dead_tmp = cache / 'root' / '.tmp-dead-1234'
        dead_tmp.mkdir(parents=True)
        live_tmp = cache / 'root' / '.tmp-live-5678'
        live_tmp.mkdir(parents=True)
        fd = os.open(live_tmp, os.O_RDONLY)
        self.addCleanup(os.close, fd)
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)

        product_cache.prune(cache, keep=2)

        # In root: k1 (touched by hit) and k3 (newest) survive; k2, incomplete, and dead_tmp are gone; live_tmp stays.
        self.assertTrue((cache / 'root' / k1).is_dir())
        self.assertTrue((cache / 'root' / k3).is_dir())
        self.assertFalse((cache / 'root' / k2).exists())
        self.assertFalse(incomplete.exists())
        self.assertFalse(dead_tmp.exists())
        self.assertTrue(live_tmp.is_dir())
        # Both nested driver categories kept their own 2 newest entries.
        self.assertEqual(sorted(p.name for p in (cache / 'drivers/gpu').iterdir()), [k2, k3])
        self.assertEqual(sorted(p.name for p in (cache / 'drivers/thermal').iterdir()), [k2, k3])


class SystemDiskStoreTest(unittest.TestCase):
    """The Android sparse image a bundle installs on the macos partition: the system disk's store, written in one pass."""
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def decode(self, image):
        """(total blocks, {block: bytes} of the RAW chunks, chunk types) of an Android sparse image."""
        data = image.read_bytes()
        magic, _, _, _, _, page, total, chunks, _ = struct.unpack_from('<IHHHHIIII', data)
        self.assertEqual((magic, page), (system_disk.SPARSE_MAGIC, 4096))
        blocks, kinds, at, block = {}, [], 28, 0
        for _ in range(chunks):
            kind, _, count, size = struct.unpack_from('<HHII', data, at)
            kinds.append(kind)
            if kind == system_disk.RAW:
                for i in range(count):
                    blocks[block + i] = data[at + 12 + i * 4096:at + 12 + (i + 1) * 4096]
            at += size
            block += count
        self.assertEqual((at, block), (len(data), total))
        return total, blocks, kinds

    def test_store_holds_the_header_bitmap_and_the_pages_with_data(self):
        disk = self.root / 'disk.img'
        pages = {0: b'\x11' * 4096, 2: b'\x22' * 4096, 700: b'\x33' * 4096}
        with disk.open('wb') as stream:
            stream.truncate(3 << 20)
            for page, data in pages.items():
                stream.seek(page * 4096)
                stream.write(data)
            stream.write(bytes(4096))   # a written page of zeros: read as zeros, so not stored
        partition = 4 << 20
        count, present, digest = system_disk.store_image(disk, self.root / 'disk.sparse', partition)
        self.assertEqual((count, present), (768, 3))
        total, blocks, kinds = self.decode(self.root / 'disk.sparse')
        self.assertEqual(total, partition // 4096)
        # The header block is cleared; the second image writes the header once the rest is on the partition.
        self.assertEqual(blocks[0], bytes(4096))
        bitmap = blocks[1]
        self.assertEqual([i for i in range(768) if bitmap[i >> 3] >> (i & 7) & 1], sorted(pages))
        self.assertEqual(digest, hashlib.sha256(system_disk.store_header(768, 3) + bitmap).hexdigest())
        system_disk.store_header_image(self.root / 'disk-header.sparse', partition, count, present)
        total, header, kinds = self.decode(self.root / 'disk-header.sparse')
        self.assertEqual((total, header, kinds), (partition // 4096, {0: system_disk.store_header(768, 3)},
                                                  [system_disk.RAW, system_disk.DONT_CARE]))
        # Page i at block 1 + bitmap blocks + i; nothing else is written, and no chunk fills zeros over the partition.
        self.assertEqual({b - 2: data for b, data in blocks.items() if b >= 2}, pages)
        self.assertEqual(set(kinds), {system_disk.RAW, system_disk.DONT_CARE})
        with self.assertRaises(FileExistsError):
            system_disk.store_image(disk, self.root / 'disk.sparse', partition)

    def test_store_refuses_a_disk_that_does_not_fit(self):
        disk = self.root / 'disk.img'
        with disk.open('wb') as stream:
            stream.truncate(3 << 20)
        # 768 pages need the header, a bitmap block and 768 blocks.
        system_disk.store_image(disk, self.root / 'fits.sparse', 770 * 4096)
        with self.assertRaisesRegex(ValueError, 'does not fit a store'):
            system_disk.store_image(disk, self.root / 'short.sparse', 769 * 4096)
        with disk.open('r+b') as stream:
            stream.truncate((3 << 20) + 4096)
        with self.assertRaisesRegex(ValueError, 'does not fit a store'):
            system_disk.store_image(disk, self.root / 'partial.sparse', 4 << 20)
        self.assertFalse((self.root / 'short.sparse').exists() or (self.root / 'partial.sparse').exists())

    def test_data_in_a_page_already_written_is_refused(self):
        disk = self.root / 'disk.img'
        with disk.open('wb') as stream:
            stream.write(b'\x11' * 8192)
            stream.truncate(1 << 20)
        # Two data ranges in one page (a filesystem with blocks under 4 KiB): the second would land on a page already written.
        with patch.object(system_disk, 'data_ranges', return_value=iter([(0, 100), (200, 8192)])), \
             self.assertRaisesRegex(ValueError, 'shares a page with the data before it'):
            system_disk.store_image(disk, self.root / 'shared.sparse', 2 << 20)
        with patch.object(system_disk, 'data_ranges', return_value=iter([(0, 4096), (4096, 8192)])):
            self.assertEqual(system_disk.store_image(disk, self.root / 'adjacent.sparse', 2 << 20)[:2], (256, 2))

    def test_data_ranges_end_only_when_no_data_follows(self):
        import errno
        import packed_ramdisk
        disk = self.root / 'disk.img'
        with disk.open('wb') as stream:
            stream.truncate(1 << 20)
            stream.seek(4096)
            stream.write(b'\x11' * 4096)
        with disk.open('rb') as stream:
            ranges = list(packed_ramdisk.data_ranges(stream, 1 << 20))   # holes as the filesystem reports them
            self.assertTrue(ranges and any(start <= 4096 and 8192 <= end for start, end in ranges))
            # Any other error (an I/O error, an unsupported seek) is the caller's, not the end of the data.
            with patch('os.lseek', side_effect=OSError(errno.EIO, 'I/O error')), self.assertRaises(OSError):
                list(packed_ramdisk.data_ranges(stream, 1 << 20))

    def test_store_holds_each_page_where_the_disk_has_it_whatever_the_read_buffer(self):
        # The probes for data and holes run on the descriptor under the reader's buffer. With a buffer larger than the hole before a
        # range (Python 3.14 opens files with 128 KiB), seeking to the range lands inside what the buffer read ahead and moves no
        # descriptor; the rest of the range must still come from the range, not from where the probe for its end left the descriptor.
        import builtins
        import functools
        import packed_ramdisk
        disk = self.root / 'disk.img'
        pages = {0: b'\x11' * 4096, **{i: bytes([i]) * 4096 for i in range(4, 68)}}
        with disk.open('wb') as stream:
            stream.truncate(2 << 20)
            for page, data in pages.items():
                stream.seek(page * 4096)
                stream.write(data)
        with disk.open('rb') as stream:
            if len(list(packed_ramdisk.data_ranges(stream, 2 << 20))) < 2:
                self.skipTest('the filesystem of the test directory reports no holes')
        with patch('builtins.open', functools.partial(builtins.open, buffering=128 << 10)):
            count, present, _ = system_disk.store_image(disk, self.root / 'disk.sparse', 4 << 20)
        _, blocks, _ = self.decode(self.root / 'disk.sparse')
        self.assertEqual((count, present), (512, len(pages)))
        self.assertEqual({b - 2: data for b, data in blocks.items() if b >= 2}, pages)

    def test_store_pages_is_the_largest_whole_mib_disk_that_fits(self):
        for partition in (237271756800, 106255253504, 70 << 30):
            with self.subTest(partition=partition):
                blocks, pages = partition // 4096, system_disk.store_pages(partition)
                self.assertEqual(pages % 256, 0)
                self.assertLessEqual(1 + -(-pages // 32768) + pages, blocks)
                self.assertGreater(1 + -(-(pages + 256) // 32768) + pages + 256, blocks)


class ScopedKeysAndInputVerificationTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def test_graphics_are_built_again_for_another_container_or_turnipmetal(self):
        repo = cloned_repo(self.root, ['pins', 'tools'])
        build = runpy.run_path(str(repo / 'tools/build'))
        out, inputs, built = self.root / 'out', self.root / 'inputs', []

        def turnipmetal_build(program, _, work, *arguments):
            built.append(program)
            (work / 'TurnipMetal.bundle').mkdir(parents=True, exist_ok=True)

        def graphics_compile(output, *_):
            for name in ('adreno-firmware', 'erhai-metal-probe'):
                (output / 'graphics' / name).write_bytes(b'linked')

        def graphics():
            with patch.dict(build['graphics'].__globals__, run=turnipmetal_build, graphics_compile=graphics_compile,
                            graphics_image=lambda *_, **__: 'sha256:' + '1' * 64, ensure_mac_sdk=lambda *_: self.root,
                            turnipmetal_source=lambda *_: self.root), patch.dict(os.environ):
                os.environ.pop('TURNIPMETAL_DIR', None)
                build['graphics'](out, inputs)
            return len(built)

        out.mkdir()
        self.assertEqual([graphics(), graphics()], [1, 1])
        shutil.rmtree(out / 'graphics')
        self.assertEqual(graphics(), 1)
        with patch.dict(build['PIN']['container'], image='erhai-macos-build:' + 'a' * 16):
            self.assertEqual([graphics(), graphics()], [2, 2])
        pin = repo / 'pins/turnipmetal.lock.toml'
        pin.write_text(re.sub('commit = ".*"', f'commit = "{"2" * 40}"', pin.read_text()))
        self.assertEqual([graphics(), graphics()], [3, 3])

    def test_a_local_turnipmetal_stands_in_keys_as_its_content(self):
        local = self.root / 'TurnipMetal'
        local.mkdir()
        (local / '.gitignore').write_text('build/\n')
        subprocess.run(['git', 'init', '-q', local], check=True)
        header = local / 'gpu_abi.h'
        header.write_text('1\n')

        def versions():
            with patch.dict(os.environ, TURNIPMETAL_DIR=str(local)):
                build = runpy.run_path(str(REPO / 'tools/build'))
                return build['graphics_version'](), build['gpu_version'](), build['display_version']()

        before = versions()
        (local / 'build').mkdir()
        (local / 'build/product').write_text('')
        self.assertEqual(versions(), before)
        header.write_text('2\n')
        self.assertTrue(all(new != old for new, old in zip(versions(), before)))

    def test_desktop_recipe_changes_invalidate_userland(self):
        repo = cloned_repo(self.root, ['tools'])
        versions = {
            name: runpy.run_path(str(repo / f'tools/build-support/{name}.py'))['version']
            for name in ('utilities', 'rotate', 'krunkit')
        }
        before = {name: version() for name, version in versions.items()}
        for name in versions:
            recipe = repo / f'tools/build-support/{name}.py'
            recipe.write_bytes(recipe.read_bytes() + b'\n')
        after = {name: version() for name, version in versions.items()}
        for name in versions:
            self.assertNotEqual(after[name], before[name])

    def test_board_toml_scoping_for_shared_and_board_drivers(self):
        repo = cloned_repo(self.root, ['boards', 'image', 'tools'])
        board_path = repo / 'boards/erhai/board.toml'
        original = board_path.read_text()
        build_mod = runpy.run_path(str(repo / 'tools/build'))

        def snap():
            return {
                'graphics': build_mod['graphics_version'](),
                'torch': build_mod['extra_version']('torch'),
                'dp': build_mod['extra_version']('dp'),
                'camera': build_mod['extra_version']('camera'),
                'thermal': build_mod['thermal_version'](),
                'display': build_mod['display_version'](),
                'touch': build_mod['board_driver_version']('touch'),
            }

        base = snap()

        # 1. Changing [thermal] affects thermal and the board's own drivers, which are keyed by the whole file.
        board_path.write_text(original.replace('settle_us = 200', 'settle_us = 250'))
        s = snap()
        self.assertNotEqual(s['thermal'], base['thermal'])
        self.assertNotEqual(s['touch'], base['touch'])
        for k in ('graphics', 'torch', 'dp', 'camera', 'display'):
            self.assertEqual(s[k], base[k], f'{k} unexpectedly changed on [thermal] edit')

        # 2. Changing [display.backlight] affects the display drivers, not graphics.
        board_path.write_text(original.replace('default_level = 913', 'default_level = 900'))
        s = snap()
        self.assertNotEqual(s['display'], base['display'])
        for k in ('graphics', 'torch', 'dp', 'camera'):
            self.assertEqual(s[k], base[k], f'{k} unexpectedly changed on [display.backlight] edit')

        # 3. Changing [display.panel] active affects touch, not graphics/torch/dp/camera.
        board_path.write_text(original.replace('active = [3392, 2400]', 'active = [3200, 2000]'))
        s = snap()
        self.assertNotEqual(s['touch'], base['touch'])
        for k in ('graphics', 'torch', 'dp', 'camera'):
            self.assertEqual(s[k], base[k], f'{k} unexpectedly changed on [display.panel] active edit')

        # 4. Changing [camera] affects camera, not graphics/torch/dp.
        board_path.write_text(original.replace('mclk_gpio = 90', 'mclk_gpio = 91'))
        s = snap()
        self.assertNotEqual(s['camera'], base['camera'])
        for k in ('graphics', 'torch', 'dp', 'thermal'):
            self.assertEqual(s[k], base[k], f'{k} unexpectedly changed on [camera] edit')

        # 5. Changing [desktop] keyboard types rebuilds the Data seed, which carries them.
        desktop_mod = runpy.run_path(str(repo / 'tools/build-support/desktop.py'))
        profile = self.root / 'profile.toml'
        profile.write_text('[settings]\nuser = "erhai"\n')
        board_path.write_text(original)
        base_data = desktop_mod['_recipe_volume_digests'](profile)['Data']
        board_path.write_text(original.replace('"14441-8921-0" = 40', '"14441-8921-0" = 41'))
        self.assertNotEqual(desktop_mod['_recipe_volume_digests'](profile)['Data'], base_data)

        # 6. Changing [display.hidpi] affects the display drivers and the project image's display override, not the Data seed.
        desktop_mod = runpy.run_path(str(repo / 'tools/build-support/desktop.py'))
        profile = self.root / 'profile.toml'

        def recipe_digests():
            source, path = desktop_mod['display_override'](self.root)
            profile.write_text('[settings]\nuser = "erhai"\n\n[[file]]\n'
                               f'source = {json.dumps(str(source))}\npath = {json.dumps(path)}\nvolume = "Project"\n')
            return desktop_mod['_recipe_volume_digests'](profile)

        board_path.write_text(original)
        base_digests = recipe_digests()
        override = plistlib.loads((self.root / 'display-override.plist').read_bytes())
        modes = override['scale-resolutions']
        self.assertEqual([struct.unpack('>II', m) for m in modes],
                         [(3816, 2700), (3392, 2400), (2968, 2100), (2544, 1800), (2120, 1500)])
        self.assertEqual((override['DisplayRedPointX'], override['DisplayRedPointY']), (0.680, 0.320))
        self.assertEqual((override['DisplayGreenPointX'], override['DisplayGreenPointY']), (0.265, 0.690))
        self.assertEqual((override['DisplayBluePointX'], override['DisplayBluePointY']), (0.150, 0.060))
        self.assertEqual((override['DisplayWhitePointX'], override['DisplayWhitePointY']), (0.3127, 0.3290))
        board_path.write_text(original.replace('red = [0.680, 0.320]', 'red = [0.679, 0.320]'))
        s = snap()
        digests = recipe_digests()
        self.assertEqual(plistlib.loads((self.root / 'display-override.plist').read_bytes())['DisplayRedPointX'], 0.679)
        self.assertNotEqual(s['display'], base['display'])
        self.assertNotEqual(digests['Project'], base_digests['Project'])
        self.assertEqual(digests['Data'], base_digests['Data'])
        board_path.write_text(original.replace('[1908, 1350], ', ''))
        s = snap()
        digests = recipe_digests()
        self.assertNotEqual(s['display'], base['display'])
        self.assertNotEqual(digests['Project'], base_digests['Project'])
        self.assertEqual(digests['Data'], base_digests['Data'])
        for k in ('graphics', 'torch', 'dp', 'camera', 'thermal'):
            self.assertEqual(s[k], base[k], f'{k} unexpectedly changed on [display.hidpi] edit')

    def test_disk_cache_key_hashes_whole_build_volumes_without_changing_root_identity(self):
        repo = cloned_repo(self.root, ['image', 'tools', 'pins', 'boards'])
        vol_mod = runpy.run_path(str(repo / 'tools/build-support/volumes.py'))
        tools = tomllib.loads((repo / 'pins/image-tools.lock.toml').read_text())
        with patch.object(root_inputs, 'REPO', repo):
            id0 = root_inputs.identity(False)
            key0 = vol_mod['disk_cache_key'](id0, 'd' * 64, 102400, tools)
            bv = repo / 'image/build_volumes.py'
            bv.write_text(bv.read_text().replace('return max(64, (content * 4 // 3 >> 20) + 32)',
                                                 'return max(64, (content * 4 // 3 >> 20) + 33)'))
            id1 = root_inputs.identity(False)
            key1 = vol_mod['disk_cache_key'](id1, 'd' * 64, 102400, tools)
        # root_identity stays untouched (upgrade compatibility), while the disk's cache key changes.
        self.assertEqual(id0, id1)
        self.assertNotEqual(key0, key1)
        self.assertNotEqual(key0, vol_mod['disk_cache_key'](id0, 'd' * 64, 204800, tools))

    def test_disabled_jobs_invalidates_data_and_disk_but_not_root_identity(self):
        repo = cloned_repo(self.root, ['image', 'tools'])
        desktop = runpy.run_path(str(repo / 'tools/build-support/desktop.py'))
        volumes = runpy.run_path(str(repo / 'tools/build-support/volumes.py'))
        tools = tomllib.loads((repo / 'pins/image-tools.lock.toml').read_text())
        profile = self.root / 'profile.toml'
        profile.write_text('')

        def snapshot():
            seed = runpy.run_path(str(repo / 'image/seed_settings.py'))
            data = desktop['_recipe_volume_digests'](profile)['Data']
            identity = root_inputs.identity(False)
            disk = volumes['disk_cache_key'](identity, data, 102400, tools)
            return seed['launchd_overrides'](None), data, disk, identity

        with patch.object(root_inputs, 'REPO', repo):
            plist0, data0, disk0, identity0 = snapshot()
            jobs = repo / 'image/disabled-jobs'
            jobs.write_text(jobs.read_text() + '\norg.example.integration.fixture\n')
            plist1, data1, disk1, identity1 = snapshot()
        self.assertNotEqual(plist0, plist1)
        self.assertNotEqual(data0, data1)
        self.assertNotEqual(disk0, disk1)
        self.assertEqual(identity0, identity1)

    def test_recipe_file_owner_and_mode_invalidate_the_volume(self):
        desktop = runpy.run_path(str(REPO / 'tools/build-support/desktop.py'))
        source = self.root / 'file'
        source.write_text('x')
        source.chmod(0o644)
        profile = self.root / 'profile.toml'

        def data(extra=''):
            profile.write_text(f'[[file]]\nsource = {json.dumps(str(source))}\npath = "f"\nvolume = "Data"\n{extra}')
            return desktop['_recipe_volume_digests'](profile)['Data']

        base = data()
        self.assertNotEqual(data('uid = 501\n'), base)
        self.assertNotEqual(data('gid = 20\n'), base)
        source.chmod(0o755)
        self.assertNotEqual(data(), base)

    def test_volume_group_uuid_is_the_same_on_board_disk_and_kernel(self):
        # The System and Data volume group's UUID is written three times: the board's /chosen/boot-uuid (kern.bootuuid for
        # launchd's libignition), image/build_volumes.py UUID['Data'] (the Data volume, whose UUID the group takes) and the
        # kernel's XNU_OWNER_DATA_VOLUME_UUID (imported patch droidvm/0008, the Data volume the kernel mounts). The two
        # outside the board carry no cross-reference: build_volumes.py's bytes key the Data seed, so an edit there rebuilds
        # the system disk, and the imported patch is not edited.
        board = tomllib.loads((REPO / 'boards/erhai/board.toml').read_text())['adt']['chosen']['string']['boot-uuid']
        uuid = next(node.value for node in ast.parse((REPO / 'image/build_volumes.py').read_text()).body
                    if isinstance(node, ast.Assign) and getattr(node.targets[0], 'id', None) == 'UUID')
        disk = next(v.value for k, v in zip(uuid.keys, uuid.values) if getattr(k, 'value', None) == 'Data')
        version = tomllib.loads((REPO / 'pins/kernel.lock.toml').read_text())['xnu']['version']
        kernel = [line.split('"')[1] for patch_file in sorted((REPO / 'kernel/patches' / version).rglob('*.patch'))
                  for line in patch_file.read_text(errors='replace').splitlines()
                  if line.startswith('+#define XNU_OWNER_DATA_VOLUME_UUID ')]
        self.assertEqual({board, disk, *kernel}, {board}, (board, disk, kernel))

    def test_kernel_toolchain_change_disallows_incremental_build(self):
        repo = cloned_repo(self.root, ['tools', 'pins', 'kernel'])
        build_mod = runpy.run_path(str(repo / 'tools/build'))
        out = self.root / 'out'
        builder = out / 'builder'
        (builder / 'toolchains/linux').mkdir(parents=True)
        (builder / 'out/k27/xnu/.git').mkdir(parents=True)
        mach = builder / 'out/x12377/build/xnu/native-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf'
        mach.parent.mkdir(parents=True)
        mach.write_bytes(b'mach')
        # Without toolchain stamp -> not eligible for incremental build.
        self.assertFalse(build_mod['has_local_kernel_tree'](out))
        tc_stamp = builder / 'out/k27/kernel.toolchain.sha256'
        tc_stamp.write_text(build_mod['kernel_toolchain_version']())
        self.assertTrue(build_mod['has_local_kernel_tree'](out))
        # Bumping [kdk] changes kernel_toolchain_version() -> forces fresh build instead of incremental.
        build_mod['PIN']['kdk']['sha256'] = '0' * 64
        self.assertFalse(build_mod['has_local_kernel_tree'](out))

    def test_ensure_mac_sdk_verifies_pin_and_links_without_copying(self):
        build_mod = runpy.run_path(str(REPO / 'tools/build'))
        inputs = self.root / 'inputs'
        out = self.root / 'out'
        inputs.mkdir()
        out.mkdir()

        sdk_in = inputs / 'MacOSX26.1.sdk'
        sdk_in.mkdir()
        (sdk_in / 'SDKSettings.json').write_bytes(b'v1')
        (sdk_in / 'marker.txt').write_text('v1')
        build_mod['PIN']['mac_sdk'] = {
            'directory': 'MacOSX26.1.sdk',
            'settings_sha256': hashlib.sha256(b'v1').hexdigest(),
        }
        staged_sdk = build_mod['ensure_mac_sdk'](out, inputs)
        self.assertEqual(staged_sdk, sdk_in.resolve())
        self.assertTrue((out / 'driver-inputs/MacOSX26.1.sdk').is_symlink())
        self.assertEqual((staged_sdk / 'marker.txt').read_text(), 'v1')
        # Wrong settings_sha256 is rejected immediately.
        (sdk_in / 'SDKSettings.json').write_bytes(b'v2')
        with self.assertRaises(SystemExit):
            build_mod['ensure_mac_sdk'](out, inputs)
        build_mod['PIN']['mac_sdk']['settings_sha256'] = hashlib.sha256(b'v2').hexdigest()
        staged_sdk2 = build_mod['ensure_mac_sdk'](out, inputs)
        self.assertEqual(staged_sdk2, sdk_in.resolve())

    def test_checkout_failed_fetch_leaves_nothing_at_destination(self):
        build_mod = runpy.run_path(str(REPO / 'tools/build'))
        upstream = self.root / 'upstream'
        subprocess.run(['git', 'init', '-q', upstream], check=True)
        (upstream / 'a.txt').write_text('pinned')
        subprocess.run(['git', '-C', upstream, 'add', 'a.txt'], check=True)
        subprocess.run(['git', '-C', upstream, '-c', 'user.name=t', '-c', 'user.email=t@t',
                        'commit', '-q', '-m', 'pin'], check=True)
        commit = subprocess.check_output(['git', '-C', upstream, 'rev-parse', 'HEAD'], text=True).strip()
        inputs = self.root / 'inputs'
        destination = self.root / 'sources/drivers/Lib'
        # The remote is unreachable: the fetch fails and must not leave an empty repository behind.
        unreachable = {'url': str(self.root / 'missing'), 'commit': commit, 'path': 'drivers/Lib'}
        with self.assertRaises(subprocess.CalledProcessError):
            build_mod['checkout']('Lib', unreachable, inputs, destination)
        self.assertFalse(destination.exists())
        # The next run, with the remote back, checks out the pin.
        build_mod['checkout']('Lib', dict(unreachable, url=f'file://{upstream}'), inputs, destination)
        self.assertEqual((destination / 'a.txt').read_text(), 'pinned')
        self.assertFalse(destination.with_name('Lib.partial').exists())
        build_mod['checkout']('Lib', dict(unreachable, url=f'file://{upstream}'), inputs, destination)

    def test_boot_arg_replaces_a_default_or_appends(self):
        build_mod = runpy.run_path(str(REPO / 'tools/build'))
        merge, valid = build_mod['merge_boot_args'], build_mod['BOOT_ARG'].fullmatch
        with patch('sys.stdout', io.StringIO()):
            self.assertEqual(merge('-v erhai-reset-after=900 a=1', ['erhai-reset-after=600', 'erhai-panic-test=1', '-v']),
                             '-v erhai-reset-after=600 a=1 erhai-panic-test=1')
        self.assertTrue(valid('erhai-reset-cause-sdam=0x6e') and valid('-v') and valid('a=b,c/d:e'))
        self.assertFalse(valid('a b') or valid('a="b"') or valid("a='b'") or valid('') or valid('a='))

    def test_release_boot_args_leave_the_debug_channel_to_the_boot_menu(self):
        # XNU takes the first value of an argument: one in BOOT.BIN would win over the menu's.
        build_mod = runpy.run_path(str(REPO / 'tools/build'))
        debug = runpy.run_path(str(REPO / 'boot/menu/config.py'))['DEBUG_ARGS'].split()
        keys = {token.split('=', 1)[0] for token in debug}
        with tempfile.TemporaryDirectory() as tmp:
            for data, reset_after in ((True, 0), (True, 300), (False, 300)):
                with self.subTest(data=data, reset_after=reset_after):
                    release = build_mod['boot_arguments'](Path(tmp), data, False, reset_after).split()
                    self.assertFalse([t for t in release if t.split('=', 1)[0] in keys])
                    development = build_mod['boot_arguments'](Path(tmp), data, True, reset_after).split()
                    self.assertEqual([t for t in development if t.split('=', 1)[0] in keys], debug)

    def test_drivers_py_drops_removed_legacy_cli_and_groups(self):
        source = (REPO / 'tools/build-support/drivers.py').read_text()
        for removed in ('--gpu-only', '--storage-only', '--sdk-headers-only', '--persistent-data',
                        'def main(', "'sdk-headers'", "'display-abi'"):
            self.assertNotIn(removed, source, f'drivers.py still contains removed code {removed!r}')

    def test_keys_count_what_a_build_reads(self):
        # A clone that ran the host tests holds their ignored outputs and must still match a prebuilt release.
        copied = ['tools', 'drivers', 'userland', 'boot', 'boards', 'firmware', 'kernel', 'pins']
        repo = cloned_repo(self.root, copied)

        def keys():
            build = runpy.run_path(str(repo / 'tools/build'))
            prebuilt = runpy.run_path(str(repo / 'tools/build-support/prebuilt.py'))
            return {**prebuilt['expected_components'](build),
                    'collection': build['collection_link_version'](False, '0' * 64, build['driver_versions']())}

        before = keys()
        # What git tracks for people and for the host tests is in no build.
        for path in [p for folder in copied for p in (repo / folder).rglob('*') if p.is_file() and p.name != 'NOTICE.md'
                     and (p.suffix in ('.md', '.license') or 'tests' in p.relative_to(repo).parts)]:
            path.write_bytes(path.read_bytes() + b'\n')
        self.assertEqual(keys(), before)
        ignored = [repo / 'drivers/soc/gpu/Sm8750Gpu/adreno830/build/Sm8750Gpu.json',
                   repo / 'drivers/soc/usb/host/tooling/k27/__pycache__/xhci-abi.cpython-312.pyc',
                   repo / 'drivers/common/include/__pycache__/stale.h']
        for path in ignored:
            path.parent.mkdir(exist_ok=True)
            path.write_text('{}')
        self.assertEqual(keys(), before)

        source = repo / 'drivers/soc/gpu/Sm8750Gpu/adreno830/A830Cp.cpp'
        source.write_text(source.read_text() + '\n')
        edited = keys()
        self.assertNotEqual(edited['drivers']['gpu'], before['drivers']['gpu'])
        self.assertNotEqual(edited['collection'], before['collection'])
        # A new file is a source before it is committed.
        (repo / 'drivers/soc/gpu/Sm8750Gpu/adreno830/A830New.h').write_text('#pragma once\n')
        self.assertNotEqual(keys()['drivers']['gpu'], edited['drivers']['gpu'])

    def test_usb_key_tracks_the_device_and_host_trees(self):
        repo = cloned_repo(self.root, ['tools', 'drivers'])
        build_mod = runpy.run_path(str(repo / 'tools/build'))
        u0 = build_mod['usb_version']()
        for rel in (
            'drivers/soc/usb/Sm8750Dwc3/Sm8750Dwc3.cpp',
            'drivers/common/irq/Sm8750Irq.h',
            'drivers/soc/usb/host/Sm8750UsbHost/Sm8750UsbHost.cpp',
            'drivers/soc/usb/host/tooling/k27/xhci-abi.py',
            'drivers/soc/power/UsbcWake.h',
        ):
            p = repo / rel
            orig = p.read_text()
            p.write_text(orig + '\n')
            self.assertNotEqual(build_mod['usb_version'](), u0, f'{rel} did not invalidate usb_version()')
            p.write_text(orig)

    def test_touch_key_tracks_board_header_script(self):
        repo = cloned_repo(self.root, ['tools', 'drivers'])
        build_mod = runpy.run_path(str(repo / 'tools/build'))
        t0 = build_mod['board_driver_version']('touch')
        p = repo / 'drivers/common/touch/board-header.py'
        p.write_text(p.read_text() + '\n# touch test\n')
        self.assertNotEqual(build_mod['board_driver_version']('touch'), t0)

    def test_sensors_key_tracks_sources(self):
        repo = cloned_repo(self.root, ['tools', 'drivers'])
        build_mod = runpy.run_path(str(repo / 'tools/build'))
        s0 = build_mod['sensors_version']()
        p = repo / 'drivers/soc/sensors/Sm8750Sensors/Sm8750Sensors.cpp'
        p.write_text(p.read_text() + '\n')
        self.assertNotEqual(build_mod['sensors_version'](), s0)

    def test_smmu_header_invalidates_driver_keys(self):
        repo = cloned_repo(self.root, ['tools', 'drivers'])
        build_mod = runpy.run_path(str(repo / 'tools/build'))
        u0 = build_mod['usb_version']()
        st0 = build_mod['storage_version']()
        p = repo / 'drivers/common/smmu/DramStage1.h'
        p.write_text(p.read_text() + '\n// smmu test\n')
        self.assertNotEqual(build_mod['usb_version'](), u0)
        self.assertNotEqual(build_mod['storage_version'](), st0)

    def test_bluetooth_key_tracks_sources(self):
        repo = cloned_repo(self.root, ['tools', 'drivers', 'pins'])
        build_mod = runpy.run_path(str(repo / 'tools/build'))
        b0 = build_mod['bluetooth_version']()
        for rel in (
            'drivers/soc/bluetooth/ErhaiBtHciShim.h',
            'drivers/soc/bluetooth/Sm8750Bluetooth.cpp',
            'pins/kernel.lock.toml',
        ):
            p = repo / rel
            orig = p.read_text()
            p.write_text(orig + '\n')
            self.assertNotEqual(build_mod['bluetooth_version'](), b0, f'{rel} did not invalidate bluetooth_version()')
            p.write_text(orig)

    def test_video_key_tracks_sources(self):
        repo = cloned_repo(self.root, ['tools', 'drivers'])
        build_mod = runpy.run_path(str(repo / 'tools/build'))
        v0 = build_mod['video_version']()
        for rel in (
            'drivers/soc/video/Sm8750Video.cpp',
            'drivers/soc/video/VideoSession.h',
            'drivers/soc/video/vt/Sm8750VideoVTHost.cpp',
        ):
            p = repo / rel
            orig = p.read_text()
            p.write_text(orig + '\n')
            self.assertNotEqual(build_mod['video_version'](), v0, f'{rel} did not invalidate video_version()')
            p.write_text(orig)

    def test_utility_objects_have_distinct_paths(self):
        util = runpy.run_path(str(REPO / 'tools/build-support/utilities.py'))
        # Flattening directories and appending a disambiguator on collision
        # can itself collide with an existing source name.
        sources = ('2-a__b.c', 'a/b.c', 'a__b.c', 'b/b.c', 'b.c', 'b.m')
        objects = util['_object_paths'](self.root, 'multi', sources)
        self.assertEqual(len(objects), len(sources))
        self.assertEqual(len(set(objects)), len(sources))
        self.assertTrue(set(objects).isdisjoint(util['_object_paths'](self.root, 'other', sources)))

    def test_userland_keys_track_their_inputs(self):
        repo = cloned_repo(self.root, ['boards', 'tools', 'userland', 'drivers', 'VERSION'])
        self.assertFalse((repo / 'tools/build-support/bluetooth.py').exists())
        for script in [repo / 'tools/build', *sorted((repo / 'tools/build-support').glob('*.py'))]:
            self.assertNotIn('bluetooth-user', script.read_text(), f'{script.name} still references bluetooth-user')
        util = runpy.run_path(str(repo / 'tools/build-support/utilities.py'))
        wifi = runpy.run_path(str(repo / 'tools/build-support/wifi.py'))
        rot = runpy.run_path(str(repo / 'tools/build-support/rotate.py'))

        u0 = util['version']()
        w0 = wifi['artifacts_version']()
        r0 = rot['version']()
        self.assertEqual(len(u0), 64)
        self.assertEqual(len(w0), 64)
        self.assertEqual(len(r0), 64)
        self.assertIn('usr/local/libexec/erhai-osk', util['REQUIRED'])
        self.assertIn('Library/LaunchAgents/org.erhai.osk.plist', util['REQUIRED'])
        self.assertIn('Library/LaunchAgents/org.erhai.touchkeyboard.plist', util['REQUIRED'])
        self.assertIn('Library/Input Methods/ErhaiTouchKeyboard.app/Contents/MacOS/ErhaiTouchKeyboard', util['BINARIES'])
        self.assertIn('usr/local/libexec/erhai-panel-rate', util['REQUIRED'])
        self.assertIn('Library/LaunchAgents/org.erhai.panel-rate.plist', util['REQUIRED'])
        self.assertIn('usr/local/libexec/erhai-thermald', util['BINARIES'])
        self.assertIn('usr/local/libexec/erhai-thermald', util['REQUIRED'])
        self.assertIn('Library/LaunchDaemons/org.erhai.thermald.plist', util['REQUIRED'])
        self.assertIn('Applications/ErhaiStatus.app/Contents/MacOS/ErhaiStatus', util['BINARIES'])
        self.assertIn('Applications/ErhaiStatus.app/Contents/MacOS/ErhaiStatus', util['REQUIRED'])
        self.assertIn('usr/local/bin/erhai-torch', util['BINARIES'])
        self.assertIn('usr/local/bin/erhai-torch', util['REQUIRED'])
        self.assertNotIn('usr/local/bin/sm8750-torch', util['BINARIES'])
        self.assertNotIn('Library/LaunchAgents/org.erhai.status.plist', util['REQUIRED'])
        self.assertIn('usr/local/bin/erhai-bt-probe', util['DEV_BINARIES'])
        self.assertIn('usr/local/bin/erhai-bt-probe', util['REQUIRED'])
        self.assertNotIn('usr/local/bin/erhai-bt-probe', util['BINARIES'])
        self.assertIn('usr/local/bin/erhai-abi-probe', util['DEV_BINARIES'])
        self.assertIn('usr/local/bin/erhai-abi-probe', util['REQUIRED'])
        self.assertNotIn('usr/local/bin/erhai-abi-probe', util['BINARIES'])

        # Utilities track userland sources (including usb-shell patch, osk, bt-probe and abi-probe), camera ABI headers, the video
        # driver's decoder list, and VERSION.
        for rel in (
            'userland/torch/erhai-torch.c',
            'userland/npu/erhai-npu.c',
            'userland/npu/mobilenetv2_ref.c',
            'userland/npu/mobilenetv2_ref.h',
            'userland/npu/hexagon/sm8750_htp_model.h',
            'drivers/common/include/Sm8750CdspContract.h',
            'userland/usb-shell/sm8750-usb-shell.c',
            'userland/osk/erhai-osk.m',
            'userland/osk/TouchKeyboard.m',
            'userland/thermald/erhai-thermald.m',
            'userland/thermald/build.py',
            'userland/bt-probe/erhai-bt-probe.m',
            'userland/bt-probe/build.py',
            'userland/abi-probe/erhai-abi-probe.c',
            'userland/video-service/build.py',
            'drivers/soc/camera/Sm8750CameraABI.h',
            'drivers/board/erhai/camera/CameraOptics.h',
            'drivers/soc/video/vt/Sm8750VideoCaps.h',
            'drivers/soc/video/vt/Sm8750VideoVTContract.h',
        ):
            p = repo / rel
            orig = p.read_text()
            p.write_text(orig + '\n')
            self.assertNotEqual(util['version'](), u0, f'{rel} did not invalidate utilities.version()')
            p.write_text(orig)
        self.assertEqual(util['version'](), u0)

        # Wi-Fi userland tracks wifi-services and [wifi.firmware], ignores unrelated [thermal].
        board_path = repo / 'boards/erhai/board.toml'
        orig_board = board_path.read_text()
        board_path.write_text(orig_board.replace('settle_us = 200', 'settle_us = 250'))
        self.assertEqual(wifi['artifacts_version'](), w0)
        board_path.write_text(orig_board)
        (repo / 'userland/wifi-services/firmware.c').write_text(
            (repo / 'userland/wifi-services/firmware.c').read_text() + '\n/* test */\n')
        self.assertNotEqual(wifi['artifacts_version'](), w0)

        # Rotate tracks its in-tree sources.
        source = repo / 'drivers/soc/sensors/Sm8750Rotate/daemon/sm8750-rotated.m'
        source.write_text(source.read_text() + '\n')
        self.assertNotEqual(rot['version'](), r0)

        # krunkit tracks the library and the patches libkrun and its firmware are built with.
        krunkit = runpy.run_path(str(repo / 'tools/build-support/krunkit.py'))['version']
        for source in (repo / 'userland/virt/gunyah/src/lib.rs', *sorted((repo / 'userland/virt/patches').glob('*/*.patch'))):
            before = krunkit()
            source.write_text(source.read_text() + '\n')
            self.assertNotEqual(krunkit(), before, source.name)

    def test_a_program_names_only_moved_files_that_keep_a_link(self):
        relocate = runpy.run_path(str(REPO / 'tools/build-support/desktop.py'))['relocate']
        program = self.root / 'program'
        for named, link in (('usr/local/lib/library.dylib', True), ('usr/local/libexec/helper', False)):
            program.write_bytes(b'\xcf\xfa\xed\xfe/' + named.encode())
            files = [dict(source=str(program), path=path, volume='Project', mode=0o755) for path in ('usr/local/bin/program', named)]
            with self.subTest(named):
                if link:
                    relocate(files, self.root / 'work')
                    self.assertEqual([f['path'] for f in files if f['volume'] == 'Data'], ['usr/local/bin/program', named])
                else:
                    self.assertRaisesRegex(ValueError, 'change its source', relocate, files, self.root / 'work')

    def test_wifi_firmware_of_each_model(self):
        wifi = runpy.run_path(str(REPO / 'tools/build-support/wifi.py'))
        base = {f['name']: f for f in wifi['firmware']()}
        self.assertEqual(wifi['firmware']('opd2409'), wifi['firmware']())
        own = {f['name']: f for f in wifi['firmware']('opd2415')}
        self.assertEqual(own['bdwlan.elf']['path'], 'opd2415/bdwlan.elf')
        self.assertNotEqual(own['bdwlan.elf']['sha256'], base['bdwlan.elf']['sha256'])
        self.assertEqual({n: f for n, f in own.items() if n != 'bdwlan.elf'},
                         {n: f for n, f in base.items() if n != 'bdwlan.elf'})
        for model in (None, 'opd2415'):
            root = self.root / f'wifi-{model}'
            wifi['place_firmware'](root, model)
            for f in wifi['firmware'](model):
                data = (root / 'Library/Firmware/WCN7860' / f['name']).read_bytes()
                self.assertEqual(hashlib.sha256(data).hexdigest(), f['sha256'])

    def test_project_identity_version_is_date_stable(self):
        identity = runpy.run_path(str(REPO / 'tools/project_identity.py'))
        d1 = self.root / 'id1'
        d2 = self.root / 'id2'
        v1 = (identity['stage'](d1) / 'VERSION').read_text()
        v2 = (identity['stage'](d2) / 'VERSION').read_text()
        self.assertEqual(v1, v2)
        self.assertRegex(v1, r'built=\d{4}-\d{2}-\d{2}\n$')

    def test_project_identity_drops_files_of_an_earlier_stage(self):
        identity = runpy.run_path(str(REPO / 'tools/project_identity.py'))
        root = self.root / 'identity'
        stale = identity['stage'](root) / 'components/drivers/removed/LICENSE'
        stale.parent.mkdir(parents=True)
        stale.write_text('a licence of a tree since removed\n')
        identity['stage'](root)
        self.assertFalse(stale.exists())

    def test_storage_key_tracks_platform_keystore(self):
        repo = cloned_repo(self.root, ['tools', 'drivers', 'pins'])
        build_mod = runpy.run_path(str(repo / 'tools/build'))
        st0 = build_mod['storage_version']()
        for rel in (
            'drivers/common/platform/KeyStoreStandIn.cpp',
            'drivers/common/platform/ARMPlatformStandIn.json',
            'drivers/common/crypto/SoftwareAES.json',
            'drivers/common/crypto/NativeAES.cpp',
        ):
            p = repo / rel
            orig = p.read_text()
            p.write_text(orig + '\n')
            self.assertNotEqual(build_mod['storage_version'](), st0, f'{rel} did not invalidate storage_version()')
            p.write_text(orig)
        self.assertEqual(build_mod['storage_version'](), st0)

    def test_boot_manager_firmware_and_mailbox_keys_track_inputs(self):
        repo = cloned_repo(self.root, ['boards', 'boot', 'drivers', 'firmware', 'image', 'pins', 'tools'])
        build_mod = runpy.run_path(str(repo / 'tools/build'))
        util_mod = runpy.run_path(str(repo / 'tools/build-support/utilities.py'))
        col_mod = runpy.run_path(str(repo / 'tools/build-support/collection.py'))
        desk_mod = runpy.run_path(str(repo / 'tools/build-support/desktop.py'))
        vol_mod = runpy.run_path(str(repo / 'tools/build-support/volumes.py'))
        kc_mod = runpy.run_path(str(repo / 'tools/boot-build-kc.py'))

        fw0_ram = build_mod['firmware_version'](False)
        fw0_esp = build_mod['firmware_version'](True)
        st0 = build_mod['storage_version']()
        u0 = util_mod['version']()
        self.assertNotEqual(fw0_ram, fw0_esp)
        self.assertIn('ErhaiBootMailbox', col_mod['MODULES'])
        self.assertIn('usr/local/bin/boot-switch', util_mod['BINARIES'])
        self.assertIn('usr/local/bin/boot-switch', util_mod['REQUIRED'])
        for persistent in (False, True):
            art_names = [rel for rel, _ in build_mod['_driver_artifacts'](self.root / 'out', 'storage', persistent)]
            self.assertIn('native-kexts/ErhaiBootMailbox', art_names)
            self.assertIn('native-kexts/ErhaiBootMailbox.json', art_names)

        shared_fw_files = [
            'pins/firmware.lock.toml',
            'boot/stage0/handoff.h',
            'boot/darwin/Handoff.h',
            'boot/darwin/DarwinLoader.c',
            'boot/darwin/DarwinLoader.inf',
            'boot/darwin/DarwinBundle.c',
            'boot/darwin/DarwinBundle.h',
            'boot/darwin/ErhaiMemoryFdt.h',
            'boot/darwin/ErhaiMemoryFdt.c',
            'firmware/erhai/RtPropertiesLib.c',
            'firmware/erhai/RtPropertiesLib.inf',
            'tools/fw-prepare-diagnostic.py',
            'tools/boot-stage-darwin.py',
            'tools/fw-compile-diagnostic.sh',
            'tools/erhai-memory.py',
            *(p.relative_to(repo).as_posix() for p in sorted((repo / 'firmware/boot-manager').iterdir())
              if p.is_file() and p.suffix in ('.c', '.h', '.inf', '.patch')),
            'firmware/boot-manager/generated/PickerAssets.h',
            'firmware/vendor/erhai/novatek/nt36536-xn242.bin',
            'drivers/common/touch/TouchSpiTiming.h',
            'drivers/common/touch/TouchSpiTlmm.h',
            'drivers/board/erhai/touch/Nt36536Protocol.h',
        ]
        for rel in shared_fw_files:
            p = repo / rel
            orig = p.read_bytes()
            p.write_bytes(orig + b'\n')
            self.assertNotEqual(build_mod['firmware_version'](False), fw0_ram, f'{rel} missed in RAM firmware key')
            self.assertNotEqual(build_mod['firmware_version'](True), fw0_esp, f'{rel} missed in ESP firmware key')
            p.write_bytes(orig)

        esp_only_files = [
            'tools/uefi-ufs-stage.py',
            *(p.relative_to(repo).as_posix() for p in sorted((repo / 'firmware/ufs-loader').iterdir())
              if p.is_file() and p.suffix in ('.c', '.cpp', '.h', '.inf')),
        ]
        for rel in esp_only_files:
            p = repo / rel
            orig = p.read_bytes()
            p.write_bytes(orig + b'\n')
            self.assertEqual(build_mod['firmware_version'](False), fw0_ram, f'{rel} unexpectedly changed RAM key')
            self.assertNotEqual(build_mod['firmware_version'](True), fw0_esp, f'{rel} missed in ESP firmware key')
            p.write_bytes(orig)

        # Partition label changes in tools/installer/layout.py invalidate the corresponding firmware and utilities keys.
        layout_file = repo / 'tools/installer/layout.py'
        orig_layout = layout_file.read_text()
        self.assertIn("LINUX_ROOTFS_NAME = 'linux_rootfs'", orig_layout)
        layout_file.write_text(orig_layout.replace("LINUX_ROOTFS_NAME = 'linux_rootfs'", "LINUX_ROOTFS_NAME = 'linux_alt'"))
        self.assertEqual(build_mod['firmware_version'](False), fw0_ram)
        self.assertNotEqual(build_mod['firmware_version'](True), fw0_esp)
        layout_file.write_text(orig_layout.replace("ESP_NAME = 'macos_esp'", "ESP_NAME = 'alt_esp'"))
        self.assertNotEqual(util_mod['version'](), u0)
        layout_file.write_text(orig_layout)

        # Scoped board.toml: [boot.stage0] sdam_offset invalidates firmware + utilities and feeds ADT /chosen/erhai-boot;
        # unrelated [thermal] invalidates neither.
        board_file = repo / 'boards/erhai/board.toml'
        orig_board = board_file.read_text()
        self.assertNotIn('erhai-boot', orig_board)
        id_out = self.root / 'board-identity.toml'
        with patch.dict(os.environ, {'PROJECT_REVISION': '000000000000'}):
            kc_mod['write_identity_with_tail'](board_file, id_out, None, persistent=True)
        id_cfg = tomllib.loads(id_out.read_text())
        self.assertEqual(id_cfg['adt']['chosen']['erhai-boot']['u32'], {'installed-os': 0})
        with patch.dict(os.environ, {'PROJECT_REVISION': '000000000000'}):
            kc_mod['write_identity_with_tail'](board_file, id_out, None, product='OPPO Pad 4 Pro')
        self.assertEqual(tomllib.loads(id_out.read_text())['adt']['product']['string'],
                         tomllib.loads(orig_board)['adt']['product']['string'] | {'product-name': 'OPPO Pad 4 Pro'})
        self.assertEqual(id_cfg['adt']['chosen']['erhai-boot']['u64'],
                         {'sdam-ppid': 0x71, 'sdam-offset': 0x50, 'sdam-stage-offset': 0x70})

        adsp_board = self.root / 'adsp.toml'
        adsp_board.write_text(orig_board.replace('image_size = 0x05080000', 'image_size = 0x05100000'))
        board_file.write_text(adsp_board.read_text())
        self.assertNotEqual(build_mod['firmware_version'](False), fw0_ram)
        self.assertNotEqual(build_mod['firmware_version'](True), fw0_esp)
        memory = runpy.run_path(str(repo / 'tools/erhai-memory.py'))
        header = memory['render_board_reserved_header'](tomllib.loads(adsp_board.read_text()))
        self.assertIn('{0x9ee00000ULL, 0xa3f00000ULL}', header)

        board_file.write_text(orig_board.replace('display-scale = 2', 'display-scale = 1'))
        self.assertNotEqual(build_mod['firmware_version'](False), fw0_ram)
        self.assertNotEqual(build_mod['firmware_version'](True), fw0_esp)

        board_file.write_text(orig_board.replace('settle_us = 200', 'settle_us = 250'))
        self.assertEqual(build_mod['firmware_version'](True), fw0_esp)
        self.assertEqual(util_mod['version'](), u0)
        board_file.write_text(orig_board.replace('sdam_offset = 0x50', 'sdam_offset = 0x68'))
        self.assertNotEqual(build_mod['firmware_version'](False), fw0_ram)
        self.assertNotEqual(build_mod['firmware_version'](True), fw0_esp)
        self.assertNotEqual(util_mod['version'](), u0)
        board_file.write_text(orig_board.replace('sdam_stage_offset = 0x70', 'sdam_stage_offset = 0x71'))
        self.assertNotEqual(build_mod['firmware_version'](False), fw0_ram)
        self.assertNotEqual(build_mod['firmware_version'](True), fw0_esp)
        self.assertNotEqual(util_mod['version'](), u0)
        with patch.dict(os.environ, {'PROJECT_REVISION': '000000000000'}):
            kc_mod['write_identity_with_tail'](board_file, id_out, None, persistent=False)
        self.assertEqual(tomllib.loads(id_out.read_text())['adt']['chosen']['erhai-boot']['u64']['sdam-stage-offset'], 0x71)
        board_file.write_text(orig_board.replace('sdam_of_suffix = "pmic@0/nvram@7100"', 'sdam_of_suffix = "pmic@0/nvram@7000"'))
        self.assertNotEqual(util_mod['version'](), u0)
        board_file.write_text(orig_board.replace('sdam_offset = 0x50', 'sdam_offset = 0x68'))
        with patch.dict(os.environ, {'PROJECT_REVISION': '000000000000'}):
            kc_mod['write_identity_with_tail'](board_file, id_out, None, persistent=False)
        self.assertEqual(tomllib.loads(id_out.read_text())['adt']['chosen']['erhai-boot']['u64']['sdam-offset'], 0x68)
        board_file.write_text(orig_board + '\n[adt.chosen.erhai-boot.u64]\nsdam-offset = 0x50\n')
        with patch.dict(os.environ, {'PROJECT_REVISION': '000000000000'}), \
                self.assertRaisesRegex(ValueError, 'derived from \\[boot.stage0\\]'):
            kc_mod['write_identity_with_tail'](board_file, id_out, None, persistent=False)
        board_file.write_text(orig_board)

        # Boot-mailbox kext and boot-switch utility inputs invalidate storage_version() / utilities.version().
        col0 = build_mod['collection_link_version'](False, '0' * 64, build_mod['driver_versions']())
        for rel in (
            'boot/stage0/handoff.h',
            'drivers/common/boot-mailbox/ErhaiBootMailbox.cpp',
            'drivers/common/boot-mailbox/ErhaiBootMailbox.json',
            'drivers/common/boot-mailbox/compile.py',
        ):
            p = repo / rel
            orig = p.read_bytes()
            p.write_bytes(orig + b'\n')
            self.assertNotEqual(build_mod['storage_version'](), st0, f'{rel} did not invalidate storage_version()')
            if rel.endswith('.json'):
                p.write_text(orig.decode().replace('"1.0.0"', '"1.0.1"'))
                self.assertNotEqual(
                    build_mod['collection_link_version'](False, '0' * 64, build_mod['driver_versions']()), col0)
            p.write_bytes(orig)

        for rel in ('boot/stage0/handoff.h', 'tools/boot-switch/boot-switch.c', 'tools/boot-switch/build.py'):
            p = repo / rel
            orig = p.read_bytes()
            p.write_bytes(orig + b'\n')
            self.assertNotEqual(util_mod['version'](), u0, f'{rel} did not invalidate utilities.version()')
            p.write_bytes(orig)

        # LaunchAgent plist is staged into the Project volume and invalidates project_cache_key.
        fake_out = self.root / 'desk-out'
        for sub in ('wifi/install', 'rotate/install', 'krunkit/install', 'utilities/install', 'graphics/TurnipMetal.bundle'):
            (fake_out / sub).mkdir(parents=True)
        for mod_name, sub in (('wifi.py', 'wifi/install'), ('rotate.py', 'rotate/install'), ('krunkit.py', 'krunkit/install')):
            for entry_path, _ in runpy.run_path(str(repo / 'tools/build-support' / mod_name))['install_entries'](fake_out / sub):
                entry_path.parent.mkdir(parents=True, exist_ok=True)
                entry_path.write_bytes(b'stub')
        (fake_out / 'graphics/TurnipMetal.bundle/Info.plist').write_bytes(b'plist')
        for helper in ('adreno-firmware', 'erhai-metal-probe'):
            (fake_out / 'graphics' / helper).write_bytes(b'bin')
        tools_lock = tomllib.loads((repo / 'pins/image-tools.lock.toml').read_text())
        plist = repo / 'image/org.erhai.boot-healthy.plist'
        orig_plist = plist.read_text()
        with patch.dict(os.environ, {'PROJECT_REVISION': '000000000000'}):
            prof0 = desk_mod['desktop_recipe'](fake_out, None, self.root / 'desk-w0')
        self.assertIn('System/Library/LaunchAgents/org.erhai.boot-healthy.plist', prof0.read_text())
        staged = {f['path']: f for f in tomllib.loads(prof0.read_text())['file']}
        self.assertNotIn('System/Library/LaunchDaemons/org.erhai.offline-services.plist', staged)
        self.assertNotIn('opt/erhai/libexec/erhai-offline-services', staged)
        self.assertNotIn('erhai-offline-services', prof0.read_text())
        self.assertNotIn('com.apple.security.cryptexd', prof0.read_text())
        self.assertEqual({path: f['mode'] for path, f in staged.items() if 'krun' in path.lower() and f['volume'] == 'Project'},
                         {'opt/erhai/bin/krunkit': 0o755, 'opt/erhai/lib/libkrun.1.dylib': 0o755,
                          'opt/erhai/share/krunkit/KRUN_EFI.silent.fd': 0o644})
        pk0 = vol_mod['project_cache_key'](desk_mod['_recipe_volume_digests'](prof0)['Project'], tools_lock)
        plist.write_text(orig_plist + '<!-- changed -->\n')
        with patch.dict(os.environ, {'PROJECT_REVISION': '000000000000'}):
            prof1 = desk_mod['desktop_recipe'](fake_out, None, self.root / 'desk-w1')
        pk1 = vol_mod['project_cache_key'](desk_mod['_recipe_volume_digests'](prof1)['Project'], tools_lock)
        self.assertNotEqual(pk0, pk1)
        plist.write_text(orig_plist)

        # ESP firmware cache hit restores erhai-esp.fd, UniXNU.efi and Ext4Dxe.efi together.
        inputs = self.root / 'inputs'
        seed = self.root / 'seed'
        seed.mkdir()
        items = []
        for name in ('erhai-esp.fd', 'UniXNU.efi', 'Ext4Dxe.efi'):
            src = seed / name
            src.write_bytes(name.encode())
            items.append((name, src))
        self.assertTrue(product_cache.store_tree(product_cache.resolve(inputs), 'firmware', fw0_esp, items))
        fresh_out = self.root / 'fresh-fw'
        with patch('sys.stdout', new=io.StringIO()):
            build_mod['firmware'](fresh_out, inputs, esp=True)
        for name in ('erhai-esp.fd', 'UniXNU.efi', 'Ext4Dxe.efi'):
            self.assertEqual((fresh_out / name).read_bytes(), name.encode())
        self.assertEqual((fresh_out / 'erhai-esp.inputs.sha256').read_text(), fw0_esp)

    def test_kernel_kdk_key(self):
        repo = cloned_repo(self.root, ['tools', 'pins', 'kernel'])
        build_mod = runpy.run_path(str(repo / 'tools/build'))
        k0 = build_mod['kernel_kdk_version']()

        # Editing an XNU patch or kernel.py must NOT invalidate kernel-kdk key.
        patch_file = sorted((repo / 'kernel/patches/xnu-12377.121.6').rglob('*.patch'))[0]
        orig_patch = patch_file.read_bytes()
        patch_file.write_bytes(orig_patch + b'\n')
        self.assertEqual(build_mod['kernel_kdk_version'](), k0)
        patch_file.write_bytes(orig_patch)

        kp = repo / 'tools/build-support/kernel.py'
        kp.write_bytes(kp.read_bytes() + b'\n')
        self.assertEqual(build_mod['kernel_kdk_version'](), k0)
        kh = repo / 'tools/build-support/kdk-headers.py'
        kh.write_bytes(kh.read_bytes() + b'\n')
        self.assertNotEqual(build_mod['kernel_kdk_version'](), k0)

    def test_display_nested_patch_and_decoupled_driver_and_kernel_abi_keys(self):
        repo = cloned_repo(self.root, ['tools', 'drivers', 'kernel'])
        build_mod = runpy.run_path(str(repo / 'tools/build'))

        base_versions = build_mod['driver_versions']()
        base_display_abi = build_mod['display_abi_version']()
        base_kernel = build_mod['kernel_version']()

        # (a) Changes in the nested in-tree display sources (drivers/soc/display/Sm8750Dpu) MUST invalidate display_version() only.
        nested_source = repo / 'drivers/soc/display/Sm8750Dpu/DpuSlices.cpp'
        orig_nested = nested_source.read_text()
        nested_source.write_text(orig_nested + '\n')
        after_nested = build_mod['driver_versions']()
        self.assertNotEqual(after_nested['display'], base_versions['display'])
        for grp, ver in base_versions.items():
            if grp != 'display':
                self.assertEqual(after_nested[grp], ver, f'{grp} changed on nested dpu source edit')
        nested_source.write_text(orig_nested)
        self.assertEqual(build_mod['display_version'](), base_versions['display'])

        # (b) Editing one driver's recipe in drivers.py ONLY changes that driver group's version.
        drivers_py = repo / 'tools/build-support/drivers.py'
        orig_drivers_py = drivers_py.read_text()
        self.assertIn("'common/policy/Sm8750Policy'", orig_drivers_py)
        drivers_py.write_text(orig_drivers_py.replace("'common/policy/Sm8750Policy'", "'common/policy/Sm8750PolicyTest'"))
        after_policy_spec = build_mod['driver_versions']()
        self.assertNotEqual(after_policy_spec['policy'], base_versions['policy'])
        self.assertEqual(build_mod['display_abi_version'](), base_display_abi)
        for grp, ver in base_versions.items():
            if grp != 'policy':
                self.assertEqual(after_policy_spec[grp], ver, f'{grp} changed when only policy spec in drivers.py changed')

        # Changing shared compile_driver() in drivers.py still invalidates all driver groups deterministically.
        drivers_py.write_text(orig_drivers_py.replace('SM8750_KEXT_NAME=', 'SM8750_KEXT_TAG='))
        after_shared = build_mod['driver_versions']()
        for grp, ver in base_versions.items():
            self.assertNotEqual(after_shared[grp], ver, f'{grp} missed shared drivers.py change')
        drivers_py.write_text(orig_drivers_py)
        self.assertEqual(build_mod['driver_versions'](), base_versions)

        # (c) Changing a .c-only bsd/ kernel patch updates kernel_version(), NOT display_abi_version() or driver keys.
        bsd_c_patch = repo / 'kernel/patches/xnu-12377.121.6/droidvm/0024-union-mounts-a-name-missing-from-a-read-only-union-l.patch'
        orig_bsd_c = bsd_c_patch.read_text()
        bsd_c_patch.write_text(orig_bsd_c + '\n')
        self.assertNotEqual(build_mod['kernel_version'](), base_kernel)
        self.assertEqual(build_mod['display_abi_version'](), base_display_abi)
        self.assertEqual(build_mod['driver_versions'](), base_versions)
        bsd_c_patch.write_text(orig_bsd_c)

        # Conversely, changing a kernel patch that touches a .h / osfmk / iokit header invalidates display_abi_version() and drivers.
        hdr_patch = repo / 'kernel/patches/xnu-12377.121.6/local/arm64-activate-the-system-cache-and-say-what-keeps-the-SoC-a.patch'
        orig_hdr = hdr_patch.read_text()
        hdr_patch.write_text(orig_hdr + '\n')
        self.assertNotEqual(build_mod['display_abi_version'](), base_display_abi)
        self.assertNotEqual(build_mod['gpu_version'](), base_versions['gpu'])
        hdr_patch.write_text(orig_hdr)

        # (d) Incremental kernel-update classification allows bsd/ and iokit/ .h edits while gating KDK headers and build configs.
        classify = build_mod['classify_kernel_update']
        self.assertEqual(classify(['bsd/kern/kern_descrip.c']), 'incremental')
        self.assertEqual(classify(['bsd/kern/kern_descrip.c', 'osfmk/arm64/sm8750_rpmh.h']), 'refresh-headers')
        self.assertEqual(classify(['bsd/kern/kern_descrip.c', 'bsd/sys/k27_fd_clofork.h']), 'refresh-headers')
        self.assertEqual(classify(['iokit/IOKit/IOService.h']), 'refresh-headers')
        self.assertEqual(classify(['EXTERNAL_HEADERS/CoreEntitlements/CoreEntitlements.h']), 'full')
        self.assertEqual(classify(['EXTERNAL_HEADERS/TrustCache/API.h']), 'full')
        self.assertEqual(classify(['bsd/kern/syscalls.master']), 'full')

    def test_bt_extended_adv_boot_args_in_command_line_head(self):
        kc_mod = runpy.run_path(str(REPO / 'tools/boot-build-kc.py'))
        filler = ' '.join(f'k{i}=1' for i in range(180))
        raw = f'sheng-smp=1 {filler} sm8750-bt=1 bt_pcie_srs=2 bt-transport-override=3'
        head, tail = kc_mod['split_boot_args'](raw)
        self.assertIsNotNone(tail)
        tokens = head.decode('ascii').split()
        self.assertIn('bt_pcie_srs=2', tokens)
        self.assertIn('bt-transport-override=3', tokens)
        self.assertLess(tokens.index('bt_pcie_srs=2'), tokens.index('bt-transport-override=3'))


if __name__ == '__main__':
    unittest.main()
