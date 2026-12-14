#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Package a fileset KC and its board ADT for a temporary v2 boot."""
import argparse
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / "boards/erhai"
ADT = ROOT / "boot/adt"
BASE_ARGS = "-v pstore-console=0xAFFFA0000 pstore-console-size=0x40000 vm_compression_limit=1572864"
# The build carries no tablet's identity. XNU derives the hardware UUID (and the Bluetooth address) from
# /chosen/unique-chip-id: the loader replaces this placeholder, and board.toml's mac-address-wifi0, with the values the
# installer wrote to EFI/DARWIN/IDENTITY.BIN on the ESP. A boot without that file keeps both placeholders.
PLACEHOLDER_ECID = "0000000000000001"

def abl_dtb(path, work, splash_region):
    if not splash_region:
        return path.read_bytes()
    # The stock display driver looks up /reserved-memory/splash_region. Preserve the overlay
    # sink and the rest of the released ABL tree; boot-hook names or adds that node.
    gop = tomllib.loads((BOARD / "gop.toml").read_text())["arm-io"]["gop-display"]["u64"]
    hook = runpy.run_path(str(ROOT / "tools/boot-hook.py"))
    return hook["ensure_splash_dtb"](path.read_bytes(), gop["framebuffer-base"], gop["framebuffer-size"])

def stage_adt_sources(work):
    """Patch temporary copies of the imported generator modules (boot/adt/unixnu)."""
    target = work / "UniXNU"
    modules = target / "scripts/unixnu"
    modules.mkdir(parents=True)
    for name in ("__init__.py", "config.py", "devicetree.py", "profiles.py", "util.py"):
        shutil.copyfile(ADT / "unixnu" / name, modules / name)
    for patch in ("unixnu-chosen-children.patch", "adt-memory-banks.patch"):
        subprocess.run(["patch", "--batch", "--fuzz=0", "-p1", "-i", ROOT / "boot/patches" / patch],
                       cwd=target, check=True)


USERLAND_BOOT_PREFIXES = (
    "-v",
    "sheng-smp",
    "rootauth",
    "offline-apfs-load",
    "native-ufs-root",
    "data-",
    "sm8750-wifi-",
    "sm8750-rotate",
    "sm8750-bt",
    "bt_pcie_srs",
    "bt-transport-override",
    "sm8750-usb-shell",
)


# Reserve 128 bytes in DarwinBoot's 1024-byte CommandLine so unixnu.toml per-entry args always fit.
COMMAND_LINE_HEAD_CAP = 896


def split_boot_args(text):
    """Split boot-args into DarwinBoot CommandLine (<896 B) and ADT /chosen/erhai-boot-args (<4096 B total).

    Userland daemons (e.g. sm8750-airportd-kick, sm8750-rotated) inspect sysctl kern.bootargs,
    which XNU truncates at 1024 bytes, whereas kernel PE_parse_boot_argn reads the merged
    buffer (CommandLine + /chosen/erhai-boot-args). Keep userland-relevant tokens in head
    while leaving room in CommandLine for DarwinLoader to append menu entry arguments.
    """
    raw = text.encode("ascii")
    if any(b < 0x20 or b > 0x7E for b in raw):
        raise ValueError("boot-args must be printable ASCII")
    tokens = text.split()
    if not tokens:
        raise ValueError("boot-args must not be empty")
    if len(raw) < COMMAND_LINE_HEAD_CAP:
        return " ".join(tokens).encode("ascii"), None
    if len(raw) >= 4096:
        raise ValueError(f"boot-args ({len(raw)} bytes) exceeds merged 4095-byte kernel buffer")
    priority = [t for t in tokens if t.startswith(USERLAND_BOOT_PREFIXES)]
    rest = [t for t in tokens if not t.startswith(USERLAND_BOOT_PREFIXES)]
    ordered = priority + rest
    head_tokens = []
    head_len = 0
    for tok in ordered:
        added = len(tok) if not head_tokens else 1 + len(tok)
        if head_len + added < COMMAND_LINE_HEAD_CAP:
            head_tokens.append(tok)
            head_len += added
        else:
            break
    if len(head_tokens) < len(priority):
        raise ValueError("userland-visible boot-args exceed CommandLine head budget")
    tail_tokens = ordered[len(head_tokens):]
    head = " ".join(head_tokens).encode("ascii")
    tail = " ".join(tail_tokens)
    if not head or not tail or len(head) >= COMMAND_LINE_HEAD_CAP or len(head) + 1 + len(tail.encode("ascii")) >= 4096:
        raise ValueError("split boot-args exceeds DarwinBoot or merged kernel limits")
    return head, tail


def write_identity_with_tail(src, dst, tail, persistent=False):
    """Copy board identity and inject firmware versions, /chosen/erhai-boot, and optional boot arguments.

    persistent: the Data volume survives reboots (data-persist other than 0). Without payload.adt.persistent_data the
    device tree says /chosen/ephemeral-storage = 1, and usermanagerd then skips its persona manager and aborts.
    """
    text = src.read_text()
    cfg = tomllib.loads(text)
    if "erhai-boot" in cfg.get("adt", {}).get("chosen", {}):
        raise ValueError(f"{src}: /chosen/erhai-boot is derived from [boot.stage0]; do not duplicate it")
    if persistent:
        section = "[payload.adt]\n"
        if section not in text:
            raise ValueError(f"missing {section.strip()} section in {src}")
        text = text.replace(section, section + "persistent_data = true\n", 1)
    values = runpy.run_path(str(ROOT / 'tools/project_identity.py'))['firmware']()
    if tail:
        values['erhai-boot-args'] = tail
    needle = "[adt.chosen.string]\n"
    if needle not in text:
        raise ValueError(f"missing {needle.strip()} section in {src}")
    injected = ''.join(f'{key} = {json.dumps(value)}\n' for key, value in values.items())
    out = text.replace(needle, needle + injected, 1)
    stage0 = cfg.get("boot", {}).get("stage0", {})
    sdam_ppid = stage0.get("sdam_ppid")
    sdam_offset = stage0.get("sdam_offset")
    sdam_stage_offset = stage0.get("sdam_stage_offset")
    erhai_boot_u64 = []
    if sdam_ppid is not None:
        erhai_boot_u64.append(f"sdam-ppid = {sdam_ppid:#x}\n")
    if sdam_offset is not None:
        erhai_boot_u64.append(f"sdam-offset = {sdam_offset:#x}\n")
    if sdam_stage_offset is not None:
        erhai_boot_u64.append(f"sdam-stage-offset = {sdam_stage_offset:#x}\n")
    if erhai_boot_u64:
        out = (
            out.rstrip("\n")
            + "\n\n[adt.chosen.erhai-boot.u32]\ninstalled-os = 0\n"
            + "\n[adt.chosen.erhai-boot.u64]\n"
            + "".join(erhai_boot_u64)
        )
    dst.write_text(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("kc", "fd", "dtb", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--adt-tools", type=Path, default=ADT)
    parser.add_argument("--board-config", type=Path, default=BOARD / "board.toml")
    parser.add_argument("--root-volume-uuid")
    parser.add_argument("--abl-splash-region", action="store_true",
                        help="Restore the stock splash reservation in the ABL DTB")
    parser.add_argument("--esp-bundle", type=Path,
                        help="write the payload separately for EFI/DARWIN/BOOT.BIN and package only shim + FD")
    parser.add_argument("--boot-args")
    parser.add_argument("--data-seed", type=Path)
    parser.add_argument("--project-image", type=Path,
                        help="packed project image; carried after the Data seed and mounted by the kernel (project-image=1)")
    parser.add_argument("--trust-cache", type=Path)
    parser.add_argument("--root-image", type=Path)
    parser.add_argument("--trust-inventory", type=Path)
    parser.add_argument("--memory-map", type=Path, required=True)
    parser.add_argument("--unique-chip-id", default=PLACEHOLDER_ECID, metavar="HEX",
                        help="ECID in the device tree (default: a placeholder the loader replaces from the ESP)")
    args = parser.parse_args()
    if args.data_seed and not (args.trust_inventory and args.root_image):
        parser.error("Data payloads require --root-image and --trust-inventory from final APFS bytes")
    if args.project_image and not args.data_seed:
        parser.error("--project-image follows the Data seed in the bundle; supply --data-seed")
    config_path = args.board_config.resolve()
    board = tomllib.loads(config_path.read_text())
    board_memory = runpy.run_path(str(ROOT / "tools/fw-prepare-diagnostic.py"))["board_memory"]
    memory = runpy.run_path(str(ROOT / "tools/erhai-memory.py"))
    layout = memory['load'](args.memory_map)
    _, _, dts = board_memory(board, layout)
    if args.root_volume_uuid is None:
        args.root_volume_uuid = board["payload"]["adt"]["root_match_volume_uuid"]
    if args.boot_args is None:
        if args.data_seed and args.trust_cache:
            args.boot_args = (BASE_ARGS + " sheng-smp=1 erhai-reset-after=300 erhai-fbdump=1 droidvm-timebase-hz=24000000 native-ufs-root=1"
                              " offline-apfs-load=1 data-persist=2 rootauth=0 stdio-log=apfs_boot_util")
        else:
            args.boot_args = BASE_ARGS + " erhai-reset-after=60"
    if args.project_image and "project-image=1" not in args.boot_args.split():
        args.boot_args += " project-image=1"
    tools = runpy.run_path(str(ROOT / "tools/boot-build-diagnostics.py"))
    config = tomllib.loads((ROOT / "pins/firmware.lock.toml").read_text())["erhai"]
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    if args.esp_bundle and args.esp_bundle.resolve() == output:
        parser.error("The bundle and Android boot image need distinct output paths")
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        work = Path(tmp)
        device = work / "board"
        for sub in ("tooling/adt", "dts", "configs"):
            (device / sub).mkdir(parents=True)
        generator = device / "tooling/adt/make-erhai-adt.py"
        src_gen = args.adt_tools / "make-erhai-adt.py"
        if not src_gen.is_file():
            src_gen = args.adt_tools / "make-sm8750-adt.py"
        shutil.copyfile(src_gen, generator)
        try:
            command, boot_args_tail = split_boot_args(args.boot_args)
        except ValueError as err:
            parser.error(str(err))
        identity_path = work / "board-identity.toml"
        persistent = any(a.startswith("data-persist=") and a != "data-persist=0" for a in args.boot_args.split())
        write_identity_with_tail(config_path, identity_path, boot_args_tail, persistent)
        (device / "board.toml").symlink_to(identity_path)
        (device / "dts/erhai.dts").write_text(dts)
        (device / "configs/k27-gop-display.toml").symlink_to(BOARD / "gop.toml")
        stage_adt_sources(work)
        common = work / "UniXNU-sm8750-common"
        common.mkdir()
        (common / "dts").symlink_to(ADT / "dts")
        tree = work / "erhai.adt"
        subprocess.run([sys.executable, generator, tree, "--identity", identity_path,
                        "--root-volume-uuid", args.root_volume_uuid,
                        "--unique-chip-id", args.unique_chip_id, "--no-bt-address",
                        *(["--data"] if args.data_seed else []), *(["--trust"] if args.trust_cache else [])],
                       check=True, env=dict(os.environ, UNIXNU_RESEARCH=str(work), PYTHONDONTWRITEBYTECODE="1"))
        tree.write_bytes(memory['update_adt'](tree.read_bytes(), layout))
        fields = [path.read_bytes() if path else b"" for path in (args.kc, tree, args.data_seed, args.trust_cache)]
        if args.project_image:
            # The loader hands the seed field to the block driver whole; the driver finds the second packed disk behind the first.
            fields[2] += args.project_image.read_bytes()
            if len(fields[2]) > 256 * 1024 * 1024:
                parser.error(f"Data seed and project image together ({len(fields[2])} bytes) exceed the 256 MiB RAM disk field")
        bundle = struct.pack("<4I1024s", *map(len, fields), command) + b"".join(fields)
        fd = args.fd.read_bytes()
        dtb = abl_dtb(args.dtb, work, args.abl_splash_region)
        watchdog = SimpleNamespace(ramoops_base=config["ramoops_base"], bark=30000, bite=32000,
                                   sequence="bark,bite,control,ping")
        embedded = b"" if args.esp_bundle else bundle
        prefix = tools["shim"](work, len(fd), config, watchdog, main=ROOT / "boot/darwin/shim.c",
                               appended_bytes=len(embedded))
        kernel_size = len(prefix) + len(fd) + len(embedded)
        total = 4096 + (kernel_size + 4095 & ~4095) + (len(dtb) + 4095 & ~4095)
        if total > 240 * 1024 * 1024:
            parser.error(f"{total} bytes exceeds 240 MiB (shim {len(prefix)}, FD {len(fd)}, KC/ADT/seed/trust {list(map(len,fields))}, DTB {len(dtb)})")
        candidate = work / "boot.img"
        tools["write_v2"](candidate, prefix, fd + embedded, dtb)
        if args.esp_bundle:
            payload_path = work / "BOOT.BIN"
            payload_path.write_bytes(bundle)
        else:
            payload_path = candidate
        if args.data_seed:
            sys.path.insert(0, str(ROOT / "image"))
            from trust_gate import gate
            inventory = json.loads(args.trust_inventory.read_text())
            if not gate(inventory, args.root_image, args.data_seed, [payload_path], args.project_image):
                raise SystemExit("Final Mach-O trust coverage failed")
        if args.esp_bundle:
            destination = args.esp_bundle.resolve()
            destination.parent.mkdir(parents=True, exist_ok=True)
            with tempfile.TemporaryDirectory(dir=destination.parent) as folder:
                temporary = Path(folder) / "BOOT.BIN"
                temporary.write_bytes(bundle)
                temporary.replace(destination)
            print(f"{destination}: {len(bundle)} bytes at EFI/DARWIN/BOOT.BIN")
        candidate.replace(output)
        print(f"{output}: {total} bytes")
if __name__ == "__main__":
    main()
