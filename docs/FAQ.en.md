<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Frequently asked questions

[中文](FAQ.md)

## Which devices are supported

The OnePlus Pad 2 Pro (OPD2413) with 12 GB or 16 GB of RAM and 256 GB or 512 GB of storage; the 8 GB RAM version is not supported. An OPD2413 flashed with the global OxygenOS (project ID 24976) also works. The installer reads the capacity and memory from the tablet; there is nothing to choose. The full list of requirements is under [Preparation](INSTALL.en.md#preparation).

The OPPO Pad 4 Pro (OPD2409) and OnePlus Pad 3 (OPD2415) are community ports, not verified by the maintainer on a device. They share the OnePlus Pad 2 Pro's board; the installer on the tablet recognises the model by itself, and on the computer route the build takes `--model opd2409` or `--model opd2415`.

How the installer tells the models apart: the project ID follows the Android build that was flashed (an OPD2413 flashed with the global OxygenOS also reports 24976), so it cannot tell the models apart. Where the `super` partition ends in the stock partition table differs between them, and flashing a system does not change it; the installer recognizes the model by it, then checks that the project ID is one of that model's. When installing on the tablet, the "Model" row of the welcome screen is the model it recognized. On the computer route a bundle is built for one model; on another the installer refuses it and names the `--model` to build with.

| Model | Project ID | Last sector of `super` |
| --- | --- | --- |
| OnePlus Pad 2 Pro (OPD2413) | 24926, 24976 | 3617585 |
| OPPO Pad 4 Pro (OPD2409) | 24924 | 3643623 |
| OnePlus Pad 3 (OPD2415) | 24976, 24926 | 3228633 |

The installer accepts only these models with their stock partition tables and refuses any other device. Other SM8750 devices cannot be installed directly either: the code keeps the chip-wide parts apart from each board's, and a port to another device needs that board's parameters and drivers; see [Architecture](ARCHITECTURE.en.md) and [Contributing](../CONTRIBUTING.en.md).

## Will it erase my data, and can I go back to Android

A fresh installation erases all user data of Android, Linux and macOS; the installer backs up only the partition table and the boot partitions. See [Installation](INSTALL.en.md#installation).

You can go back to stock Android: the installer keeps its backup on the ESP; choose "Restore Android" in the installation environment, which erases the Android data once more; see [Restoring Android](INSTALL.en.md#restoring-android). The bootloader stays unlocked. A tablet installed from a computer uses the backup in the computer's `--work` with `tools/install restore-android`.

## Why is there no system image to download

This project publishes only the source, the installation environment `installer.img` and prebuilt archives without Apple files. The tablet downloads Apple's files from Apple's servers itself during installation and assembles the kernel collection, the system disk and the boot payload in place, so there is no system image to download.

The assembled system (`BOOT.BIN`, the kernel collection and the system disk) cannot be distributed:

- It contains Apple's files. You obtain macOS's system files from Apple on your own computer, under Apple's software license agreements; this repository neither contains nor distributes Apple's files, and confirming that your use complies with Apple's license is up to you.
- It links code under incompatible licenses. A few drivers taken from Linux are GPL-2.0-only; in the kernel collection they are linked with the APSL-2.0 XNU and Apple's own kernel extensions, and such a combination cannot be redistributed. The files are listed in [NOTICE](../NOTICE).

The Release's prebuilt archives contain no Apple files and were never linked with Apple's kernel extensions; the installer on the tablet and the computer route's `--prebuilt auto` both use them. What the prebuilt archives hold and how they are checked is in [Architecture](ARCHITECTURE.en.md#prebuilt-archives).

## Can I install without a Linux computer

Yes. Installation happens on the tablet: the computer runs `fastboot boot installer.img` once, with Google's platform-tools on Windows, macOS or Linux, and the tablet downloads, assembles and writes by itself; see [Installation](INSTALL.en.md#installation). The tablet needs Wi‑Fi with internet access.

Only the computer route (a custom account and partitions, changing the macOS version while keeping the data, building from source) needs x86_64 Linux; see [Building](BUILD.en.md).

## What if the tablet cannot reach GitHub or downloads slowly

The tablet installer downloads by itself: this release's prebuilt archives and `installer.img` from GitHub Releases (about 120 MiB), and the system files from Apple's servers (about 13 GiB). The project provides no mirror; reaching these addresses is up to your network:

- use a network that reaches GitHub, for example one with a proxy configured on the router, or a hotspot shared by a computer or phone that runs a proxy;
- or run a proxy app on a computer or phone with LAN connections allowed, and enter its address and port (for example `192.168.1.10:7890`) under "HTTP proxy (optional)" on the installer's Wi‑Fi screen; every download of the session goes through it. Only HTTP proxies are supported; the HTTP or mixed port of most proxy apps works.

When the network provides no DNS server, the Wi‑Fi screen says so. An HTTP proxy entered by IP address resolves names itself, and the tablet needs no DNS then.

## Can I use the App Store and iCloud

Yes. The Apple Account, the App Store and core iCloud services (push, Calendar, Find My, iCloud Drive and others) work. The tablet has no Apple security chip, so iCloud Advanced Data Protection and FileVault, which depend on it, are not supported.

Over-the-air system updates do not work: the system is assembled at installation for one fixed macOS version. When this project moves to another macOS version, the computer route's `tools/install update` replaces the system and keeps the data, or macOS is reinstalled; see [Upgrade](INSTALL.en.md#upgrade).

Apps can be installed as arm64 downloads from their developers' websites, including apps with only an ad-hoc signature. x86 apps do not run.

## What are the default account and password

Account `erhai`, password `yzddmr6`, an administrator. Setup Assistant is skipped and the tablet logs in to the desktop automatically.

After installation, change the password by running `passwd` in Terminal. On the computer route you can replace the account settings at build time with `--recipe`; see the [build guide](BUILD.en.md#custom-account-and-files). The build output and the bundle contain account data; keep them on your own computer.

## How do I rescue a broken installation

The installer stops at an error, and it has backed up the partition table and the boot partitions to the ESP before writing. The stock bootloaders are never changed, so the tablet can always enter fastboot and run `fastboot boot installer.img` again, and a stopped installation carries on where it stopped. Find the section for the tablet's current state under [Recovery](INSTALL.en.md#recovery); how to read the error screen is under [When something goes wrong](INSTALL.en.md#when-something-goes-wrong). If you cannot solve it, open an issue with the error screen's reason and `EFI/erhai-installer/install.log`; see [How to collect logs](#how-to-collect-logs).

## What does not work, and what are the limitations

Not available:

- iCloud Advanced Data Protection, which depends on Apple's security chip (core iCloud services work; see [above](#can-i-use-the-app-store-and-icloud));
- over-the-air system updates;
- FileVault disk encryption;
- x86 apps;
- picture output to an external display.

Known limitations:

- Only the power key wakes the tablet from sleep; wakes scheduled by the system do not happen yet.
- Some USB-C docks and wired keyboards or mice can trigger a hardware reset (#13).
- The 8 GB RAM version is not supported.
- On multi-boot layouts without Ubuntu, the boot menu's default system and countdown cannot be changed after installation; see [Boot menu](INSTALL.en.md#boot-menu).

Planned, roughly in this order and without a committed version: scheduled wake; external displays.

## Which settings differ from native macOS

Only what had to change:

| Setting | Here | Why |
| --- | --- | --- |
| Setup Assistant, Keyboard Setup Assistant | Skipped | So the tablet is usable straight after installation |
| Language, input sources | Simplified Chinese, with Pinyin – Simplified added (ABC stays selected) | Setup Assistant, where you would pick a language, is skipped, so Chinese is the default; change it in System Settings → General → Language & Region and Keyboard → Text Input |
| Automatic login as `erhai`, administrator | On | Same as above |
| Wi‑Fi regulatory country | China (CN) | Set from the language and region chosen at installation (on the computer route, from the recipe's `locale`; see the [build guide](BUILD.en.md#custom-account-and-files)); changing the region in System Settings later does not affect it. To use the tablet in another country, choose that region at installation |
| SecureToken for the account | Software-backed | Both the default account and accounts created in Users & Groups get a software SecureToken (no security chip behind it, see [SECURITY](../SECURITY.en.md)), so LocalAuthentication flows such as Find My Mac can verify the local password |
| Lock delay | One extra system profile setting | Without a security chip the system locks the moment the screen turns off; with this setting, locking follows the native delay |
| Bluetooth GATT MTU | 512 (stock 527) | The detached official keyboard's HID report map over Bluetooth is 567 bytes, over ATT's 512-byte attribute limit; at an MTU of 517 the system reads only the first 516 bytes and neither keyboard nor trackpad works. Checked at every boot |
| Background services: watchdogd, mobileactivationd, prngseedd, xprotectd, endpointsecurityd, and modelcatalogd and ModelCatalogAgent, which download Apple Intelligence's models | Off | The first five do harm when they run on this tablet: they keep restarting, keep the programs that call them waiting, or make the kernel fail when they exit. macOS counts every Mac that is not a virtual machine as supporting Apple Intelligence and would download gigabytes of models for a Neural Engine this tablet does not have, so the models are not downloaded and Apple Intelligence's features show their models as unavailable; Spotlight and Siri work as usual. Touch ID, NFC, cellular and the like run as usual and find no hardware, as on a Mac without it. `image/disabled-jobs` lists each with its reason. An upgrade turns them off at boot too, and turns back on at boot a service that a newer version no longer turns off |

A new account's wallpaper is the built-in still picture Mac Blue: the animated wallpaper keeps about 164 MB of memory resident, about 100 MB of it graphics memory. The animated wallpapers are all still there and can be chosen in System Settings. The screen saver, password on wake and Spotlight are the same as on native macOS. Security differences are described in [security](../SECURITY.en.md).

## How do I copy and paste on the official keyboard cover

Press **Left Alt+C** to copy and **Left Alt+V** to paste. The cover follows the Mac layout: Command (⌘) sits on either side of the space bar, with Option (⌥) one key farther out. That makes the left `Alt` key Command and the `Win` key Option. Left `Ctrl` is still Control.

If you prefer **Win+C** and **Win+V**, you can temporarily swap Command and Option on both sides. This also changes right `Ctrl` from right Option to right Command. The example below targets only the attached cover, not Bluetooth keyboards.

With the cover attached, check the current mapping in Terminal:

```sh
cover='{"VendorID":0x22d9,"ProductID":0x3869,"Transport":"Serial","PrimaryUsagePage":1,"PrimaryUsage":6}'
hidutil property --matching "$cover" --get UserKeyMapping
```

**Continue only if exactly one device matches and `UserKeyMapping` is `(null)` or an empty list.** The next command replaces the entire `UserKeyMapping` list for that device. Run it in the same Terminal window:

```sh
hidutil property --matching "${cover:?}" --set '{"UserKeyMapping":[
  {"HIDKeyboardModifierMappingSrc":0x7000000E2,"HIDKeyboardModifierMappingDst":0x7000000E3},
  {"HIDKeyboardModifierMappingSrc":0x7000000E3,"HIDKeyboardModifierMappingDst":0x7000000E2},
  {"HIDKeyboardModifierMappingSrc":0x7000000E6,"HIDKeyboardModifierMappingDst":0x7000000E7},
  {"HIDKeyboardModifierMappingSrc":0x7000000E7,"HIDKeyboardModifierMappingDst":0x7000000E6}
]}'
```

The mapping expires when the system restarts or the keyboard service is removed. To undo it sooner, repeat the query and clear the list only if it still contains just the four mappings above:

```sh
hidutil property --matching "${cover:?}" --set '{"UserKeyMapping":[]}'
```

## How to check the version

- In Terminal, run `ioreg -p IODeviceTree -n chosen -r -l`: `system-firmware-version` is the project version and 12-character commit, `firmware-version` the pinned DarwinBoot and UEFI commits.
- `uname -v` shows the kernel's project version and author. The project's kexts and the camera app also carry the project version and copyright in their Info.plist.
- `VERSION` in `/Library/Application Support/onepluspad-2pro-macos/` records the project version, commit and UTC build date; the same directory holds the notices and licenses of the project and its components (`NOTICE`, `LICENSE`, `LICENSES`, `components`). Like the project's apps and tools, this directory is in `BOOT.BIN` and is replaced by upgrades; to check the kernel actually loaded, use the two items above.

The project version has a single source, `VERSION` at the source root; the commit is the repository's Git commit at build time and does not cover uncommitted local changes. Set `SOURCE_DATE_EPOCH` at build time to fix the build date.

## How to collect logs

When you open an issue, include the version, the installation layout (`--layout`), the steps to reproduce and the relevant logs:

- **Version**: run `ioreg -p IODeviceTree -n chosen -r -l` in Terminal and copy the `system-firmware-version` line, or attach the contents of `/Library/Application Support/onepluspad-2pro-macos/VERSION`.
- **System log**: soon after the problem, run `log show --last 10m --style compact > ~/Desktop/system-log.txt` and attach the file.
- **App crashes**: crash reports are in `/Library/Logs/DiagnosticReports` and `~/Library/Logs/DiagnosticReports`.
- **Kernel log**: `sudo dmesg > ~/Desktop/kernel-log.txt`.
- **The tablet restarted by itself**: soon after the restart, run `sudo sysctl -n machdep.sm8750_last_reset machdep.sm8750_last_panic > ~/Desktop/last-reset.txt` and `sudo sysctl -n machdep.sm8750_last_console > ~/Desktop/last-console.txt` and attach both files: the first says how the last session ended (an orderly restart, a kernel panic, a watchdog or boot-guard reset), the second is the kernel log from before the restart.
- **The desktop suddenly returns to the login window**: WindowServer exited; it is not a restart. Attach the `WindowServer` report from `/Library/Logs/DiagnosticReports` with the matching time and the system log for that period.
- **Installation or upgrade errors**: attach the error screen's "Stopped at" and reason, and `EFI/erhai-installer/install.log` from the ESP (see [Opening an issue](INSTALL.en.md#opening-an-issue)); on the computer route, the complete terminal output of `tools/install`. Do not attach backup files.

Remove personal information such as serial numbers, Wi‑Fi network names and account names before attaching. Do not report security problems in public issues; see [security](../SECURITY.en.md).

## Where the bundled stock firmware comes from and what rights apply

The repository carries some stock files, in `firmware/vendor/erhai/` and elsewhere: the UEFI configuration, Adreno GPU firmware, Iris VPU video firmware, WCN7860 Wi‑Fi firmware, touch firmware, amplifier and sensor configuration, and the panel brightness configuration. They are taken unchanged from the official OnePlus Pad 2 Pro full update `OPD2413_11.C.34_1340_202607031844`; the Wi‑Fi board data the OnePlus Pad 3 uses, `WCN7860/opd2415/bdwlan.elf`, from the official OnePlus Pad 3 update `OPD2415_16.0.1.302(EX01)`. The source partition, member path and SHA-256 of every file are in [pins/stock-license-status.lock.toml](../pins/stock-license-status.lock.toml), together with the update's SHA-256 as `archive_sha256`.

These files are marked `LicenseRef-OnePlus-C34-Stock`. It records provenance only; it is not a license and grants no rights: the files remain the property of OnePlus, Qualcomm and their licensors, and their original terms apply. We found no license permitting redistribution, and knowing the source and hashes does not establish permission to redistribute. Adreno's `gen80000_gmu.bin` is additionally covered by Qualcomm's license distributed with linux-firmware, `LicenseRef-LICENSE.qcom`.

They are bundled because these files are identical on every OnePlus Pad 2 Pro, so users do not have to download the whole update and extract them. Per-device calibration, identity data and credentials are not in the repository; the installer reads them on your tablet. A rights holder who objects can open an issue asking for removal, and the files will be removed; they remain available in the update named above. The full text is in [LICENSES/LicenseRef-OnePlus-C34-Stock.txt](../LICENSES/LicenseRef-OnePlus-C34-Stock.txt).
