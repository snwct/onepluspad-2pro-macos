#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build NativeAdrenoMetal.bundle from the pinned snwct/NativeMetal_SM8750 repository inside the build container."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tomllib

PROJECT = Path(__file__).resolve().parents[2]
PIN_PATH = PROJECT / 'pins/nativemetal.lock.toml'
BASE = Path('/build')
WORK_ROOT = BASE / 'nativemetal'
RUST_CACHE = Path('/rust-cache')


def run(*args, **kwargs):
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def prepare_work_dir(work_dir, toolchain):
    """Reset work_dir when the build container image or macOS SDK changes so Meson/Ninja/Cargo artifacts never mix."""
    stamp = work_dir / '.toolchain'
    if not stamp.is_file() or stamp.read_text() != toolchain:
        shutil.rmtree(work_dir, ignore_errors=True)
        work_dir.mkdir(parents=True, exist_ok=True)
        stamp.write_text(toolchain)
    return work_dir


def prepare_cargo_home(cargo_home, rust_cache, rust_toolchain=None):
    """Provide a writable CARGO_HOME for Cargo's offline lockfile while keeping /rust-cache mounted read-only."""
    cargo_home.mkdir(parents=True, exist_ok=True)
    bin_link = cargo_home / 'bin'
    target = rust_cache / 'cargo/bin'
    if bin_link.is_symlink():
        if os.readlink(bin_link) != str(target):
            bin_link.unlink()
            bin_link.symlink_to(target)
    elif bin_link.exists():
        shutil.rmtree(bin_link)
        bin_link.symlink_to(target)
    else:
        bin_link.symlink_to(target)
    if rust_toolchain:
        vendor = rust_cache / 'rustup/toolchains' / rust_toolchain / 'lib/rustlib/src/rust/library/vendor'
        if vendor.is_dir():
            (cargo_home / 'config.toml').write_text(
                '[source.crates-io]\n'
                'replace-with = "vendored-sources"\n\n'
                '[source.vendored-sources]\n'
                f'directory = "{vendor}"\n'
            )
    return cargo_home


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', type=Path, default=BASE / 'graphics/NativeAdrenoMetal.bundle')
    args = ap.parse_args()

    pin = tomllib.loads(PIN_PATH.read_text())
    repo = Path(os.environ.get('NATIVEMETAL_REPO') or (WORK_ROOT / 'repo'))
    mesa_src = WORK_ROOT / 'mesa'
    sdk = Path(os.environ['MACOS_SDK'])
    toolchain = os.environ.get('TOOLCHAIN', '')
    rust_toolchain = pin['rust']['toolchain']
    jobs = os.environ.get('JOBS', '8')

    builder = repo / 'tools/build_arm64e_bundle.py'
    if not builder.is_file():
        sys.exit(f'NativeMetal builder not found: {builder}')
    if not mesa_src.is_dir():
        sys.exit(f'NativeMetal Mesa source not found: {mesa_src}')

    work_dir = prepare_work_dir(WORK_ROOT / 'work', f'{toolchain}\n{rust_toolchain}')
    cargo_home = prepare_cargo_home(WORK_ROOT / 'cargo-home', RUST_CACHE, rust_toolchain)

    env = {
        **os.environ,
        'GIT_CONFIG_COUNT': '1',
        'GIT_CONFIG_KEY_0': 'safe.directory',
        'GIT_CONFIG_VALUE_0': '*',
    }
    run(
        sys.executable,
        builder,
        '--repo', repo,
        '--mesa-src', mesa_src,
        '--sdk', sdk,
        '--work-dir', work_dir,
        '--output', args.output,
        '--rust-toolchain', rust_toolchain,
        '--cargo-home', cargo_home,
        '--rustup-home', RUST_CACHE / 'rustup',
        '--jobs', jobs,
        env=env,
    )


if __name__ == '__main__':
    main()
