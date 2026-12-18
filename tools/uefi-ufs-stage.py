#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the read-only UFS driver (ESP + optional Linux rootfs window) and upstream Ext4Dxe in a firmware tree."""
import argparse
import re
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOADER = ROOT / "firmware/ufs-loader"
SOC = ROOT / "drivers/soc/ufs"

REDFISH_DEC = """\
# SPDX-License-Identifier: BSD-2-Clause-Patent
[Defines]
  DEC_SPECIFICATION = 0x00010005
  PACKAGE_NAME      = RedfishPkg
  PACKAGE_GUID      = 42076B1E-8C9E-4B18-A78B-8C80E0139C2C
  PACKAGE_VERSION   = 1.0

[Includes]
  Include

[LibraryClasses]
  BaseUcs2Utf8Lib|Include/Library/BaseUcs2Utf8Lib.h
"""


def stage(tree, esp_name, linux_rootfs_name):
    board = tree / "Platforms/OnePlus/erhaiPkg"
    dest = board / "UfsEsp"
    dest.mkdir()
    common = ("EspVolume.c", "EspVolume.h", "Transport.c", "Transport.h", "Stream.cpp", "UfsEspDxe.c", "UfsEspDxe.inf")
    # The wire layouts and the GPT reader are Project-SunUEFI's uefi/core/storage files (see NOTICE).
    sunuefi = ("UfsDmaLayout.c", "UfsDmaLayout.h", "UfsGpt.c", "UfsGpt.h")
    for name in (*common, *sunuefi):
        shutil.copyfile(LOADER / name, dest / name)
    for name in ("SmmuTakeover.h", "Erhai.h"):
        shutil.copyfile(SOC / name, dest / name)
    shutil.copyfile(ROOT / "drivers/common/smmu/SmmuAsid.h", dest / "SmmuAsid.h")
    shutil.copyfile(ROOT / "firmware/diagnostic/Checkpoint.h", dest / "Checkpoint.h")
    registers = (SOC / "Erhai.h").read_text().splitlines()
    (dest / "BoardRegisters.h").write_text("/* SPDX-License-Identifier: BSD-2-Clause-Patent */\n" +
        "\n".join(line for line in registers if re.match(r"#define (?:GCC_|UFS_).+\s+0x", line)) + "\n")
    (dest / "BoardPartition.h").write_text(
        '/* SPDX-License-Identifier: BSD-2-Clause-Patent */\n'
        '#define UFS_ESP_NAME L"' + esp_name + '"\n'
        '#define UFS_LINUX_ROOTFS_NAME L"' + linux_rootfs_name + '"\n')

    # Upstream Ext4Dxe imports BaseUcs2Utf8Lib from RedfishPkg, which Mu_Basecore omits.
    redfish = tree / "package/RedfishPkg"
    (redfish / "Include/Library").mkdir(parents=True)
    (redfish / "Library/BaseUcs2Utf8Lib").mkdir(parents=True)
    (redfish / "RedfishPkg.dec").write_text(REDFISH_DEC)
    shutil.copyfile(LOADER / "BaseUcs2Utf8Lib.h", redfish / "Include/Library/BaseUcs2Utf8Lib.h")
    shutil.copyfile(LOADER / "BaseUcs2Utf8Lib.c", redfish / "Library/BaseUcs2Utf8Lib/BaseUcs2Utf8Lib.c")
    shutil.copyfile(LOADER / "BaseUcs2Utf8Lib.inf", redfish / "Library/BaseUcs2Utf8Lib/BaseUcs2Utf8Lib.inf")

    # The ESP volume is mounted before the launcher runs; UniXNU.efi and Ext4Dxe.efi stay on the ESP, out of the FD.
    drivers = ["MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf",
               "MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf",
               "FatPkg/EnhancedFatDxe/Fat.inf",
               "erhaiPkg/UfsEsp/UfsEspDxe.inf"]
    launcher = "erhaiPkg/BootManager/UniXNULaunchDxe.inf"

    def replace_exact(text, old, new, label):
        if text.count(old) != 1:
            raise ValueError(f'Unexpected {label} source (expected 1 match for {old!r})')
        return text.replace(old, new)

    dsc = board / "erhai.dsc"
    dsc_text = replace_exact(
        dsc.read_text(),
        "[Components]",
        "  OrderedCollectionLib|MdePkg/Library/BaseOrderedCollectionRedBlackTreeLib/"
        "BaseOrderedCollectionRedBlackTreeLib.inf\n"
        "  BaseUcs2Utf8Lib|RedfishPkg/Library/BaseUcs2Utf8Lib/BaseUcs2Utf8Lib.inf\n\n[Components]",
        "erhai.dsc Ext4Dxe libraries",
    )
    dsc_text = replace_exact(dsc_text, "  " + launcher + "\n",
                             "".join("  " + d + "\n" for d in [*drivers, launcher, "Ext4Pkg/Ext4Dxe/Ext4Dxe.inf"]),
                             "erhai.dsc")
    dsc.write_text(dsc_text)
    fdf = board / "erhai.fdf"
    text = fdf.read_text()
    text = replace_exact(text, "    INF " + launcher + "\n",
                         "".join("    INF " + d + "\n" for d in [*drivers, launcher]), "erhai.fdf APRIORI")
    text = replace_exact(text, "\n  INF " + launcher + "\n",
                         "\n" + "".join("  INF " + d + "\n" for d in [*drivers, launcher]), "erhai.fdf INF")
    fdf.write_text(replace_exact(text, "\n  INF UniXNUPkg/Application/UniXNU/UniXNU.inf\n", "\n", "erhai.fdf application"))
    memory = board / "Library/MemoryMapLib/MemoryMapLib.c"
    def number(name):
        line = next(v for v in registers if v.startswith("#define " + name + " "))
        return int(line.split()[2].rstrip("UL"), 0)
    def region(name, base, length):
        return f'  {{"{name}", 0x{base:X}, 0x{length:X}, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE}},\n'
    key = "  // Register Regions\n"
    text = memory.read_text()
    if text.count(key) != 1:
        raise ValueError("Unknown board MMIO map")
    clock_page = (number("GCC_BASE") + number("GCC_UFS_PHY_GDSCR")) & ~4095
    memory.write_text(text.replace(key, key + region("UFS_GCC", clock_page, 4096) +
        region("UFS_HCI", number("UFS_HC_BASE"), number("UFS_HC_SIZE"))))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, required=True)
    parser.add_argument("--esp-name", required=True)
    parser.add_argument("--linux-rootfs-name", required=True)
    args = parser.parse_args()
    for label in (args.esp_name, args.linux_rootfs_name):
        if not re.fullmatch("[A-Za-z0-9_-]{1,35}", label):
            parser.error("Expected an ASCII GPT partition label")
    stage(args.tree, args.esp_name, args.linux_rootfs_name)


if __name__ == "__main__":
    main()
