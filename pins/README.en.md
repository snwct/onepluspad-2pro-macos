<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Pinned inputs

[中文](README.md)

Git inputs are pinned by URL and commit; downloaded files by SHA-256. SDK settings hashes cover only SDKSettings.json, not the entire SDK. Apple inputs stay outside this repository.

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

The builder pinned in kernel-build.lock.toml supplies its own locks for the XNU host toolchain and related build dependencies. mesa.lock.toml pins the Mesa that the Metal driver and its shader compiler share, metal-compiler.lock.toml the LLVM the compiler reads bitcode with.

erhaistatus.lock.toml pins the release of [ErhaiStatus](https://github.com/yzddmr6/ErhaiStatus), the menu bar app; the build re-signs it with rcodesign and adds the Accessibility entitlement.

stock-license-status.lock.toml lists every bundled stock member, including the panel brightness XML, with its redistribution status. Unknown permission is not a license grant.

`[linux_boot]` in kernel-build.lock.toml pins the OnePlus Ubuntu release's setup image and the commit of its kernel source: the installation environment uses the image's kernel, device tree and firmware, and builds `socinfo` and `apfs.ko` from the source at `source` and `commit`; change both together.

installer.lock.toml pins the Ubuntu arm64 packages of the installation environment, and in `[[kernel_tool]]` the released kernel's own toolchain (cross GCC, binutils, pahole, Rust, bindgen) its kernel modules are built with; installer-ui.lock.toml pins the touch interface's LVGL, cJSON, Noto Sans CJK SC font and the Ubuntu arm64 packages of its static link.
