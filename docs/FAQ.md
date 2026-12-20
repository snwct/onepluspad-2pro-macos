<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 常见问题

[English](FAQ.en.md)

## 支持哪些机型

一加平板 2 Pro（OPD2413）的 12 GB 和 16 GB 内存版本，256 GB 和 512 GB 存储都可以装；8 GB 内存的版本不支持。刷了海外版 OxygenOS 的 OPD2413（项目号 24976）也能装。安装器从平板读出容量和内存，不用另外选择。要求的完整清单见[准备](INSTALL.md#准备)。

OPPO Pad 4 Pro（OPD2409）和 OnePlus Pad 3（OPD2415）是社区适配的型号，维护者没有实机验证。它们和一加平板 2 Pro 是同一块主板，平板上的安装器自动认出型号；电脑路线构建时分别加 `--model opd2409`、`--model opd2415`。

安装器怎么认型号：项目号跟着刷入的 Android 版本走（刷了海外版 OxygenOS 的 OPD2413 也报 24976），不能用来区分型号；原厂分区表里 `super` 分区的结束位置各型号不同，刷系统也不会改，安装器按它认型号，再核对项目号是不是这个型号的。平板上安装时，欢迎屏的“型号”一行就是认出的型号。电脑路线的安装包按型号构建，型号不符时安装器拒绝并提示该加的 `--model`。

| 型号 | 项目号 | `super` 结束扇区 |
| --- | --- | --- |
| 一加平板 2 Pro（OPD2413） | 24926、24976 | 3617585 |
| OPPO Pad 4 Pro（OPD2409） | 24924 | 3643623 |
| OnePlus Pad 3（OPD2415） | 24976、24926 | 3228633 |

安装器只认这几种机型和它们的原厂分区表，别的设备都会被拒绝。别的 SM8750 设备也不能直接装：代码把芯片通用的部分和每块板子的部分分开了，移植到别的设备要写这块板子的参数和驱动，见[架构](ARCHITECTURE.md)和[参与贡献](../CONTRIBUTING.md)。

## 会清空数据吗，能装回 Android 吗

全新安装会清空 Android、Linux 和 macOS 的全部用户数据，安装器只备份分区表和启动分区，见[安装](INSTALL.md#安装)。

能装回原厂 Android：安装器把备份存在 ESP 上，在安装环境里选“恢复 Android”，会再擦一次 Android 数据，见[恢复 Android](INSTALL.md#恢复-android)。Bootloader 保持解锁。从电脑安装的平板用电脑上 `--work` 里的备份运行 `tools/install restore-android`。

## 为什么不提供系统镜像下载

本项目只发布源码、安装环境 `installer.img` 和不含 Apple 文件的预构建包。Apple 的文件由平板在安装时自己从 Apple 的服务器下载，内核集合、系统盘和启动载荷在平板上就地组装，所以没有可供下载的系统镜像。

组装出的系统（`BOOT.BIN`、内核集合和系统盘）不能分发：

- 它们含 Apple 的文件。macOS 的系统文件由你在本地从 Apple 获取，受 Apple 的软件许可协议约束；本仓库不包含、也不分发 Apple 的文件，是否符合 Apple 的许可由你自己确认。
- 它们把许可互不兼容的代码链在了一起。几个取自 Linux 的驱动是 GPL-2.0-only，编进内核集合后和 APSL-2.0 的 XNU、Apple 自己的内核扩展链接在一起，这样的组合不能再分发；具体文件列在 [NOTICE](../NOTICE)。

Release 的预构建包不含 Apple 文件，也没有和 Apple 内核扩展链接过；平板上的安装器和电脑路线的 `--prebuilt auto` 都用它。预构建包里有什么、怎样核对，见[架构](ARCHITECTURE.md#预构建包)。

## 没有 Linux 电脑能装吗

能。安装在平板上完成，电脑只运行一次 `fastboot boot installer.img`，Windows、macOS 和 Linux 上 Google 的 platform-tools 都可以，之后下载、组装和写盘都由平板自己做，见[安装](INSTALL.md#安装)。平板要连能上网的 Wi‑Fi。

只有电脑路线（自定账户和分区、换 macOS 版本并保留数据、源码构建）要 x86_64 Linux，见[构建](BUILD.md)。

## 平板连不上 GitHub 或下载很慢怎么办

平板安装器自己联网下载：从 GitHub Releases 下载本版的预构建包和 `installer.img`（约 120 MiB），从 Apple 的服务器下载系统文件（约 13 GiB）。本项目不提供镜像，网络能否访问这些地址需要自己解决：

- 换一个能访问 GitHub 的网络，例如在路由器上配置了代理的网络，或开着代理的电脑、手机共享出来的热点；
- 或者在电脑、手机上运行代理软件并允许局域网连接，在安装器 Wi‑Fi 屏的“HTTP 代理（可选）”里填它的地址和端口（例如 `192.168.1.10:7890`），这次的所有下载都经过它。只支持 HTTP 代理，多数代理软件的 HTTP 端口或混合端口都可以。

网络没有提供 DNS 时，Wi‑Fi 屏会直接提示。按 IP 地址填写的 HTTP 代理由代理解析域名，这时平板不需要 DNS。

## 能用 App Store 和 iCloud 吗

可以。Apple 账户、App Store 和基础 iCloud 服务（推送、日历、查找、iCloud 云盘等）都能用。平板没有 Apple 的安全芯片，依赖它的 iCloud 高级数据保护和 FileVault 不支持。

系统在线更新不能用：系统是安装时按固定的 macOS 版本组装的。本项目换 macOS 版本时，用电脑路线的 `tools/install update` 换系统并保留数据，或者只重装 macOS，见[升级](INSTALL.md#升级)。

应用可以从开发者的网站下载 arm64 版本安装，包括只有 ad-hoc 签名的应用。x86 应用不能运行。

## 默认账户和密码是什么

账户 `erhai`，密码 `yzddmr6`，是管理员。开机跳过设置助理，自动登录进桌面。

装好以后请在“终端”里运行 `passwd` 改掉密码。电脑路线可以在构建时用 `--recipe` 换成自己的账户设置，见[构建说明](BUILD.md#自定义账户与文件)。构建输出和安装包里有账户数据，请留在自己的电脑上。

## 装坏了怎么救

安装器出错就停下，写盘之前已经把分区表和启动分区备份到 ESP 上。原厂引导程序不会被改动，平板总能进 fastboot，总能再运行一次 `fastboot boot installer.img`，中断的安装从停下的地方接着做。按平板现在的状态，在[恢复](INSTALL.md#恢复)里找对应的一节；出错屏怎么看见[出错时](INSTALL.md#出错时)。自己解决不了时，带上出错屏的原因和 `EFI/erhai-installer/install.log` 提 Issue，见[怎么取日志](#怎么取日志)。

## 哪些不能用，有哪些限制

不能用：

- 依赖 Apple 安全芯片的 iCloud 高级数据保护（基础 iCloud 服务可用，见[上文](#能用-app-store-和-icloud-吗)）；
- 系统在线更新；
- FileVault 磁盘加密；
- x86 应用；
- 外接显示器的画面输出。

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
| Wi‑Fi 监管国家码 | 中国（CN） | 由安装时选的语言与地区决定（电脑路线由 recipe 的 `locale` 决定，见[构建说明](BUILD.md#自定义账户与文件)），装好后在系统设置里改地区不影响它。在别的国家使用时，安装时选对应的地区 |
| 账户的 SecureToken | 纯软件实现 | 默认账户与在“用户与群组”里新建的账户均使用纯软件的 SecureToken（无安全芯片保护，见 [SECURITY](../SECURITY.md)），以便“查找我的 Mac”等 LocalAuthentication 策略校验本机密码 |
| 锁屏延时 | 多了一项系统配置 | 没有安全芯片时系统会一熄屏就锁屏；有了这一项，锁屏按原生的延时 |
| 蓝牙 GATT MTU | 512（原生 527） | 官方键盘取下后走蓝牙时，它的 HID 报告描述符有 567 字节，超过 ATT 属性 512 字节的上限；MTU 为 517 时系统只读到前 516 字节，键盘和触控板都用不了。每次开机检查一遍 |
| 后台服务：watchdogd、mobileactivationd、prngseedd、xprotectd、endpointsecurityd，以及下载 Apple 智能模型的 modelcatalogd 和 ModelCatalogAgent | 关闭 | 前五个在这台平板上跑起来有害：反复重启、让调用它们的程序一直等待，或者退出时让内核出错。macOS 把所有不是虚拟机的 Mac 都算作支持 Apple 智能，会给这里没有的神经网络引擎下载几 GB 的模型，所以不下载模型，Apple 智能的功能显示为模型不可用；Spotlight 和 Siri 照常可用。触控 ID、NFC、蜂窝等服务照常运行，自己发现没有硬件，和没有这些硬件的 Mac 一样。清单和每项的原因见 `image/disabled-jobs`。升级时也会在开机时关闭；新版本不再关闭的服务，升级后开机时重新打开 |

新账户的默认壁纸是系统自带的静态壁纸 Mac Blue：动态壁纸常驻约 164 MB 内存，其中约 100 MB 是显存。动态壁纸都还在，可以在系统设置里换回。屏幕保护程序、唤醒时要不要密码和 Spotlight 都和原生一样。安全方面的不同见[安全说明](../SECURITY.md)。

## 原装键盘盖怎么复制粘贴

按 **左 Alt+C** 复制，按 **左 Alt+V** 粘贴。键盘盖按 Mac 的位置排列修饰键：空格两侧是 Command（⌘），外侧是 Option（⌥）。所以空格左边的 `Alt` 是 Command，再往左的 `Win` 是 Option，左 `Ctrl` 仍是 Control。

如果习惯用 **Win+C** 和 **Win+V**，可以临时互换两侧的 Command 和 Option。注意，右 `Ctrl` 默认是右 Option，互换后会变成右 Command。下例只匹配吸附的键盘盖，不改蓝牙键盘。

吸附键盘盖后，先在终端查看现有映射：

```sh
cover='{"VendorID":0x22d9,"ProductID":0x3869,"Transport":"Serial","PrimaryUsagePage":1,"PrimaryUsage":6}'
hidutil property --matching "$cover" --get UserKeyMapping
```

**只在匹配到一个设备且 `UserKeyMapping` 为 `(null)` 或空列表时继续。** 下列命令会替换该设备的全部 `UserKeyMapping` 映射。请在同一个终端窗口运行：

```sh
hidutil property --matching "${cover:?}" --set '{"UserKeyMapping":[
  {"HIDKeyboardModifierMappingSrc":0x7000000E2,"HIDKeyboardModifierMappingDst":0x7000000E3},
  {"HIDKeyboardModifierMappingSrc":0x7000000E3,"HIDKeyboardModifierMappingDst":0x7000000E2},
  {"HIDKeyboardModifierMappingSrc":0x7000000E6,"HIDKeyboardModifierMappingDst":0x7000000E7},
  {"HIDKeyboardModifierMappingSrc":0x7000000E7,"HIDKeyboardModifierMappingDst":0x7000000E6}
]}'
```

重启或移除键盘服务后，临时映射失效。要立即还原，先重新运行查询命令，确认只有上面四条映射再清空：

```sh
hidutil property --matching "${cover:?}" --set '{"UserKeyMapping":[]}'
```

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
- **安装或升级出错**：附上出错屏的“停在”和原因，以及 ESP 上的 `EFI/erhai-installer/install.log`（取法见[提 Issue](INSTALL.md#提-issue)）；电脑路线附上 `tools/install` 在终端里的完整输出。不要附上备份文件。

附上之前去掉序列号、Wi‑Fi 名称、账户等个人信息。安全问题不要公开提 Issue，见[安全说明](../SECURITY.md)。

## 随仓的原厂固件从哪来，有什么权利

仓库的 `firmware/vendor/erhai/` 等处带有一些原厂文件：UEFI 配置、Adreno GPU 固件、Iris 视频解码固件、WCN7860 Wi‑Fi 固件、触控固件、功放和传感器配置、屏幕亮度配置。它们原样取自一加平板 2 Pro 的官方完整更新包 `OPD2413_11.C.34_1340_202607031844`；OnePlus Pad 3 用的 Wi‑Fi 板级数据 `WCN7860/opd2415/bdwlan.elf` 取自 OnePlus Pad 3 的官方更新 `OPD2415_16.0.1.302(EX01)`。每个文件的来源分区、成员路径和 SHA-256 记在 [pins/stock-license-status.lock.toml](../pins/stock-license-status.lock.toml)，更新包的 SHA-256 记在同一文件的 `archive_sha256`。

这些文件标为 `LicenseRef-OnePlus-C34-Stock`。它只记录来源，不是许可，不授予任何权利：文件仍归一加、高通和它们的许可方所有，原来的条款照旧适用。我们没有找到允许再分发的许可；知道来源和哈希也不等于有权再分发。其中 Adreno 的 `gen80000_gmu.bin` 另适用高通随 linux-firmware 发布的许可 `LicenseRef-LICENSE.qcom`。

随仓提供它们，是因为每台一加平板 2 Pro 的这些文件都一样，这样每个用户不用自己下载整个更新包再提取。每台设备不同的校准、身份数据和凭据都不在仓库里，由安装器在你的平板上读取。权利人反对分发时，可以提 Issue 要求移除，我们会移除；这些文件仍可以从上面的更新包里取得。全文见 [LICENSES/LicenseRef-OnePlus-C34-Stock.txt](../LICENSES/LicenseRef-OnePlus-C34-Stock.txt)。
