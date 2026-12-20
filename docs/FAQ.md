<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 常见问题

[English](FAQ.en.md)

## 支持哪些机型

一加平板 2 Pro（OPD2413）的 12 GB 和 16 GB 内存版本，256 GB 和 512 GB 存储都可以装；8 GB 内存的版本不支持。刷了海外版 OxygenOS 的 OPD2413（项目号 24976）也能装；海外版 OnePlus Pad 3 原机没有实测。同一个安装包适用于 12 GB 和 16 GB 机型；256 GB 机型构建时要加 `--disk-gib 256`。要求的完整清单见[准备](INSTALL.md#准备)。

安装器核对机型和项目号，别的设备都会被拒绝。别的 SM8750 设备也不能直接装：代码把芯片通用的部分和每块板子的部分分开了，移植到别的设备要写这块板子的参数和驱动，见[架构](ARCHITECTURE.md)和[参与贡献](../CONTRIBUTING.md)。

## 会清空数据吗，能装回 Android 吗

全新安装会清空 Android、Linux 和 macOS 的全部用户数据，安装器只备份分区表和启动分区，见[安装](INSTALL.md#安装)。

能装回原厂 Android：用安装时存在电脑上的备份运行 `tools/install restore-android`，会再擦一次 Android 数据，见[恢复 Android](INSTALL.md#恢复-android)。为此要保留整个 `--work` 目录和安装包，Bootloader 保持解锁。

## 为什么要自己构建，不提供下载

最终的安装包（以及其中的 `BOOT.BIN`、内核集合和系统盘）不能分发：

- 它们含 Apple 的文件。macOS 的系统文件由你在本地从 Apple 获取，受 Apple 的软件许可协议约束；本仓库不包含、也不分发 Apple 的文件，是否符合 Apple 的许可由你自己确认。
- 它们把许可互不兼容的代码链在了一起。几个取自 Linux 的驱动是 GPL-2.0-only，编进内核集合后和 APSL-2.0 的 XNU、Apple 自己的内核扩展链接在一起，这样的组合不能再分发；具体文件列在 [NOTICE](../NOTICE)。

Release 提供不含 Apple 文件、没有和 Apple 内核扩展链接过的预构建包，用 `--prebuilt auto` 构建时不需要 Xcode、KDK 和 Docker，但仍要从 Apple 下载系统文件并在本地组装，见[构建安装包](INSTALL.md#构建安装包)。预构建包里有什么、怎样核对，见[架构](ARCHITECTURE.md#预构建包)。

## 能用 App Store 和 iCloud 吗

可以。Apple 账户、App Store 和基础 iCloud 服务（推送、日历、查找、iCloud 云盘等）都能用。平板没有 Apple 的安全芯片，依赖它的 iCloud 高级数据保护和 FileVault 不支持。

系统在线更新不能用：系统是在你的电脑上按固定的 macOS 版本组装的。本项目换 macOS 版本时要重装 macOS，例如 0.13.0 换成了 26C62，从更早的版本升级要只重装 macOS 或全新安装，见[升级](INSTALL.md#升级)。

应用可以从开发者的网站下载 arm64 版本安装，包括只有 ad-hoc 签名的应用。x86 应用不能运行。

## 默认账户和密码是什么

账户 `erhai`，密码 `yzddmr6`，是管理员。开机跳过设置助理，自动登录进桌面。

装好以后请在“终端”里运行 `passwd` 改掉密码。也可以在构建时用 `--recipe` 换成自己的账户设置，见[构建说明](BUILD.md#自定义账户与文件)。构建输出和安装包里有账户数据，请留在自己的电脑上。

## 装坏了怎么救

安装器出错就停下，不重试写盘，并且写盘之前已经把分区表和启动分区备份到电脑上的 `--work`。原厂引导程序不会被改动，平板总能进 fastboot。按平板现在的状态，在[恢复](INSTALL.md#恢复)里找对应的一节；工具打印的错误信息在[出错信息](INSTALL.md#出错信息)里查。自己解决不了时，保留整个 `--work` 目录，带上安装器的完整输出提 Issue，见[怎么取日志](#怎么取日志)。

## 哪些不能用，有哪些限制

不能用：

- 依赖 Apple 安全芯片的 iCloud 高级数据保护（基础 iCloud 服务可用，见[上文](#能用-app-store-和-icloud-吗)）；
- 系统在线更新；
- FileVault 磁盘加密；
- x86 应用；
- 外接显示器的画面输出。

## 为什么同一 Apple 账户的设备之间无法使用隔空投送

未登录 Apple 账户时，隔空投送可以使用公开的 Bonjour 发现路径。macOS 27.3 中，登录同一 Apple 账户的设备会优先使用 Rapport/IDS 的 AppService 路径。要把这台平板注册到 Apple 的生产 IDS，需要由 SEP 提供硬件保护的 BAA 或 Device Attestation 证书链。

这台平板没有 Apple SEP，因此 `SecKeyCopySystemKey` 无法提供工厂硬件证明，IDS 服务会以 `ServerRegistrationUnsupported` 状态 `6001` 拒绝注册。平板没有进入 IDS 云端设备列表时，Rapport 不会把它提升为同账号活跃设备，现代同账号隔空投送路径也就无法建立会话。

本项目的软件参考密钥支持可以避免 `identityservicesd` 崩溃，并保持未登录时的 Bonjour 隔空投送路径可用，但无法生成 Apple 工厂签发的硬件证明链。因此，系统设置或本地生成的软件密钥不能消除这个服务端限制。需要保持 Apple 账户登录时，请使用 LocalSend 或 SMB 等网络传输工具，或者退出登录后使用隔空投送。

已知限制：

- 睡眠时只能用电源键唤醒，系统安排的定时唤醒暂不生效。
- 接入部分 USB-C 扩展坞或有线键鼠可能触发硬件复位（#13）。
- 8 GB 内存的版本不支持。
- 没有 Ubuntu 的多系统布局，装好后不能改启动菜单的默认系统和倒计时，见[启动菜单](INSTALL.md#启动菜单)。

计划中的，按大致先后排列，不承诺具体版本：定时唤醒；外接显示器。

## 装完和原生 macOS 有哪些设置不同

只改了不得不改的：

| 设置 | 这里 | 原因 |
| --- | --- | --- |
| 开机设置向导、键盘设置助理 | 跳过 | 装完开机就能直接用 |
| 界面语言、输入法 | 简体中文，另开简体拼音（默认仍是 ABC） | 跳过了本该选语言的设置助理，所以默认用中文；可在“系统设置 → 通用 → 语言与地区”和“键盘 → 输入法”里改 |
| 自动登录 `erhai`，管理员 | 开 | 同上 |
| Wi‑Fi 监管国家码 | 中国（CN） | 由构建时的语言区域决定，装好后在系统设置里改地区不影响它。在别的国家使用时，构建时用 `--recipe` 设 `locale`，见[构建说明](BUILD.md#自定义账户与文件) |
| 账户的 SecureToken | 不启用 | 默认账户只用密码校验登录；在“用户与群组”里新建的账户使用纯软件的 SecureToken（没有安全芯片保护，见 [SECURITY](../SECURITY.md)） |
| 锁屏延时 | 多了一项系统配置 | 没有安全芯片时系统会一熄屏就锁屏；有了这一项，锁屏按原生的延时 |
| 蓝牙 GATT MTU | 512（原生 527） | 官方键盘取下后走蓝牙时，它的 HID 报告描述符有 567 字节，超过 ATT 属性 512 字节的上限；MTU 为 517 时系统只读到前 516 字节，键盘和触控板都用不了。每次开机检查一遍 |
| 后台服务 watchdogd、mobileactivationd、prngseedd、xprotectd、endpointsecurityd、AppSSODaemon、msrpc.* | 关闭 | 这台平板上没有它们要用的硬件（如安全隔区）或服务；开着只会反复重启，还会让调用它们的程序一直等待。升级时也会在开机时关闭；新版本不再关闭的服务，升级后开机时重新打开 |

壁纸、屏幕保护程序、唤醒时要不要密码和 Spotlight 都和原生一样。安全方面的不同见[安全说明](../SECURITY.md)。

## 怎么看版本

- 终端运行 `ioreg -p IODeviceTree -n chosen -r -l`：`system-firmware-version` 是项目版本和 12 位提交号，`firmware-version` 是 DarwinBoot 和 UEFI 的钉住提交。
- `uname -v` 显示内核的项目版本和作者。项目的 kext 和相机应用的 Info.plist 也带项目版本和版权。
- `/Library/Application Support/onepluspad-2pro-macos/` 里的 `VERSION` 记着项目版本、提交号和 UTC 构建日期；同一目录还有项目和各组件的声明与许可（`NOTICE`、`LICENSE`、`LICENSES`、`components`）。这个目录和项目的应用、工具一样在 `BOOT.BIN` 里，随升级一起换；要确认当前载入的内核，看上面两条。

项目版本只有一个来源，是源码根目录的 `VERSION`；提交号是构建时仓库的 Git 提交，不包含本地没提交的改动。构建时可以用 `SOURCE_DATE_EPOCH` 固定构建日期。

## 怎么取日志

提 Issue 时请附上版本、安装形态（`--layout`）、复现步骤和相关的日志：

- **版本**：在终端运行 `ioreg -p IODeviceTree -n chosen -r -l`，复制 `system-firmware-version` 一行；或者附上 `/Library/Application Support/onepluspad-2pro-macos/VERSION` 的内容。
- **系统日志**：问题出现后尽快运行 `log show --last 10m --style compact > ~/Desktop/system-log.txt`，附上这个文件。
- **应用崩溃**：崩溃报告在 `/Library/Logs/DiagnosticReports` 和 `~/Library/Logs/DiagnosticReports`。
- **内核日志**：`sudo dmesg > ~/Desktop/kernel-log.txt`。
- **平板自己重启了**：重启后尽快运行 `sudo sysctl -n machdep.sm8750_last_reset machdep.sm8750_last_panic > ~/Desktop/last-reset.txt` 和 `sudo sysctl -n machdep.sm8750_last_console > ~/Desktop/last-console.txt`，附上这两个文件：前者写明上一次是怎么结束的（正常重启、内核 panic、看门狗或启动守卫的复位），后者是重启前的内核日志。
- **桌面突然退回登录界面**：这是窗口服务器退出，不是重启。附上 `/Library/Logs/DiagnosticReports` 里时间对得上的 `WindowServer` 报告和这时段的系统日志。
- **安装或升级出错**：附上 `tools/install` 在终端里的完整输出。不要附上 `--work` 里的备份文件。

附上之前去掉序列号、Wi‑Fi 名称、账户等个人信息。安全问题不要公开提 Issue，见[安全说明](../SECURITY.md)。

## 随仓的原厂固件从哪来，有什么权利

仓库的 `firmware/vendor/erhai/` 等处带有一些原厂文件：UEFI 配置、Adreno GPU 固件、Iris 视频解码固件、WCN7860 Wi‑Fi 固件、触控固件、功放和传感器配置、屏幕亮度配置。它们原样取自一加平板 2 Pro 的官方完整更新包 `OPD2413_11.C.34_1340_202607031844`，每个文件的来源分区、成员路径和 SHA-256 记在 [pins/stock-license-status.lock.toml](../pins/stock-license-status.lock.toml)，更新包的 SHA-256 记在同一文件的 `archive_sha256`。

这些文件标为 `LicenseRef-OnePlus-C34-Stock`。它只记录来源，不是许可，不授予任何权利：文件仍归一加、高通和它们的许可方所有，原来的条款照旧适用。我们没有找到允许再分发的许可；知道来源和哈希也不等于有权再分发。其中 Adreno 的 `gen80000_gmu.bin` 另适用高通随 linux-firmware 发布的许可 `LicenseRef-LICENSE.qcom`。

随仓提供它们，是因为每台一加平板 2 Pro 的这些文件都一样，这样每个用户不用自己下载整个更新包再提取。每台设备不同的校准、身份数据和凭据都不在仓库里，由安装器在你的平板上读取。权利人反对分发时，可以提 Issue 要求移除，我们会移除；这些文件仍可以从上面的更新包里取得。全文见 [LICENSES/LicenseRef-OnePlus-C34-Stock.txt](../LICENSES/LicenseRef-OnePlus-C34-Stock.txt)。
