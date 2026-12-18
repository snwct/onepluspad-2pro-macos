<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 在 Linux 或 Apple Silicon Mac 上构建

[English](BUILD.en.md)

安装、升级和恢复见[安装说明](INSTALL.md)。SDK 的 `settings_sha256` 仅校验 `SDKSettings.json`，不校验整个 SDK；获取来源为锁文件所列 Apple Developer Downloads。

在 x86_64 Linux 上于本仓目录运行 `tools/build`。主机需要 Python 3.12 以上、Git、GNU patch、GNU tar、cpio、dpkg-deb、make、C 编译器和 gcc-13、静态 busybox、x86_64 QEMU 及可读写的 `/dev/kvm`、mtools、libelf 运行库，以及本用户可用的 Docker 守护进程，且它能以 SYS_ADMIN、SYS_PTRACE 和 `seccomp=unconfined` 启动容器（Apple 链接器容器；rootless Docker 和 Podman 可能拒绝）。Docker 拒绝超过主机核数的 CPU 配额，而有几个构建容器要 8 个，所以主机至少需要 8 个 CPU。Ubuntu 24.04 上：`sudo apt install git patch tar cpio dpkg make gcc libc6-dev gcc-13 busybox-static qemu-system-x86 mtools libelf1t64 python3-cryptography liblzfse1 docker.io fastboot`。`tools/build bundle` 在第一步之前查完这些、磁盘空间和 Apple 输入，一次列出全部问题。`tools/pr-check` 运行的主机测试另需 `rustc`（`sudo apt install rustc`）。输入和输出目录均放在仓外。内核、驱动、板级固件在固定 Ubuntu 快照的本地 x86_64 容器里编译。复用上游源码缓存时，构建启动镜像预留约 8 GiB 工作空间。系统盘另外需要 Apple 输入和系统盘映像的空间。下载 IPSW 成员需要 Python cryptography 包，解密 AEA 成员还需要 liblzfse。构建产物（内核、驱动、内核集合、系统盘、空种子、项目映像、信任缓存等）按内容哈希缓存在输入目录的 `products/` 下，各输出目录共用，每类保留最近两份；更换源码或锁文件后使用新的输出目录，没有变化的部分直接从缓存取回。

## Apple Silicon 构建主机

在 Mac 上构建是社区贡献的第二种方式。维护者的发布和回归都在 x86_64 Linux 主机上进行，Mac 上的构建路径依靠社区测试。

安装 Python 3.12 或更新版本、Xcode 命令行工具和可运行 `linux/amd64` 镜像的 Docker Desktop。为 Docker 虚拟机分配至少 8 个 CPU 和 14 GiB 内存。在仓外本地 APFS 卷为新输出预留 75 GiB，输入和 Docker 镜像另计。两种主机使用同一套锁定 SDK。下载 IPSW 成员需要 Python 的 `cryptography` 包，LZFSE 解码由 macOS Compression 库提供。

编译器仍运行在锁定的 Linux 镜像中。在 Mac 上，离线图形编译容器经 Docker 标准输入输出请求沙箱中的 `ld-classic`，链接器从锁定的 CLTools 包提取。macOS 主机暂不支持单容器的系统盘：`volumes`、`desktop`、`bundle` 和带 Data 种子的 `boot` 请在 Linux 主机上构建，在 Mac 上运行会直接报错退出。Mac 上可以构建内核、内核集合、固件、不带种子的启动镜像、图形组件以及 Wi-Fi、旋转等工具。

## 目标平板的内存表

在目标平板上运行 Ubuntu，将 ABL 设备树直接传给构建主机上的提取器。输出 JSON 只含物理 DDR 区间、ABL 授权区及其与固定保留区的交集，省去设备身份与校准信息。

```sh
ssh user@tablet 'sudo -n cat /sys/firmware/fdt' | \
  python3 tools/erhai-memory.py --fdt /dev/stdin --output /path/to/inputs/erhai-memory.json
```

平板没装 Ubuntu 时，由 `tools/build bundle --serial DEVICE_SERIAL` 通过 RAM 安装器只读取出，见[独立安装器与安装包](#独立安装器与安装包)。`firmware`、`boot`、`desktop` 和 `bundle` 目标默认读取此文件。可用 `--memory-map /path/to/map.json` 指定同一目标机的另一份内存表。不同内存容量的机型分别取图。固件和 XNU 将内核集合放在首段高位授权区，跳过跨度内的洞，并在 EFI 交接后回收可用低页。最终 EFI 图保留 Runtime 与仍在使用的设备缓冲，内核按实际接管的低页计入 VM。安装包记下构建所用内存表的摘要；安装和升级在写入之前与平板实际的内存表比对，不符即拒绝。内存表相同的平板可共用同一安装包（安装时按机生成身份）；内存表不同时须重新构建。

## 完整桌面构建

要生成安装包，直接运行[`tools/build bundle`](#独立安装器与安装包)，它包含这一步。按下表准备输入后，在本仓运行一条命令。使用新的输出目录和支持稀疏文件的本地文件系统。源码、工具链、固件、图形库、APFS 系统卷和启动镜像全部在本地构建。除输入归档和 Docker 镜像外，建议预留约 70 GiB 工作空间。

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/build --persistent-data
```

产物为 `boot-persistent.img`、系统盘 `desktop/volumes/disk.img`（以存储的形式装在 `macos` 分区）、它的空种子 `desktop/volumes/scratch-disk.img` 和项目映像 `desktop/volumes/scratch-project.img`。启动镜像带着空种子（只说明系统盘的大小，内容全在存储里）、项目映像（项目自己的组件，启动时只读叠在项目专属的目录上）及其对应的 `graphics.trustcache`。驱动只接受 Apple APFS 类型、名为 `macos` 的分区，空种子只配它自己大小的系统盘存储，从不新建或重置存储。桌面只有这一种持久配置。

默认配方自动登录默认账户（见 [FAQ](FAQ.md#默认账户和密码是什么)）并跳过系统设置助理，开机直接进入桌面。指定自己的账户设置或其他文件可传入 `--recipe /path/to/private.toml`。输出含账户数据，以及本地组装的 Apple 和原厂组件，请保存在本地。构建仅生成主机文件，不操作平板。

## 从 ESP 加载桌面

`boot` 与 `desktop` 传入 `--reset-after 0` 启用常驻模式与启动守卫（默认 300 秒定时复位与自动回退机制见[启动守卫与回退](ARCHITECTURE.md#启动守卫与回退)）。

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/build --esp --persistent-data --reset-after 0
```

此次构建生成 `boot-esp-persistent.img` 和独立的 `BOOT.BIN`。前者包含 shim、板级 UEFI 和 ABL 设备树，后者包含 KC、Apple 设备树、系统盘的空种子、项目映像和信任缓存。`tools/build boot` 同样接受 `--esp`，可传入已有的空种子、项目映像与信任缓存。

在 macOS 上，启动镜像和 `BOOT.BIN` 成对发布到输出目录下的 `boot-esp-persistent/` 或 `boot-esp/`。同时读取两个文件时，请先解析一次该目录引用。每次成功重建会在构建目录中保留上一代产物。

ESP 固件单独构建到 `firmware-esp/`，产物为 `erhai-esp.fd`。已有输出目录中的内核、匹配的内核集合、图形和系统盘可继续使用。UFS 读盘源码随仓在 `firmware/ufs-loader/`。UEFI 按 GPT 类型及 `macos_esp` 名称识别只读窗口，从 FAT32 文件 `EFI/DARWIN/BOOT.BIN` 读取载荷。

需要生成本地 FAT32 分区镜像时，安装 mtools，从目标设备现有 GPT 取 ESP 的首块及块数（均为 4096 字节块），代入以下命令。工具从生成的镜像读回载荷并校验 SHA-256。

```sh
tools/esp-image /path/to/build/BOOT.BIN /path/to/build/esp.fat \
  --first-lba "$esp_first_lba" --blocks "$esp_blocks"
```

## 输入

克隆包含 C.34 的 UEFI 配置、四个 Adreno 固件、六个 WCN7860 文件、NT36536 触控固件和 Iris VPU 视频解码固件，位于 `firmware/vendor/erhai/`。构建直接读取并核对这十三项。原厂分区、成员路径和 SHA-256 见[固件清单](../pins/vendor-firmware.lock.toml)。需要从平板复原其中的 UEFI 配置和 GPU 固件时，见[复原随仓的原厂固件](#复原随仓的原厂固件)。

本地输入放在 `--inputs` 指定的目录。构建按需下载其余固定依赖。版本、URL、文件名和 SHA-256 见 `pins/kernel-build.lock.toml`、`pins/apple.lock.toml` 和 `pins/firmware.lock.toml`。

| 输入目录内的路径 | 来源和用途 |
|---|---|
| `iPhoneOS26.5.sdk/` | Xcode 26.5 的 iPhoneOS SDK，位于 `Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/`，供 XNU 使用。在 Linux 上用 `tools/apple-sdk` 从 `.xip` 取出（见[下文](#在-linux-上取得-apple-sdk)）。 |
| `MacOSX26.1.sdk/` | Xcode 26.1 的 macOS SDK，位于 `Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/`，供内核扩展和桌面程序使用。在 Linux 上用 `tools/apple-sdk` 取出；从 Mac 复制时复制 SDK 目录内容并保留内部符号链接。 |
| `Kernel_Debug_Kit_26.5.2_build_25F84.dmg` | Apple Developer Downloads 的同版 KDK（需要登录）。`.dmg` 原样放在此处：构建在 Linux 上直接读取它并核对 SHA-256。 |
| `erhai-memory.json` | 本机内存表，见[上文](#目标平板的内存表)。 |
| `CLTools-052-59890.pkg` | 可选，固定版 Apple Command Line Tools 软件包。构建从中提取内核运行库。 |
| `apple/<构建号>/<文件名>` | 可选，从 Apple 锁文件指定的同版 IPSW 提取的成员。内核集合使用 `26A434/kernelcache.release.vma2` 和 `26C62/kernelcache.release.mac17j`。系统卷的 Apple URL 失效时，提供 26C62 的三个系统镜像（明文名见锁文件）、静态信任缓存以及 System 和 App 信任缓存。 |
| `ubuntu-pad2pro-v1.0.1-setup-boot.img` | 可选，锁定的一加 Ubuntu 发布版 setup boot 镜像。RAM 安装器用其中的 Linux Image 和设备树，macOS 启动镜像用其中的设备树作 ABL 设备树；两者都核对 SHA-256。 |

离线构建可以把其余锁定文件按 `filename` 放入输入目录。可选的 Git 缓存放在 `git/` 下，名称为 `builder`、`xnu`、`bootstrap_cmds-linux`、`cctools-port-linux`、`refer-libdispatch`、`refer-libplatform`、`refer-AvailabilityVersions`、`ArmCpu`、`ArmDTPlatform`、`native` 和 `lzfse`。`git/uefi/` 是 UEFI 源码及按固件锁文件路径检出的子模块。构建器的固定提交和它自己的锁文件确定 Linux 工具适配层、cctools、MIG、平台库和生成的 IIG 头文件。

### 在 Linux 上取得 Apple SDK

从 Apple Developer Downloads 下载 Xcode 26.5 和 Xcode 26.1 的 `.xip`（链接见 `pins/kernel-build.lock.toml`，需要登录），用一条命令取出：

```sh
tools/apple-sdk --inputs /path/to/inputs Xcode_26.5_Apple_silicon.xip Xcode_26.1_Apple_silicon.xip
```

`.xip` 是 xar 归档，其 `Content` 成员是 cpio 归档的 pbzx 流。工具并行解压这个流，直接读取 odc cpio 并解析跨目录硬链接，只留下 `iPhoneOS*.sdk` 和 `MacOSX*.sdk` 目录，再按 `SDKSettings.json` 的 SHA-256 与锁文件一致才装入输入目录。其他版本的 SDK 报告后丢弃，已就位的 SDK 跳过，只保留 SDK 目录。之后不再需要 Xcode 归档。Command Line Tools 的 `.pkg` 是同样的 xar、pbzx、cpio 层次，也能这样读取；其中的 macOS SDK 同样只有与锁文件一致才采用。

### 复原随仓的原厂固件

常规构建不需要这一步。以下命令在单独的输入目录里从平板的 Ubuntu 复原随仓的 C.34 UEFI 配置和四个 Adreno 固件，供比对或维护：

```sh
python3 tools/stock-inputs.py --ssh user@tablet --inputs /path/to/inputs
```

平板需要 Python 3、`lsblk` 和 SSH 访问，压缩的固件用平板上的 `zstd` 解包。SSH 账户须能读取活动 UEFI 分区，直接读取权限不足时工具尝试 `sudo -n cat`，分区属性必要时用只读的 `sudo -n blkid -p` 查询；输出都留在构建主机。工具从内核命令行、bootconfig 和设备树核对活动槽；这台设备的引导器有时省略槽号，这时按两个 boot 分区的 GPT 活动位和不可启动位识别唯一的活动槽，再从对应的 `uefi_a` 或 `uefi_b` 提取 `SecParti.cfg`。GPU 固件从 `/usr/lib/firmware/qcom` 读取，包括 `sm8750/erhai` 下该型号签名的 ZAP；通用 Linux 固件即使同名，内容也可能与 C.34 不同。工具列出仍缺的文件，已核对成功的输入可以继续用。

仓内 `firmware/vendor/erhai/audio/` 还有 odm 的 AW88261 型号配置。构建时校验它的 SHA-256，编进音频驱动；功放的电压和电流校准值在启动时从各芯片的 efuse 读取。[成员与来源](../pins/audio.lock.toml)

### 复用 Apple 加密镜像

把锁文件指定的 `.dmg.aea` 放在 `inputs/apple/<构建号>/`。已有对应的 Apple FCS PEM 时，放进 `inputs/apple/<构建号>/keys/<完整 .aea 文件名>.fcs.pem`。构建器核对密文和密钥摘要，在输出目录解密；没有本地密钥时从 Apple 获取。已解密的镜像也可以按锁文件的明文名放在同一构建号目录。[Apple 成员及摘要](../pins/apple.lock.toml)

## 内核、固件和启动镜像

```sh
tools/build boot --inputs /path/to/inputs --output /path/to/build
```

入口构建打过补丁的 arm64e XNU，链接 ArmCpu、ArmDTPlatform，编译原生驱动，经仓内 `tools/build-support/kc/` 链接器脚本生成 mac17j 内核集合，再编入带 DarwinBoot 的板级 UEFI。产物 `boot.img` 为临时启动用的 Android v2 镜像。不提供 Data 种子时执行诊断内核启动。仅构建一个组件可将目标改为 `kernel`、`collection` 或 `firmware`，对应产物为 `builder/out/k27/kernel.macho`、`kernelcollection.bin` 和 `erhai.fd`。

打包已配好的桌面时，加 `--persistent-data --data-seed /path/to/scratch-disk.img --project-image /path/to/scratch-project.img --trust-cache /path/to/graphics.trustcache --root-image /path/to/disk.img`。空种子、项目映像和信任缓存须与准备好的系统盘匹配。`desktop` 会自动生成相互匹配的输入。

桌面构建先完成 bundle 元数据、签名和所有文件覆盖，再组装系统盘，最后只读扫描系统盘的 System、Preboot、Data 卷和项目映像中的 Mach-O，按 XNU 的 CodeDirectory 算法选择生成信任缓存。打包器读取实际生成的启动载荷，检查其中的空种子与扫描时一致，并逐项核对嵌入的信任缓存；缺项会列出路径并使构建失败，已有产物不会被覆盖。`inventory.json` 保存清单；`non-user-executable.json` 单列没有用户态 CodeDirectory 的 GPU 着色器、启动内核及未被选择的无签名 x86 FAT 切片（对应 ARM64 切片仍检查）。任何无签名 ARM64 用户程序都会失败。直接调用 `tools/boot-build-kc.py` 打包空种子时也必须提供 `--root-image` 和最终扫描生成的 `--trust-inventory`。系统盘装好后如另行替换程序，必须按替换后的内容重新生成信任缓存。

## APFS 系统卷

Linux 构建主机需要 x86_64 QEMU、可访问的 `/dev/kvm`、busybox-static、GNU tar、cpio、make、gcc-13、dpkg-deb，以及内核工具使用的 libelf 运行库。`desktop` 和 `volumes` 从固定 Ubuntu 快照取得辅助虚拟机的内核镜像、通用头文件及 amd64 generic 头文件，将三份包（约 31.5 MiB）解到输出目录，再编译 APFS 模块。构建主机可以继续使用自己的内核。离线构建时，将 `pins/image-tools.lock.toml` 中三项 `guest.debs` 的文件按原名放在 `--inputs` 目录。APFS 读写在一次性 Linux 辅助虚拟机内对本地镜像执行。

macOS 主机暂不能组装或扫描系统盘，见 [Apple Silicon 构建主机](#apple-silicon-构建主机)。

```sh
tools/build volumes --inputs /path/to/inputs --output /path/to/build
```

产物为 `volumes/disk.img`（系统盘：ISC 容器装 xART、Hardware；主容器是 Apple 的 OS 容器扩容而成，装 System、Data、Preboot、VM，System 与 Data 同组）、`volumes/disk.json`（两个容器的位置和各卷）、`volumes/scratch-disk.img`（同样大小的空种子）、`volumes/scratch-project.img`（压紧的项目映像，配方里有 `volume = "Project"` 的文件时生成）和 `volumes/apple.trustcache`（Apple 模块）。Apple 的 System 卷只写入卷组字段；OS 和 App cryptex 放进 Preboot 的 `Cryptexes/`，System 卷的 `/System/Cryptexes` 链接正指向那里。`--cryptex-in-system` 改为把 OS cryptex 铺进 System 卷（会改动该卷，默认关闭）。系统盘大小由 `--layout` 算出，也可用 `--disk-size-mib` 指定。账户设置和本地文件覆盖通过私有 `--recipe /path/to/desktop.toml` 提供。卷内写入文件只经过 `image/apfs_vm.py` 的 `volume_job`；容器的布局、扩容、加卷和入组由 `image/system_disk.py` 直接改映像文件。APFS 工具可从锁定的 Git 提交构建，也可在输入目录放入对应的 `apfsprogs-1bd1c1c2.tar.gz` 和 `linux-apfs-rw-03187127.tar.gz`。

## 图形用户态源码

```sh
tools/build graphics --inputs /path/to/inputs --output /path/to/build
```

`metal` 编译仓内的 Metal 前端与桥接源码（`userland/metal/NativeMetal`）和插件入口（`userland/metal/macOS-DroidVM`），按 `userland/metal/patches/series` 给固定的 metal2vulkan 打补丁，生成支持单平面 IOSurface 的前端、插件入口、错误报告模块和 arm64e Rust 静态桥接库。前三个对象位于 `metal/`，桥接库位于 `metal/builder/out/metal/bridge/target/arm64e-apple-darwin/release/`。在线构建从 Rust 官方源取得固定日期的 nightly，通过 Cargo.lock 获取 crates。离线可提供 `git/metal2vulkan`、标准 `rustup/` 和 `cargo/` 缓存（含 rust-src 和 crates 注册表）。

`turnip-source` 取锁定的上游 Mesa，按顺序打上 `userland/turnip/patches` 里的补丁（每个文件写明来源），再准备原生驱动 ABI 头文件，输出位于 `turnip/mesa` 和 `turnip/abi`。可提供 `git/mesa` 作为本地镜像。`turnip` 使用 Darling 内的 Apple ld-classic 编译链接 arm64e 动态库。`graphics` 另外链接原生 Metal bundle，用固定版本的 rcodesign 完成封装签名，并构建固件加载器和 Metal 探测工具，输出位于 `graphics/`。本段可选的本地下载缓存为 `debs_20260608.zip` 和 `apple-codesign-0.29.0-x86_64-unknown-linux-musl.tar.gz`。Darling 在独立本地 Docker 容器中使用 SYS_ADMIN 和 SYS_PTRACE 运行。Linux 交叉编译器通过本地链接请求套接字调用 ld-classic。

### 导出 A830 内置着色器包

在构建主机运行以下命令。平板需运行 macOS，并有可加载 arm64e 驱动的 Python 3。先构建 `turnip` 取得源标识，再从 `graphics` 取已签名的动态库。这两步和最后的重建使用同一份源码、输入和构建镜像。

```sh
unset TU_BUILTIN_PACK
out=/path/to/build
inputs=/path/to/inputs
tools/build turnip --inputs "$inputs" --output "$out"
tools/build graphics --inputs "$inputs" --output "$out"
ssh user@tablet 'mkdir -p turnip-export'
scp tools/erhai-turnip-export "$out/turnip/tu-builtin-source-id" \
    "$out/graphics/NativeAdrenoMetal.bundle/Contents/MacOS/libvulkan_freedreno.dylib" \
    user@tablet:turnip-export/
ssh user@tablet 'cd turnip-export && python3 erhai-turnip-export ./libvulkan_freedreno.dylib builtins.pack'
scp user@tablet:turnip-export/builtins.pack "$out/builtins.pack"
TU_BUILTIN_PACK="$out/builtins.pack" tools/build graphics --inputs "$inputs" --output "$out"
```

导出工具用指定的驱动创建 Vulkan 设备，调用驱动导出并校验着色器包，再把包内源标识与动态库旁的 `tu-builtin-source-id` 对照。匹配后才写入目标文件。成功退出码为 0，参数错误为 2，其余失败为 1。

## 内核源码

```sh
python3 tools/xnu-tree sync /path/to/xnu
```

内核锁文件确定 Apple 提交，补丁按主题命名，顺序只看 `series`。已有 XNU 检出时，加 `--reference /path/to/xnu-git` 复用。在生成的树里修改并提交后，运行 `python3 tools/xnu-tree export /path/to/xnu` 按提交主题导出本地补丁并更新 `series`。

追加仅修改实现的 XNU 补丁后，可运行 `tools/build kernel-update --inputs /path/to/inputs --output /path/to/build`，将干净的派生树快进并增量编译改动的内核对象。再运行 `boot` 或 `desktop` 重链集合。存储驱动源码及共用存储头文件的改动会触发对应对象重编。更换工具链、内核头文件、图形源码或账户及卷配方时，使用新的输出目录。

## 在现有 Data 卷上增加 Wi-Fi（开发调试）

新建 `desktop` 已包含 Sm8750Wifi、Sm8750WifiEthernet、WCN7860 固件、固件加载器、supplicant、桌面开关、CoreWLAN 入网程序和 launchd 服务；常规更新请用 `tools/install update` 更换 `BOOT.BIN`（只读项目映像），见[升级](INSTALL.md#升级)。下面的独立 `wifi` 目标仅用于开发调试已有持久 Data 时单独构建内核集合与 Wi-Fi 文件，需传入当前使用的信任缓存：

```sh
tools/build wifi --persistent-data --inputs /path/to/inputs --output /path/to/build \
  --trust-cache /path/to/current.trustcache
```

产物为 `kernelcollection-persistent.bin`、`wifi/install.tar` 和 `wifi/wifi.trustcache`。合并后的信任缓存保留原有模块，加入四个 Mach-O 程序的 CDHash。打包时使用这一套内核集合与信任缓存，并沿用原 Data 种子。默认 Wi‑Fi 启动参数以 [`tools/build`](../tools/build) 为准，其中 `sm8750-wifi-country=<国家码>` 随桌面系统地区设置（简体中文为 `CN`）。桌面开关及入网程序从 Sm8750Wifi80211 查询实际 BSD 接口名。

在 macOS 上以 root 执行 `/usr/bin/tar -xpf /path/to/install.tar -C /`，将 16 个 Wi-Fi 文件装入 Data。下次用匹配内核集合及信任缓存启动时，launchd 自动加载服务。若当前系统已经使用这套内核集合及信任缓存，解包后可直接注册：

```sh
for job in com.unixnu.sm8750-wifi-join com.unixnu.sm8750-wifi-supplicant \
           com.unixnu.sm8750-wifi-controls org.erhai.wcn7860-firmware \
           com.unixnu.sm8750-airportd-kick; do
  /bin/launchctl bootstrap system "/Library/LaunchDaemons/$job.plist"
done
```

回退时恢复此前的启动载荷，并删除 `tar -tf install.tar` 所列的 Wi-Fi 文件。如果安装前已有同名文件，请先备份。网络凭据保存在 macOS 本机。Wi-Fi 用户态服务直接在仓内 `userland/wifi-services/` 维护。

## 通过 USB NCM 传输安装包

桌面启动参数 `sm8750-usb-net=1` 启用 USB 以太网。在 Linux 构建主机上连接平板，为 NCM 接口添加临时 IPv6 链路本地地址，并在该接口提供安装包。

```sh
ncm=$(ip -o link | awk '/link\/ether 02:50:49:41:4e:03 / {gsub(/:$/, "", $2); print $2; exit}')
test -n "$ncm" || exit 1
managed=$(LC_ALL=C nmcli -g GENERAL.NM-MANAGED device show "$ncm" 2>/dev/null) || managed=no
if [ "$managed" = yes ]; then sudo nmcli device set "$ncm" managed no || exit 1; fi
sudo ip link set "$ncm" up && sudo ip -6 addr add fe80::1/64 dev "$ncm" nodad || exit 1
python3 -m http.server 8765 --bind "fe80::1%$ncm" --directory /path/to/build/wifi
```

macOS 会自动配置链路本地地址。按设备端 MAC 找到 NCM 接口，用该接口下载文件。

```sh
ncm=$(/sbin/ifconfig -a | awk '/^[^[:space:]]/ {n=$1; sub(/:$/, "", n)} /ether 02:50:49:41:4e:02/ {print n; exit}')
test -n "$ncm" || exit 1
/usr/bin/curl --noproxy '*' --interface "$ncm" -fS "http://[fe80::1%25${ncm}]:8765/install.tar" -o /private/tmp/wifi-install.tar
```

传输结束后，在 Linux 主机按 Ctrl-C 停止服务，在同一终端删除临时地址并恢复原有的 NetworkManager 管理状态。

```sh
sudo ip -6 addr del fe80::1/64 dev "$ncm"
if [ "$managed" = yes ]; then sudo nmcli device set "$ncm" managed yes; fi
```

### 内置扬声器与 ADSP 固件

`ErhaiAdsp` 启动时通过 `NativeUfs` 只读加载平板自己的原厂 `modem_a` 分区里的分段 ADSP 和 DTB 镜像（读不到再用 `modem_b`），所以构建不打包 ADSP 固件。功放配置编进了音频驱动，不需要另装文件。WCD9390 双麦通过标准系统音频接口提供 48 kHz 双声道输入，板级路由来自 `board.toml`，不需要额外提取固件。[音频输入清单](../pins/audio.lock.toml)，双麦来源见 [NOTICE](../NOTICE)

## 蓝牙与待机（WCN7860 / `s2idle`）

桌面构建默认包含 `Sm8750Bluetooth`（直接从原厂 `bluetooth_a` 分区加载 WCN7860 固件，在内核侧向原版未修改的 `BlueTool` 和 `bluetoothd` 提供 POSIX H4 串口兼容垫片，无须用户态补丁包）、`Sm8750Policy` 及 `s2idle` 系统待机支持（默认启动参数见 [`tools/build`](../tools/build)）。更新蓝牙驱动只需重新链接内核集合（`tools/build collection`）并刷新启动包；开发构建（`--development`）额外启用的调试项（含 `/usr/local/bin/erhai-bt-probe`）见[安全说明](../SECURITY.md)。并行度默认按 `ERHAI_BUILD_JOBS` 或宿主全部 CPU 核数设置。

## 原生显示（DPU 零拷贝与 PCC）、硬件视频解码、传感器与 USB 主机

桌面启动配方默认启用以下四项原生子系统，完整启动参数以 [`tools/build`](../tools/build) 为准（命令行超过 896 字节上限时，`tools/boot-build-kc.py` 自动将溢出参数写入 ADT `/chosen/erhai-boot-args`，由 XNU `PE_boot_args_extend()` 合并至 4096 字节缓冲区）：

- **原生显示链（`Sm8750Dpu` + `NativeGopDisplay`）**：启用 4 条 VIG 主管线零拷贝 `'&BGA'` 帧翻转、`DMA4+DMA5` 硬件光标平面（`IOMFBNumLayers.MaxNumLayers=2`）与 DSPP 色彩矩阵（适配 macOS 27.3 120 字节 `IOMFBColorFixedMatrix`），ADT `gop.toml` 声明面板物理尺寸 `274x193 mm`。
- **硬件视频编解码（`Sm8750Video` SM8750 Iris VPU 3.5 + VideoToolbox）**：默认在开机时保留解码器的 256 MiB DMA 缓冲并将硬件解码器发布到 VideoToolbox（`kern.sm8750_video_vt` 为 `2`；如需退回软件解码并跳过 256 MiB 缓冲，改用 `sm8750-video-vt=0`）。`vpu35_4v.mbn` 固件随仓提供（位于 `firmware/vendor/erhai/Sm8750Video/vpu35_4v.mbn`，哈希钉在 `pins/vendor-firmware.lock.toml`），构建时核对哈希并打入项目映像的 `/Library/Firmware/Sm8750Video/vpu35_4v.mbn`，所有启动路径自动携带，无须手工提取。
- **传感器、自动亮度与自动旋屏（`Sm8750Sensors` + `Sm8750Rotate`）**：将环境光传感器发布为原生 `IOHIDEventService` 交给 CoreBrightness 自动调节亮度。安装器和 `update` 会自动读取本机校准、生成私有 `erhai-sensors.pack` 并写入 `macos_esp` 的 `/EFI/DARWIN/erhai-sensors.pack`；手动生成用 `python3 drivers/soc/sensors/make-erhai-sensor-pack.py`（**切勿提交到公开仓**）。自动旋屏守护进程 `sm8750-rotated` 与 `ErhaiTouchHID` 四角度触控旋转随项目映像构建并经 `tools/install update` 升级；独立 `tools/build rotate` 仅作开发调试。
- **USB-C 主机角色与 Apple xHCI（`Sm8750UsbHost` + `Sm8750XhciHost`）**：通过 `ErhaiPower` 共享 UCSI 与端口事件在设备模式（NCM/HID）与主机模式（`Sm8750XhciHost`，`AppleUSBXHCI` 子类）间切换。

## 背光标定

Erhai 两颗 KTZ8868 使用随仓的 C.34 型号亮度表及同机原厂寄存器映射。构建自动生成匹配表，默认接入系统亮度调节和显示电源事件，无须从用户设备提取。表内 nits 为厂商标定，使用完整 2048 档范围；绝对出光亮度随面板而异。来源见 `drivers/board/erhai/backlight/vendor/` 各文件的 `.license` 和 [NOTICE](../NOTICE)。

## 键盘盖

桌面构建自动包含键盘盖驱动及其共享 ADSP 依赖。键盘盖自身的 MCU 固件保留在外设中，无须用户提取或另外刷写；键盘盖与扬声器共用 `ErhaiAdsp` 的运行时加载链，见[内置扬声器与 ADSP 固件](#内置扬声器与-adsp-固件)。驱动处理固件服务启动、键盘连接与控制应答，分别发布键盘（含媒体键与 Caps 状态）和五槽多点触控板 HID 端点。

## 版本标识

项目版本从根目录 `VERSION` 读取，提交号在构建时读取 Git HEAD。XNU、KC、相机 App 和 Data 种子共用此来源。用户可通过 `ioreg`、`uname -v` 及 `/Library/Application Support/onepluspad-2pro-macos/VERSION` 查版本；参见[怎么看版本](FAQ.md#怎么看版本)。

项目 bundle 的版权来自各驱动 JSON 描述文件的必填 `copyright` 字段；外部描述文件仍从钉住源码取得时，本地同名 JSON 只声明 bundle 元数据。相机使用 `APP_CONFIG` 中的同名字段。纯原创组件显式写空字符串，构建追加项目版权；缺字段或字段非字符串会失败。

## 独立安装器与安装包

安装主机仅需 Python 和 fastboot。安装包在构建主机上用一条命令生成：

```sh
tools/build bundle --inputs /path/to/inputs --output /path/to/build \
  --layout linux-macos --serial DEVICE_SERIAL
```

`--layout` 支持四种形态：`macos`（单系统）、`android-macos`、`linux-macos` 和 `android-linux-macos`；另支持 `--disk-gib 256|512`（默认 `512`）、`--disk-sectors`、`--android-gib` 与 `--linux-gib` 自定义各系统容量。命令在第一步之前检查主机程序和库、Docker 和平台专用工具（Linux 还检查 Apple 链接器容器的权限和 `/dev/kvm`）、输出目录和 Docker 所在文件系统的剩余空间、内存表或 `--serial`，以及 Apple 输入及其 SHA-256，一次列出全部问题后退出，不开始构建。随后先构建 XNU 内核：这一步用到 iPhoneOS SDK 和 KDK，Apple 输入有问题时几分钟内就停下。然后构建 `stage0.bin` 和带发布的 Linux 内核的 RAM 安装器；然后构建桌面，固定为安装所用的配置（`--esp --persistent-data --reset-after 0`）；最后将 `UniXNU.efi`（含 Linux 布局另加 `Ext4Dxe.efi`）、`unixnu.toml`、`stage0.bin`、`boot-esp-persistent.img` 和系统映像打包到输出目录的 `bundle-<layout>/`，并打印安装预览命令。系统盘大小按布局和磁盘与分区参数自动计算，取 `macos` 分区容得下的最大值：同一次构建组装这个大小的系统盘，再生成它的空种子。安装包不带任何一台平板的身份：设备树里的 ECID（XNU 由它算出硬件 UUID，蓝牙地址也由它派生）和 Wi‑Fi 地址是占位值，安装时由安装器为每台平板生成，见[安装](INSTALL.md#安装)；同内存表的平板可共用同一安装包，内存表不符须重编，见[目标平板的内存表](#目标平板的内存表)。

`--inputs` 里没有内存表 `erhai-memory.json` 时，`--serial` 让命令在 RAM 安装器构建好之后、桌面构建开始之前，临时启动平板一次，只读取出内存表存入 `--inputs`，平板随后回到 fastboot。为此在开始前把平板置于 bootloader fastboot 并接好 USB，主机按[准备](INSTALL.md#准备)装好串口规则。已有内存表（例如按[上文](#目标平板的内存表)从 Ubuntu 取得）时可以省略 `--serial`，命令不碰平板。

在已经跑过 `desktop` 的输出目录上，内核、驱动、固件、图形库和系统盘按各自的输入核对后复用，系统盘大小与布局不符时重建，随后重打 BOOT.BIN。RAM 安装器、启动镜像和安装包每次重新生成。同一输出目录先后打两种布局时，系统盘和 BOOT.BIN 按后一种重建；先打好的安装包自带 BOOT.BIN 和系统盘存储，不受影响。加 `--dry-run` 先做上述检查，再只列出将执行的命令，以及系统盘会复用还是重建。

`--esp-files /path/to/esp-files` 把其他各机共用的 ESP 文件按相对路径放入安装包。安装包里的文件每台平板都一样：传感器包和身份文件由安装器按每台平板生成，不要放进这里，否则装的每台平板都会用同一台的校准。`--recipe` 的用法与 `desktop` 相同。

默认构建已包含 USB NCM 网络与内核日志；`--development` 额外开启无认证 USB root shell、远程 HID / 触控 / 键盘注入并打入 `erhai-bt-probe`，仅用于开发者调试测试机，日常使用不要打开，完整边界见[安全说明](../SECURITY.md)。

开发构建的 `boot` 与 `desktop` 还接受 `--boot-arg NAME[=VALUE]`（可重复）：追加一个内核启动参数，与默认参数同名时替换默认值。

安装包可能很大，且含 Apple 文件和本机输入，始终留在本地。使用方法见[安装](INSTALL.md#安装)。离线回归不触碰设备：

```sh
python3 tests/installer/test_install.py --logs /path/to/private-test-logs -v
python3 tests/installer/test_transport.py -v
```

第一条还可用 `--recorded-gpt /path/to/private-gpt-capture.txt` 输入同机 `sgdisk --print`、`--info` 和 `lsblk` 读数；源码夹具仅保留通用几何，真实设备 GUID 留在本地日志。

### 分步构建（开发者）

`bundle` 依次执行下面各步；单独修改或排查其中一步时可以手动运行。这些步骤在构建主机和锁定的 Linux 容器中完成。内存安装镜像用钉住的发布 Linux Image 和设备树，无已装 Ubuntu 的依赖；`boot/installer/socinfo.ko` 是同一发布的模块，换内核时一起换（见 `pins/installer.lock.toml`）。BusyBox、发行版 `sgdisk` 及其运行库见 `pins/installer.lock.toml`，所有文件按锁下载和核对，不修改主机软件包。

```sh
python3 tools/installer-build --inputs /path/to/inputs --output /path/to/ram-installer
```

输出 `installer.img`、`initramfs.cpio.gz`、`initramfs.list`、`root/init` 和 `build.json`。RAM 环境通过 ACM 串口通信，不自动挂载内部文件系统；磁盘先设为只读。主机 900 秒没有发来命令，或一条命令运行满 900 秒时，它普通复位回到 fastboot（可用 `--session-seconds` 调整）；它还带 Gunyah 看门狗喂狗和明确的 `RESTART2("bootloader")` 回程工具。短时维护启动禁用深 idle，避免 hypervisor 在全机 idle 时冻结看门狗。首次用只读检查入口，必要时同时提取本机内存授权图：

```sh
python3 tools/install inspect --serial DEVICE_SERIAL \
  --installer-image /path/to/ram-installer/installer.img \
  --memory-output /path/to/memory.json
```

将它作为桌面构建的 `--memory-map`；不再需要先从已装 Ubuntu 读取。准备匹配的 `disk.img`、`BOOT.BIN`、`stage0.bin`、生产配置 `boot-esp-persistent.img` 以及含 `EFI/UniXNU/UniXNU.efi`（Linux 布局另含 `Ext4Dxe.efi`）的 ESP 固件目录后，安装时由主机上的 `tools/boot-hook.py` 生成最终 `boot_a`（含 Android 布局用 `--android` 保留原厂 Android v4 内核，不含 Android 布局用 `--no-android`），并先经 `fastboot boot` 临时启动核验默认系统健康后才写入 `boot_a`：

```sh
tools/build stage0 --inputs /path/to/inputs --output /path/to/build
```

开发时在已装好的平板上临时启动一个构建，不改 ESP：把 `BOOT.BIN` 和启动它的 `UniXNU.efi` 一起放进只供 `fastboot boot` 用的镜像（不封装 AVB，最大 240 MiB）。这次启动只从 ESP 读本机身份和菜单；复位后平板回到已装的系统。

```sh
python3 tools/boot-hook.py --no-android --stage0 /path/to/build/stage0.bin --uefi /path/to/build/boot-esp-persistent.img \
  --bundle /path/to/build/BOOT.BIN --boot-manager /path/to/build/UniXNU.efi -o /path/to/ram.img
```

系统盘大小须与目标布局一致。`tools/build desktop --layout linux-macos`（或 `macos`、`android-macos`、`android-linux-macos`）按布局给 `macos` 分区的大小算出系统盘大小，大小不符的已有系统盘会重建。可先查询：

```sh
python3 tools/installer-pack --print-disk-size-mib --layout linux-macos
```

```sh
python3 tools/installer-pack --inputs /path/to/inputs \
  --installer-image /path/to/ram-installer/installer.img \
  --disk /path/to/build/desktop/volumes/disk.img --payload /path/to/build/BOOT.BIN \
  --stage0 /path/to/build/stage0.bin --uefi-esp /path/to/build/boot-esp-persistent.img \
  --esp-files /path/to/esp-files \
  --layout linux-macos --memory-map /path/to/erhai-memory.json --version <version> --output /path/to/bundle
```

单系统或含 Android 的布局改传对应 `--layout` 分别查询和打包；`disk.img` 的大小和 BOOT.BIN 里空种子的大小都必须是这个值，打包器逐项核对。用 `--esp-files /path/to/esp-files` 传入 `EFI/UniXNU/` 及其他各机共用的 ESP 文件，保持它们在 ESP 中的相对路径；传感器包和身份文件由安装器按每台平板写入，不放进安装包。打包生成系统盘存储 `disk.sparse`（覆盖整个 `macos` 分区的 Android sparse 镜像：存储头和完整位图，以及每个有数据的页）、1 GiB FAT ESP、BOOT.BIN、VERSION、`stage0.bin`、`uefi-esp.img`、`UniXNU.efi`、`unixnu.toml`（Linux 布局另含 `Ext4Dxe.efi`）与格式版本 2 的 `install.json`；安装时按计算的 ESP LBA 修正 FAT hidden-sector 字段并转换为 sparse。VERSION 保存版本、系统盘大小、系统的程序标识（`root_code_sha256`）和输入标识（`root_inputs_sha256`），升级据此确认兼容性。

安装器的分区几何约束（四种布局分配见[安装](INSTALL.md#安装)）：GPT 由 RAM 环境的发行版 `sgdisk` 编辑，支持 256 GB 与 512 GB（及通过 `--disk-sectors` 指定的真实 UFS 几何），保留原厂前十四个分区及 `userdata` 的起点、类型、唯一 GUID 和属性；`userdata` 之后的分区按 8 MiB 对齐，`userdata` 默认 16 GiB（可用 `--android-gib` 指定），含 Linux 时默认与 macOS 平分剩余空间（差不超过 8 MiB；也可用 `--linux-gib` 指定，至少 68 GiB，其中 `linux_rootfs` 固定 60 GiB）。`macos_esp` 之后划分 8 MiB 的 `macos_nvram` 分区（项目自定固定类型 GUID，安装时清零）。`macos` 分区占其后的全部空间，至少 64 GiB。`macos_esp` 的类型必须是 EFI System，`macos` 必须是 Apple APFS。系统盘的存储打成两个稀疏映像，都覆盖整个 `macos` 分区：`disk.sparse` 清零头块，写位图和有数据的页；`disk-header.sparse` 只写头块。安装器先刷前者、后刷后者，只刷了前者的分区上驱动不打开存储，也不写。

存储容量：令 `N=ceil(系统盘字节数/4096)`，`macos` 至少需要 `4096*(1+ceil(N/32768)+N)` 字节。512 GB 时，四种形态的系统盘分别为：`macos` 与 `android-macos` 为 453578 MiB，`linux-macos` 与 `android-linux-macos` 为 226273 MiB。各形态分别构建满容量的系统盘，不自动扩大已有文件系统。ESP、`macos_nvram` 清零镜像和系统盘存储用 `fastboot -S 256M flash` 写入 Android sparse 镜像。**不要向 `macos` 直接写入 `disk.img`**：分区里放的是系统盘的存储（存储头、位图、页），不是磁盘本身。
