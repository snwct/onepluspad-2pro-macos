<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 安全说明

[English](SECURITY.en.md)

这是使用自编内核和驱动的开发移植，不能提供原厂 Apple 设备的安全保证。请勿在此系统保存敏感数据。

- Bootloader 必须解锁，合体镜像默认使用 AVB NONE；可用本地密钥签名，但不建立 Apple 的硬件信任链。
- [板级配置](boards/erhai/board.toml) 使用开发启动策略（`lp-sip0=2`、`lp-sip1=1`），不启用 Apple CTRR，boot manifest hash 为占位值。不能据此宣称完整 SIP、密封启动或 Apple 安全启动保护。
- 内核集合及信任缓存由本地构建组装，允许项目驱动和图形组件；支持 ad-hoc 签名的 arm64 程序。保留 AMFI 参数不等于恢复原厂信任链，也不表示所有 AMFI 检查都被关闭。
- 默认桌面配方自动登录公开默认账户与密码（见 [FAQ](docs/FAQ.md#默认账户和密码是什么)）。部署前通过私有配方或 `passwd` 设置独立密码，并保护包含账户种子的构建输出。
- 没有 Apple 安全隔区（Secure Enclave）。系统设置的解锁框等 LocalAuthentication 凭据检查，由 Apple 的 AppleCredentialManager 以软件模式（`acm_fastsim=1`）在内核中完成，没有硬件隔离。内核中的 `AppleKeyStore` 提供蓝牙守护进程（`bluetoothd`）所需的系统钥匙包，以及供 `secd`（数据保护钥匙串）与 `applekeystored`（`user.kb` 加载与解锁）使用的逐 UID 纯软件用户钥匙包；包装采用 8 字节截断 SHA-256 MAC 加 SHA-256 计数器模式异或流（非硬件 SEP 密封，也非 RFC 3394），密钥派生自设备树 `/chosen/unique-chip-id`（ESP 上未密封的设备身份 `IDENTITY.BIN`），无硬件防重放或物理隔离；重装系统或设备身份改变后，已配对的蓝牙设备、用户数据保护钥匙串条目和软件 SecureToken 校验数据均会失效。硬件绑定的通行密钥（passkeys）不受支持。为使系统设置新建本地账户及密码认证在非加密 APFS 卷上正常工作，内核 `AppleKeyStore` 额外提供纯软件 SecureToken 校验与访问令牌接口（`aks_fv_*`，要求 root 及 `com.apple.keystore.filevault`，控制台域校验另需 `com.apple.keystore.domain.select`，拒绝未认证的 ACM 上下文），配合板级设备树 `/defaults/no-effaceable-storage = 1` 使 `apfs.kext` 在非加密卷上使用内置的公开占位包装密钥持久化 APFS 容器密钥袋；软件 SecureToken blob 以 100,000 轮 PBKDF2-HMAC-SHA512 加 Encrypt-then-MAC HMAC-SHA256 包装并绑定至公开可读的 `/chosen/unique-chip-id`，无硬件隔区保护、无失败次数退避锁定、亦无对旧版 verifier blob 的防重放吊销。锁状态查询对所有进程开放，和 macOS 一致。设备钥匙包随锁屏变为“已锁”：立即锁屏时马上上锁，否则在锁屏宽限期结束时上锁；唤醒时不带密码的解锁只在宽限期内成功，过了宽限期 `loginwindow` 要求输入密码。锁定和解锁设备钥匙包需要 `com.apple.keystore.device` 授权。因为没有安全隔区，带密码的解锁由内核对照该用户 OpenDirectory 本地记录（`/var/db/dslocal/nodes/Default/users/`）中的 SALTED-SHA512-PBKDF2 影子哈希校验，与 macOS 登录时校验的是同一份数据；钥匙包不保存密码或校验值，管理员重置密码后新密码立即生效，记录读不到或格式不对时拒绝解锁。能改写本地用户记录的 root 也能改变这一校验。锁屏宽限期保存在 NVRAM 变量 `sm8750-keystore-grace-period` 中，随映像保存的 NVRAM 跨重启保留；带口令的修改按同一影子哈希校验调用者会话用户的口令；ACM 凭据无法在此校验，所以只接受 Apple 平台二进制（如锁定屏幕设置扩展、`sysadminctl`）提交的 ACM 凭据，其余一律拒绝；持有 `com.apple.keystore.config.set` 的 `loginwindow` 不带口令即可修改；root 也可以直接改写该变量。
- 纯软件参考密钥（`AppleKeyStore` selector 43：通过 `com.apple.kec.corecrypto` 提供 NIST P-256/P-384 与 Kyber-768/1024、ML-KEM-768/1024 的 `oc`、`osgn`、`ock`、`okd`、`oke`、`odel`、`ovk`、`oskc`）仅向持有 `com.apple.keystore.access-keychain-keys` 或 `com.apple.keystore.sik.access` 的客户端开放（系统句柄 `-6` 另需 `com.apple.keystore.access-keychain-keys`；句柄 `0` 与 `-3` 将 UID >= 500 调用方隔离至各自已解锁的用户钥匙包，将 UID < 500 守护进程映射至系统作用域 `0`）。私钥以无状态 Encrypt-then-MAC blob 包装并绑定至公开可读的 `/chosen/unique-chip-id`（及用户钥匙包类），不具备安全隔区硬件隔离：`odel` 无法吊销已复制的旧 blob，硬件相关的 `rko` 绑定标志（如系统版本或密封哈希绑定）无法由硬件强制执行，且所有硬件证明操作（`oa`、`osa`、`osc`、`oga`、`oska`、`oskc2`、`oskgp`、`osko`、`osks`）、证明密钥类型 6 与匿名证明位（`rko & 0x40`）一律以 `kIOReturnUnsupportedMode` 拒绝。
- `AppleKeyStore` 只读内部状态查询（selector 142）要求 `com.apple.keystore.info` 并沿用与 selector 17/35 一致的句柄隔离策略，设备钥匙包 UUID 查询（selector 23）另允许 `com.apple.keystore.device.uuid`，无参系统能力探测（selector 150）仅返回空成功且不暴露状态或密钥材料。
- 电源驱动的 `erhai-charge-limit` 只接受 root 或当前控制台用户写入，`erhai-input-suspend`（测试用的输入挂起）只接受 root。AppleSMC 端点只服务 `CHLS`（键枚举返回 0 个键）；type 0 和 type 1（经 `AppleSMCClient`，支持 80 字节和 168 字节 selector 2 请求）仅向同时持有 `com.apple.private.iokit.soc-limit`、`com.apple.private.applesmc.user-access` 且为平台二进制的任务开放。其他客户端类型返回 `kIOReturnUnsupported`，无授权打开返回 `kIOReturnNotPrivileged`。若引入真正的 AppleSMC，必须移除此端点。
- 原生 802.1X 企业 Wi-Fi（WPA2-Enterprise / WPA2-Enterprise-SHA256）在内核 `SET CIPHER_KEY`（`IOC 3`）入口校验调用方为有效平台签名的 `com.apple.eapolclient` 且具备 `com.apple.wlan.authentication` 授权，并将 PMK 交接绑定到其查询过的当前关联代际；驱动仅截取 64 字节 EAP MSK 的前 32 字节（IEEE 802.11 PMK），经 root 独占单客户端内核控制套接字 `org.erhai.driver.Sm8750Wifi.8021x` 单次转发给 `sm8750-wifi-supplicant` 后立即清零内核副本。
- FileVault 不受支持。系统分区只读和专用分区写入规则是防误写措施，不提供静态数据加密。USB 调试通道及内核日志会暴露系统信息；仅连接可信主机。

`tools/build boot`、`tools/build desktop` 和 `tools/build bundle` 默认保留 USB NCM 网络与内核诊断控制台，并传入 `sm8750-usb-shell=0 sm8750-usb-hid=0` 关闭 USB root shell 和远程 HID 注入（`sm8750-usb-shell` 位于项目映像内，受该启动参数门控）。开发时使用 `--development` 开启 `sm8750-usb-shell=1`、`sm8750-usb-hid=1`、`erhai-touch-inject=1`、`erhai-keyboard-sim=1`，并额外包含 `/usr/local/bin/erhai-bt-probe`；root shell 无认证，仅连接可信主机。

## 报告问题

请通过本仓库 GitHub 页面的私密漏洞报告（Security → Report a vulnerability）报告本项目代码中的漏洞，不要在公开 issue 中附漏洞利用细节、凭据或设备私有数据。不承诺响应时限。

报告应含受影响的源码提交、最小复现和影响范围；去掉账户、校准与密钥信息。修复可用后再协调公开细节。
