<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Frequently asked questions

[中文](FAQ.md)

## Which devices are supported

Versions of the OnePlus Pad 2 Pro (OPD2413):

| Version | Installable |
| --- | --- |
| 16 GB + 512 GB | Yes |
| 12 GB + 512 GB / 256 GB | Yes |
| 8 GB + 256 GB | Not yet |

RAM and storage handling: the bundle is built from this tablet's own memory layout, and the installer checks it again before writing. Both 256 GB and 512 GB UFS disks are supported (`--disk-gib 256|512`, `--disk-sectors`, `--android-gib`, and `--linux-gib` customize partitioning); 12 GB and 16 GB RAM variants are supported, while 8 GB variants are not supported yet. An OPD2413 flashed with the global OxygenOS (project ID 24976) also installs; an original international OnePlus Pad 3 has not been tested.

The bootloader must be unlocked. The installer checks the model and project ID and refuses other devices. Do not run it on other devices.

Other SM8750 devices cannot be installed directly either. The code keeps the chip's common parts separate from each board's parts; porting to another device means writing that board's parameters and drivers; see [architecture](ARCHITECTURE.en.md) and [contributing](../CONTRIBUTING.en.md).

## Will it erase my data, and can I go back to Android

It erases your data. Installation repartitions the tablet and erases all Android, Linux and macOS user data; the four layout allocations and the full list of untouched stock partitions are in [preparation](INSTALL.en.md#preparation) and [installation](INSTALL.en.md#installation). The installer backs up only the partition table and boot partitions, not your files, so back up yourself first.

You can go back. Before writing, the installer saves the partition table from before installation and the three stock Android boot partitions to `--work/backup/` on the computer. `tools/install restore-android` uses them to restore the partition table and stock Android, erasing `userdata` and `metadata` once more; erased Android files and earlier Linux or macOS file systems cannot be recovered. For this, keep the whole `--work` directory and the bundle, and keep the bootloader unlocked. The steps are in [restore Android](INSTALL.en.md#restore-android).

## Why do I have to build it myself instead of downloading it

The build outputs (`BOOT.BIN`, the kernel collection, the system disk and the bundles) must not be distributed:

- They contain Apple files. You obtain the macOS system files, the SDKs and the Kernel Debug Kit from Apple yourself, under Apple's software license agreements; this repository neither contains nor distributes Apple files, and whether your use complies with Apple's licenses is for you to confirm.
- They link together code under incompatible licenses. Several drivers taken from Linux are GPL-2.0-only; compiled into the kernel collection, they are linked with the APSL-2.0 XNU kernel and Apple's own kernel extensions, and such a combination cannot be redistributed. The files are listed in [NOTICE](../NOTICE).
- A bundle is built for a target memory map, and installation and upgrades compare it with the tablet's actual memory map and refuse a mismatch; tablets with the same memory map can share one bundle (identity is generated per tablet at installation), while a different memory map requires rebuilding, see [Target memory map](BUILD.en.md#target-memory-map).

So this repository distributes only source code and model-wide stock firmware; everyone builds on their own computer for their own tablet; the requirements are under [preparation](INSTALL.en.md#preparation).

## Can I use the App Store and iCloud

Yes. Apple Account sign-in, the App Store and core iCloud services (push notifications, Calendar, Find My, iCloud Drive, etc.) have been working since 0.9.1. Because the tablet has no Apple security chip, iCloud Advanced Data Protection and FileVault disk encryption are not supported.

Online system updates do not work either: the system is assembled on your computer from a fixed macOS version. Once this project supports a newer macOS version, changing versions needs a new installation; an [upgrade](INSTALL.en.md#upgrade) only updates this project's own components.

You can install apps by downloading their arm64 versions from the developers' websites, including apps with only an ad-hoc signature. x86 apps do not run.

## What are the default account and password

The account is `erhai` with the password `yzddmr6`, and it is an administrator. Setup Assistant is skipped at first boot and the account logs in to the desktop automatically.

Please change this password after installation by running `passwd` in Terminal. You can also supply your own account settings at build time with `--recipe /path/to/private.toml`; see [building](BUILD.en.md#complete-desktop-build). The build output contains account data; keep it on your own computer.

## How do I rescue a broken installation

On an error the installer stops and does not retry writes, and before writing it has already backed up the partition table and boot partitions to `--work` on the computer. Depending on how the tablet looks now:

- **No response at all**: hold the power key to force a restart, then enter fastboot as described in [preparation](INSTALL.en.md#preparation).
- **Not sure where it stopped**: in fastboot, run the read-only `tools/install inspect`; it prints the current partition table without writing; see [the tablet does not boot](INSTALL.en.md#the-tablet-does-not-boot).
- **Installation stopped midway**: if the partition table has not changed, flash the saved `boot_a` back to return to the previous system; if it has been written, run `resume` with the same bundle and the same `--work`; if it was not completely written, write nothing more and follow [installation stopped midway](INSTALL.en.md#installation-stopped-midway).
- **Installed but does not reach the desktop**: repeated failed boots reset and fall back automatically to the previous payload on the menu (see [Boot guard and fallback](ARCHITECTURE.en.md#boot-guard-and-fallback)); you can also hold a Volume key at power-on to pick `Fastboot` or another OS, or run `update` again with the old bundle after a bad upgrade.
- **You want stock Android back**: run `restore-android`; see [restore Android](INSTALL.en.md#restore-android).

If you cannot solve it, keep the whole `--work` directory and open an issue with the installer's complete output; see [how to collect logs](#how-to-collect-logs).

## What does not work, and what are the limitations

Not available:

- iCloud Advanced Data Protection requiring Apple's security chip (core iCloud services work; see [above](#can-i-use-the-app-store-and-icloud));
- online system updates;
- FileVault disk encryption;
- x86 apps.

Known limitations:

- Only the power key wakes the tablet from sleep; wakes scheduled by the system do not fire yet.
- Plugging in some USB-C docks or wired keyboards and mice can trigger a hardware reset (#13).
- 8 GB RAM models are not supported yet (12 GB and 16 GB RAM with either 256 GB or 512 GB UFS are supported via `--disk-gib`, `--android-gib`, and `--linux-gib`).

Planned, roughly in this order, with no promised version: scheduled wake; external displays and charging the pen.

## Which settings differ from native macOS

Only what had to change:

| Setting | Here | Why |
| --- | --- | --- |
| Setup Assistant, Keyboard Setup Assistant | Skipped | So the tablet is usable straight after installation |
| Language, input sources | Simplified Chinese, with Pinyin – Simplified added (ABC stays selected) | Setup Assistant, where you would pick a language, is skipped, so Chinese is the default; change it in System Settings → General → Language & Region and Keyboard → Text Input |
| Automatic login as `erhai`, administrator | On | Same as above |
| SecureToken for the account | Software (enabled after password verification) | No Secure Enclave is present; both the default account and accounts created in Users & Groups use the in-kernel software SecureToken (no security chip behind it, see [SECURITY](../SECURITY.en.md)) |
| Lock delay | One extra system profile setting | Without a security chip the system locks the moment the screen turns off; with this setting, locking follows the native delay |
| Bluetooth GATT MTU | 512 (stock 527) | The detached official keyboard's HID report map over Bluetooth is 567 bytes, over ATT's 512-byte attribute limit; at an MTU of 517 the system reads only the first 516 bytes and neither keyboard nor trackpad works. Checked at every boot |
| Background services watchdogd, mobileactivationd, prngseedd, xprotectd, endpointsecurityd, AppSSODaemon, msrpc.* | Off | The hardware (such as a Secure Enclave) or services they need are not on this tablet; left on they keep restarting and keep the programs that call them waiting. An upgrade turns them off at boot too, and turns back on at boot a service that a newer version no longer turns off |

The wallpaper, screen saver, password on wake and Spotlight are the same as on native macOS. Security differences are described in [security](../SECURITY.en.md).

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
- **Installation or upgrade errors**: attach the complete terminal output of `tools/install`. Do not attach the backup files in `--work`.

Remove personal information such as serial numbers, Wi‑Fi network names and account names before attaching. Do not report security problems in public issues; see [security](../SECURITY.en.md).

## Where the bundled stock firmware comes from and what rights apply

The repository carries some stock files, in `firmware/vendor/erhai/` and elsewhere: the UEFI configuration, Adreno GPU firmware, Iris VPU video firmware, WCN7860 Wi‑Fi firmware, touch firmware, amplifier and sensor configuration, and the panel brightness configuration. They are taken unchanged from the official OnePlus Pad 2 Pro full update `OPD2413_11.C.34_1340_202607031844`; the source partition, member path and SHA-256 of every file are in [pins/stock-license-status.lock.toml](../pins/stock-license-status.lock.toml), together with the update's SHA-256 as `archive_sha256`.

These files are marked `LicenseRef-OnePlus-C34-Stock`. It records provenance only; it is not a license and grants no rights: the files remain the property of OnePlus, Qualcomm and their licensors, and their original terms apply. We found no license permitting redistribution, and knowing the source and hashes does not establish permission to redistribute. Adreno's `gen80000_gmu.bin` is additionally covered by Qualcomm's license distributed with linux-firmware, `LicenseRef-LICENSE.qcom`.

They are bundled because these files are identical on every OnePlus Pad 2 Pro, so users do not have to download the whole update and extract them. Per-device calibration, identity data and credentials are not in the repository; the installer reads them on your tablet. A rights holder who objects can open an issue asking for removal, and the files will be removed; they remain available in the update named above. The full text is in [LICENSES/LicenseRef-OnePlus-C34-Stock.txt](../LICENSES/LicenseRef-OnePlus-C34-Stock.txt).
