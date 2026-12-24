<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 固定输入

[English](README.en.md)

Git 输入以 URL 和提交固定，下载文件以 SHA-256 固定。SDK settings 哈希只覆盖 SDKSettings.json，不代表整个 SDK。Apple 输入留在仓外。

- [apple.lock.toml](apple.lock.toml)
- [audio.lock.toml](audio.lock.toml)
- [erhaistatus.lock.toml](erhaistatus.lock.toml)
- [firmware.lock.toml](firmware.lock.toml)
- [image-tools.lock.toml](image-tools.lock.toml)
- [installer.lock.toml](installer.lock.toml)
- [installer-ui.lock.toml](installer-ui.lock.toml)
- [kernel-build.lock.toml](kernel-build.lock.toml)
- [kernel.lock.toml](kernel.lock.toml)
- [keyboard.lock.toml](keyboard.lock.toml)
- [mesa.lock.toml](mesa.lock.toml)
- [metal-compiler.lock.toml](metal-compiler.lock.toml)
- [nativemetal.lock.toml](nativemetal.lock.toml)
- [perf-benchmarks.lock.toml](perf-benchmarks.lock.toml)
- [sensors.lock.toml](sensors.lock.toml)
- [stock-license-status.lock.toml](stock-license-status.lock.toml)
- [vendor-firmware.lock.toml](vendor-firmware.lock.toml)

kernel-build.lock.toml 固定的 builder 通过自身锁文件固定 XNU 宿主机工具链与相关构建依赖。mesa.lock.toml 固定 Metal 驱动和着色器编译器共用的 Mesa，metal-compiler.lock.toml 固定编译器读位码用的 LLVM。

erhaistatus.lock.toml 固定状态栏 App [ErhaiStatus](https://github.com/yzddmr6/ErhaiStatus) 的发布包；构建时用 rcodesign 重签，加上辅助功能权限。

stock-license-status.lock.toml 逐个列出随仓的原厂成员（包括屏幕亮度配置）及其再分发状态。许可未知不等于获得授权。

kernel-build.lock.toml 的 `[linux_boot]` 固定一加 Ubuntu 发布版的 setup 镜像和它的内核源码提交：安装环境用镜像里的内核、设备树和固件，`socinfo` 和 `apfs.ko` 按 `source`、`commit` 从源码编译，换版本时两者一起换。

installer.lock.toml 固定安装环境里的 Ubuntu arm64 包，`[[kernel_tool]]` 固定编译安装环境内核模块用的、发布内核自己的工具链（交叉 GCC、binutils、pahole、Rust、bindgen）；installer-ui.lock.toml 固定触控界面用的 LVGL、cJSON、Noto Sans CJK SC 字体和静态链接用的 Ubuntu arm64 包。
