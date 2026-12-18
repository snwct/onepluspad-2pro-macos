<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
<div align="center">

# Native macOS on the OnePlus Pad 2 Pro

**Your next Mac doesn't have to be a Mac**

The OnePlus Pad 2 Pro runs macOS directly, with touch, a pressure-sensitive stylus and the magnetic keyboard; the CPU performance of its Snapdragon 8 Elite sits between Apple M2 and M3.

[![release](https://img.shields.io/badge/release-v0.10.3_preview-orange)](CHANGELOG.en.md) ![macOS](https://img.shields.io/badge/macOS-27.3-lightgrey) [![license](https://img.shields.io/badge/license-BSD--2--Clause--Patent-blue)](LICENSES/)

[Highlights](#highlights) · [Status](#status) · [Install](#install) · [FAQ](#faq) · [How it works](#how-it-works) · [Sponsor](#sponsor) · [中文](README.md)

</div>

> **Preview release**: some features are still in development. Installing erases all data on the tablet; back it up first and read the [disclaimer](#disclaimer) at the end.

Currently supports 256 GB and 512 GB OnePlus Pad 2 Pro (OPD2413) models with 12 GB or 16 GB of RAM.

## Highlights

- **Native execution**: the XNU kernel drives the hardware directly, with no virtualization layer; all eight CPU cores are enabled, with performance on par with Linux on the same device.
- **Flagship performance**: Snapdragon 8 Elite, with CPU performance between Apple M2 and M3; the Adreno 830 GPU provides hardware graphics acceleration.
- **Touch-enabled macOS**: a 13.2-inch 3.4K touchscreen at 120 Hz. Touchscreen Macs are currently found only in Apple's high-end MacBook Pro.
- **Exceptional value**: a macOS device with touch and stylus support for the price of a tablet.
- **Mobile productivity**: the active stylus supports pressure and tilt; the magnetic keyboard cover has an integrated trackpad that works as a native trackpad, with three- and four-finger gestures, suited to development, writing and everyday office work.
- **Three operating systems**: Android, Ubuntu and macOS can be installed on the same device and switched from the unified boot menu or via `boot-switch`.
- **Fully open source**: kernel patches, drivers and toolchain are all open source; every external dependency is pinned by version and checksum, and the whole system builds locally from source.

Current limitations are listed under [Status](#status).

Technical details are in the article [“安卓平板移植 macOS：你的下一台 Mac，何必是 Mac？”](https://mp.weixin.qq.com/s/4pZE2k48yLtNTpnrZCMwJA) (in Chinese) on the WeChat official account 熵减矩阵.

Demos and development updates are published on Xiaohongshu (RED) as [yzddmr6](https://xhslink.cn/o/7ioJZ8wAado).

## Status

✅ supported　🟡 partially supported　❌ not yet supported

| Status | Feature | Notes |
| :---: | --- | --- |
| ✅ | System | macOS 27.3 (26C62), boots straight to the desktop; runs arm64 apps, including ad-hoc signed ones |
| ✅ | Performance | All eight CPU cores enabled; about 14.8 GiB usable on the 16 GB model |
| ✅ | Storage | Installed on the internal storage; data persists across restarts |
| ✅ | Display and graphics | Adreno 830 hardware acceleration, 120 Hz refresh rate, hardware cursor and [five HiDPI scales](docs/hidpi.en.md) |
| ✅ | Brightness and rotation | Brightness control, native auto-brightness and auto-rotation in all four orientations, with touch following; Lock Rotation in the status menu |
| ✅ | Touchscreen | Native multi-touch: direct finger operation, scrolling with momentum, pinch zoom and multi-finger gestures; shows the on-screen keyboard automatically when the keyboard cover is detached with no external keyboard connected, hides it when reattached, and works on the lock screen and at the login window |
| ✅ | Stylus | Writing with pressure and tilt; charges the stylus while it is attached to the tablet |
| ✅ | Keyboard cover | Keyboard with Mac key positions (Command on both sides of the space bar, Option outside it, the magnifier key as fn), media keys, Caps Lock indicator and trackpad |
| ✅ | Trackpad | The keyboard cover's trackpad works as a native trackpad: tap, drag, secondary click, scrolling with momentum, zoom; three or four fingers switch desktops and open Mission Control; adjustable in the Trackpad pane of System Settings |
| ✅ | Wi‑Fi | Connects to 5 GHz open, WPA2 and WPA3 networks from the system Wi‑Fi menu |
| ✅ | Audio | Playback on six speakers; recording on the two built-in microphones, 48 kHz stereo |
| ✅ | Battery and charging | Battery level, with low-battery warnings and automatic sleep before the battery runs out; the stock 67 W SUPERVOOC charger and USB PD chargers with PPS charge directly through the two charge pumps, other USB PD and QC chargers at 9 V; charging stops when full, with the charge voltage and current following the cell temperature. A computer's USB port supplies too little power, so the battery still drains |
| 🟡 | Sleep and wake | Deep sleep, with the chip's core power domain off; the display and its link are powered off in sleep; Wi‑Fi reconnects after wake; closing the cover turns the screen off. Only the power key wakes the tablet from sleep; wakes scheduled by the system do not fire yet |
| ✅ | Thermal protection | Reads hardware temperatures and throttles automatically when overheating |
| 🟡 | Camera | The front camera is a system camera that FaceTime, Photo Booth, browsers and other apps can use; the rear camera takes photos only through the ErhaiCamera app; fixed focus |
| ✅ | Flashlight | Run `erhai-torch on` or `erhai-torch off` in Terminal |
| ✅ | Multi-boot | Coexists with Ubuntu and Android; switches via the bilingual EN/ZH touch UniXNU boot picker, the menu bar or `boot-switch` |
| ✅ | Menu bar | Clean icon bar; Bento popover shows CPU, memory, charging protocol/power and expandable full telemetry; restarts into Ubuntu or Android in one click; checks for updates |
| 🟡 | USB-C peripherals | External USB devices and docks (keyboards, mice, flash drives), including 5 V OTG power and powered docks; plugging in some docks or wired keyboards and mice can trigger a hardware reset |
| ✅ | Bluetooth | Classic and LE Bluetooth; pairs with keyboards, mice and headphones, and keeps pairings across restarts |
| 🟡 | AirDrop | Sends and receives files with nearby Macs and iPhones; requires signing out of the Apple Account on the tablet, and connects only in Everyone mode with a 6-digit code |
| ✅ | Video playback | Hardware decoding for H.264, HEVC (8-bit and 10-bit), VP9 and AV1, including 4K, through VideoToolbox; used by default in Safari, and for H.264 video in Chrome 159 or later; Chrome 158 or earlier decodes in software |
| ✅ | Video encoding | Hardware encoding for H.264 (`avc1`), HEVC 8-bit (`hvc1`) and HEVC 10-bit Main 10 (`P010`), from 640×480 up to 4K, through VideoToolbox |
| ✅ | Apple Account and iCloud | Signing in to an Apple Account, the App Store and core iCloud services (push notifications, Calendar, Find My, iCloud Drive) works; Advanced Data Protection requiring Apple's security chip is not supported |
| ❌ | External displays | Video output is not yet supported |
| ❌ | Online system updates, FileVault | Not yet supported |
| ❌ | x86 apps | Only arm64 apps are supported |

**Roadmap**: scheduled wake; external displays.

## Install

### Install or upgrade with an AI agent

If you work with an AI coding assistant, paste the prompt below (full Chinese contract in [AI agent install and upgrade guide](docs/AGENT-INSTALL.md)):

```text
请先完整阅读 https://raw.githubusercontent.com/yzddmr6/onepluspad-2pro-macos/v0.10.3/docs/AGENT-INSTALL.md，逐项向我确认机型容量（256/512 GB、12/16 GB）、安装还是无损升级、目标系统布局与自定义分区大小，确认后再帮我在当前主机构建并刷入一加平板 2 Pro 原生 macOS。
```

**Requirements**

- A OnePlus Pad 2 Pro (OPD2413), 256 GB or 512 GB (12 GB or 16 GB of RAM), with an unlocked bootloader
- An x86_64 Linux host (an Apple Silicon Mac cannot build the system disk yet) with Docker configured for at least 8 CPUs and 75 GiB of free working space; full requirements in [Build](docs/BUILD.en.md)
- An Apple Account (a free one suffices) to download the Xcode SDKs and the Kernel Debug Kit (KDK) from Apple's developer site; where to place them is described in [Build](docs/BUILD.en.md)
- A USB-C data cable
- The source of this repository's [latest release](https://github.com/yzddmr6/onepluspad-2pro-macos/releases/latest) (`git clone --branch <release tag>`); the `dev` branch is work in progress, not for installing

> Installing **erases all data on the tablet** (Android, Linux and macOS). Back it up first.

Put the tablet in fastboot mode and connect it to the host with the cable. `DEVICE_SERIAL` is the serial number shown by `fastboot devices`.

1. **Build the bundle**: `--layout` accepts `macos` (macOS only), `android-macos`, `linux-macos` or `android-linux-macos`.

   ```sh
   tools/build bundle --inputs /path/to/inputs --output /path/to/build --layout macos --serial DEVICE_SERIAL
   ```

2. **Install**: without `--erase-android` the installer only previews its actions and writes nothing; once they look right, add the flag to execute. Before writing, the installer backs up the partition table and boot partitions to the host.

   ```sh
   python3 tools/install --serial DEVICE_SERIAL --bundle /path/to/build/bundle-macos \
     --layout macos --work /path/to/private-install --erase-android
   ```

3. **First boot**: boots macOS by default (multi-boot layouts display the UniXNU menu; on `macos` only, hold a Volume key at power-on to open the menu). See the [FAQ](docs/FAQ.en.md#what-are-the-default-account-and-password) for the default account and password, and change it after first login.

Multi-boot installation, upgrades and restoring Android are covered in [Install, upgrade and recovery](docs/INSTALL.en.md).

## FAQ

- [Which devices are supported](docs/FAQ.en.md#which-devices-are-supported) (OPD2413 256 GB / 512 GB with 12 GB or 16 GB RAM; supports custom Android / Linux partition sizes)
- [Will it erase my data, and can I go back to Android](docs/FAQ.en.md#will-it-erase-my-data-and-can-i-go-back-to-android) (erases all user data; host backups restore stock Android via `tools/install restore-android`)
- [Why do I have to build it myself instead of downloading it](docs/FAQ.en.md#why-do-i-have-to-build-it-myself-instead-of-downloading-it) (contains Apple files and GPL/APSL-linked code, so build outputs cannot be distributed)
- [Can I use the App Store and iCloud](docs/FAQ.en.md#can-i-use-the-app-store-and-icloud) (App Store and core iCloud services work; Advanced Data Protection requiring Apple's security chip is unsupported)
- [How to upgrade](docs/INSTALL.en.md#upgrade) (build a new bundle and run `tools/install update` while keeping user files and settings; `boot_a` is losslessly re-hooked automatically when Stage 0 or board UEFI changes)
- [How do I rescue a broken installation](docs/FAQ.en.md#how-do-i-rescue-a-broken-installation) (stock bootloader stays intact for fastboot, with automatic fallback and resume support)

More answers are in the [FAQ](docs/FAQ.en.md). To report a problem, open an [issue](../../issues); to contribute, read [CONTRIBUTING](CONTRIBUTING.en.md); for security issues, see [SECURITY](SECURITY.en.md).

## How it works

On the host, `tools/build` locally assembles Apple's macOS system files with open-source XNU patches, native drivers and the project image, and `tools/install` writes the dedicated macOS partitions over USB. The stock boot chain (XBL → ABL, with Gunyah at EL2) stays untouched; Stage 0 in `boot_a` launches board UEFI and the `UniXNU.efi` menu, which hands off via DarwinBoot to EL1 XNU and native drivers on macOS while coexisting with Android and Ubuntu.

The drivers follow this device's mainline Linux port, [linux-sm8750](https://github.com/yzddmr6/linux-sm8750); the full boot flow, repository layout and subsystem references are in [Architecture](docs/ARCHITECTURE.en.md).

## Sponsor

Porting macOS to a new mobile platform means implementing kernel patches and device drivers from scratch and debugging them repeatedly on real hardware, which takes substantial effort. This project is developed and maintained independently by its author. If it is useful to you, a donation helps accelerate its development. Entirely voluntary; thank you for your support.

Thank you to everyone who has donated; see the [sponsor list](SPONSORS.md).

Technical articles are published on the WeChat official account 熵减矩阵.

<div align="center">
<table>
<tr><th>WeChat tip</th><th>WeChat official account: 熵减矩阵</th></tr>
<tr>
<td align="center"><img src="docs/images/sponsor-wechat.png" height="260" alt="WeChat tip code"></td>
<td align="center"><img src="docs/images/wechat-official-account.png" height="260" alt="WeChat official account: 熵减矩阵"></td>
</tr>
</table>
</div>

## Acknowledgements

This project uses code or designs from UniXNU, Leo Zhang's UniXNU-xiaomipad8pro, Droid-VM, Mesa (Turnip), SunUEFI and community ports to several SM8750 devices. Sources and licences in full are in [NOTICE](NOTICE).

## License

Original code is BSD-2-Clause-Patent, XNU patches APSL-2.0, code taken from Linux GPL-2.0-only, Mesa/Turnip patches MIT, project images CC-BY-4.0. The SPDX identifier in each file is authoritative; full texts are in [LICENSES/](LICENSES/), and third-party sources and the bundled stock firmware are described in [NOTICE](NOTICE). This repository publishes source only; build output must not be distributed, see the [FAQ](docs/FAQ.en.md) for why.

## Disclaimer

<details>
<summary>By downloading, building, installing or using this project you confirm that you have read and agree to these terms (click to expand)</summary>

- This project is an experimental preview provided "as is", without warranty of any kind, express or implied, including but not limited to the warranties of merchantability, fitness for a particular purpose and non-infringement.
- Unlocking the bootloader, repartitioning and installing a third-party system carry risks, including total data loss, an unbootable tablet, a void warranty or other damage. Decide for yourself whether you accept these risks, and back up before installing.
- In no event shall the authors or contributors be liable for any direct or indirect damage arising from installing or using this project, and no after-sales support is provided.
- If you do not agree with these terms, do not install.
- This project is not affiliated with or endorsed by Apple, Qualcomm or OnePlus. macOS is a trademark of Apple Inc. This repository neither contains nor distributes Apple binaries or macOS system files; you obtain the system files from Apple locally, must comply with Apple's software license agreements when using them, and are responsible for confirming that you do.

</details>
