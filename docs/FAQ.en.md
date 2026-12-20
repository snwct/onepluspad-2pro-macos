<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Frequently asked questions

[中文](FAQ.md)

## Which devices are supported

The OnePlus Pad 2 Pro (OPD2413) with 12 GB or 16 GB of RAM and 256 GB or 512 GB of storage; the 8 GB RAM version is not supported. An OPD2413 flashed with the global OxygenOS (project ID 24976) also works; an original global OnePlus Pad 3 has not been tested. One bundle serves both 12 GB and 16 GB models; on the 256 GB model the build needs `--disk-gib 256`. The full list of requirements is under [Preparation](INSTALL.en.md#preparation).

The installer checks the model and project ID and refuses any other device. Other SM8750 devices cannot be installed directly either: the code keeps the chip-wide parts apart from each board's, and a port to another device needs that board's parameters and drivers; see [Architecture](ARCHITECTURE.en.md) and [Contributing](../CONTRIBUTING.en.md).

## Will it erase my data, and can I go back to Android

A fresh installation erases all user data of Android, Linux and macOS; the installer backs up only the partition table and the boot partitions. See [Installation](INSTALL.en.md#installation).

You can go back to stock Android: `tools/install restore-android` uses the backups the installation left on the computer and erases the Android data once more; see [Restoring Android](INSTALL.en.md#restoring-android). Keep the whole `--work` directory and the bundle for this, and keep the bootloader unlocked.

## Why do I have to build it myself instead of downloading it

The final bundle (and the `BOOT.BIN`, kernel collection and system disk in it) cannot be distributed:

- It contains Apple's files. You obtain macOS's system files from Apple on your own computer, under Apple's software license agreements; this repository neither contains nor distributes Apple's files, and confirming that your use complies with Apple's license is up to you.
- It links code under incompatible licenses. A few drivers taken from Linux are GPL-2.0-only; in the kernel collection they are linked with the APSL-2.0 XNU and Apple's own kernel extensions, and such a combination cannot be redistributed. The files are listed in [NOTICE](../NOTICE).

The Release provides prebuilt archives that contain no Apple files and were never linked with Apple's kernel extensions. Building with `--prebuilt auto` needs no Xcode, KDK or Docker, but still downloads the system files from Apple and assembles them locally; see [Building the bundle](INSTALL.en.md#building-the-bundle). What the prebuilt archives hold and how they are checked is in [Architecture](ARCHITECTURE.en.md#prebuilt-archives).

## Can I use the App Store and iCloud

Yes. The Apple Account, the App Store and core iCloud services (push, Calendar, Find My, iCloud Drive and others) work. The tablet has no Apple security chip, so iCloud Advanced Data Protection and FileVault, which depend on it, are not supported.

Over-the-air system updates do not work: the system is assembled on your computer for one fixed macOS version. When this project moves to another macOS version, macOS has to be reinstalled; for example 0.13.0 moved to 26C62, and upgrading from an earlier version means reinstalling macOS only or installing afresh. See [Upgrade](INSTALL.en.md#upgrade).

Apps can be installed as arm64 downloads from their developers' websites, including apps with only an ad-hoc signature. x86 apps do not run.

## What are the default account and password

Account `erhai`, password `yzddmr6`, an administrator. Setup Assistant is skipped and the tablet logs in to the desktop automatically.

After installation, change the password by running `passwd` in Terminal. You can also replace the account settings at build time with `--recipe`; see the [build guide](BUILD.en.md#custom-account-and-files). The build output and the bundle contain account data; keep them on your own computer.

## How do I rescue a broken installation

The installer stops at the first error without retrying writes, and it has backed up the partition table and the boot partitions to `--work` on the computer before writing. The stock bootloaders are never changed, so the tablet can always enter fastboot. Find the section for the tablet's current state under [Recovery](INSTALL.en.md#recovery); look up the messages the tools print under [Messages](INSTALL.en.md#messages). If you cannot solve it, keep the whole `--work` directory and open an issue with the installer's full output; see [How to collect logs](#how-to-collect-logs).

## What does not work, and what are the limitations

Not available:

- iCloud Advanced Data Protection, which depends on Apple's security chip (core iCloud services work; see [above](#can-i-use-the-app-store-and-icloud));
- over-the-air system updates;
- FileVault disk encryption;
- x86 apps;
- picture output to an external display.

## Why does AirDrop fail between devices using the same Apple Account

When no Apple Account is signed in, AirDrop can use the public Bonjour discovery path. On macOS 27.3, devices signed in to the same Apple Account prefer the Rapport/IDS AppService path instead. Registering this tablet in Apple's production IDS requires a hardware-backed SEP BAA or Device Attestation certificate chain.

This tablet has no Apple SEP. `SecKeyCopySystemKey` therefore cannot provide the factory-backed proof, and the IDS service rejects registration with `ServerRegistrationUnsupported` status `6001`. Without an IDS cloud-device entry, Rapport does not promote the tablet to the active same-account device list, so the modern same-account AirDrop path cannot establish a session.

The software reference-key support in this project prevents `identityservicesd` from crashing and keeps the anonymous Bonjour path working. It cannot create Apple's factory-signed attestation chain, so a software setting or a locally generated key cannot remove this service-side limitation. Use AirDrop while signed out, or use a network transfer tool such as LocalSend or SMB when the Apple Account must remain signed in.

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
| Wi‑Fi regulatory country | China (CN) | Set from the build's language region; changing the region in System Settings later does not affect it. To use the tablet in another country, set `locale` with `--recipe` at build time; see the [build guide](BUILD.en.md#custom-account-and-files) |
| SecureToken for the account | Not enabled | The default account logs in with the password check only; accounts created in Users & Groups get a software SecureToken (no security chip behind it, see [SECURITY](../SECURITY.en.md)) |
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
