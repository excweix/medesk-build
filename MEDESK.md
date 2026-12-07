# medesk：Windows x64 分支交接

基线：CrossDesk `v1.7.6-20261112`，提交 `5f526cd70e48818ee98d153c54c08d4ce95f463b`。medesk 使用独立的程序、安装/卸载标识、服务、计划任务、配置、单实例锁、IPC 和局域网默认端口 52889。上游版权、许可和网络协议保留。这不是上一条消息里的 RDP 启动器：使用 CrossDesk 本身的协议。

## Windows 安装包

本次交付的是源码分支与补丁，未在 Windows/MSVC 上构建或运行，不能直接安装。分支含专用 GitHub Actions 构建流程；推到你自己的仓库的 `medesk` 分支后，运行 **Build medesk Windows x64 installer**，下载构建产物。这个流程不发布 GitHub Release、不签名、不申请上游的签名。也可在 Windows x64、VS 2022 C++ Build Tools、Xmake 3.1.1+、NSIS 环境执行：

```powershell
git submodule update --init --recursive
xmake f -p windows -a x64 -m release --CROSSDESK_VERSION=1.7.6 --CROSSDESK_PORTABLE=false --USE_CUDA=false -y
xmake b -vy crossdesk
```

xmake 目标仍名 `crossdesk`，实际输出是 `medesk.exe` 及 medesk 的服务和辅助程序。将仓库中的 `apps/desktop/scripts/windows/nsProcess.dll` 复制到本机 NSIS 的 `Plugins/x86-unicode` 目录、确保 `makensis` 在 PATH 中，再运行：

```powershell
./apps/desktop/scripts/windows/pkg_x64.ps1 1.7.6
```

预期安装包：`apps/desktop/scripts/windows/medesk-win-x64-1.7.6.exe`。未签名构建仅用于内部验证，生产分发请使用自己的代码签名。不要改用 CrossDesk 的发布或更新流程。

### 将补丁恢复成 Git 分支

```sh
git clone --branch v1.7.6-20261112 https://github.com/kunkundi/crossdesk.git medesk
cd medesk
git switch -c medesk
git apply --index --check /path/to/medesk-v1.7.6.patch
git apply --index /path/to/medesk-v1.7.6.patch
git commit -m "Create medesk Windows fork"
git submodule update --init --recursive
```

也可用随附 Git 增量包，在有上述基线的仓库中 `git fetch /path/to/medesk.bundle refs/heads/medesk:refs/heads/medesk`。不要对 upstream 做 push；需要上云时由你将 origin 换成自己的 fork。

## 无屏：被控端一次性安装 VirtualDrivers

1. 下载 [VirtualDrivers 26.12.2 官方签名版](https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/tag/26.12.2)，在被控端用官方 Control Dashboard 以管理员权限安装，确认 Windows 的驱动提示及签名；不要禁用 Secure Boot 或驱动签名。
2. 首次先接实屏。在控制工具开 1 个虚拟显示器，到 Windows「设置 → 系统 → 显示」确认它已启用，并设为主显示。需要的模式（如 1440p、4K）要先在驱动的受支持模式列表里出现。
3. 拔下实体线，重启。medesk 只识别已经处于活动状态的 VirtualDrivers 输出。它不自动安装、拔插、卸载系统驱动，也不碰原 CrossDesk 安装的 Amyuni。
4. 主控「常规设置 → 视频 → 被控端分辨率」默认匹配主控主屏的实际像素尺寸；也可选 720p、1080p、1440p、4K 或保持被控端模式。自动首选只应用到识别出的 VDD，不碰物理屏。没有完全匹配时，优先选同宽高比且不超过目标的模式；否则保持现状。安全桌面期间 Windows 不允许切换模式时，用已有模式。连接中的手动分辨率设置仍沿用上游。
5. 如果 Windows 根本看不到活动的 VDD，medesk 可能只剩上游兼容采集；黑屏、无法锁屏后显示、回退分辨率都必须在目标平台实测，不能仅用驱动已安装判定成功。

## 可信设备与「只输 ID」

medesk 不包含通用密码，也没有放开上游的信令认证。要让被控端在撤销时拒绝旧主控，请在被控端启用「仅允许可信设备控制」，并从双方各自的可信设备页交换/核对配对信息。首次连接仍用目标自己的访问密码。Windows 主控勾选「记住密码」，medesk 在成功连接后将凭据写入当前 Windows 用户的凭据管理器，按信令服务器、设备 ID 和已信任公钥隔离。此后在主控输入目标 ID 时，仅对本地已信任且有该凭据的设备尝试使用保存密码。局域网 IP 直连不自动填充凭据。

主控的「安全连接：每次输密码」默认关；打开后，新连接不使用已保存的 ID 凭据。它不替代被控端的「仅允许可信设备控制」。在被控端删除授权后，只有启用了主机端可信设备限制才能保证旧主控被拒；如已泄露目标密码，也请改目标密码。Windows 锁屏/登录使用 Windows 本身的身份验证，和 medesk 的配对不是一回事。

## Windows 验收（交付前未实机执行）

| 检查 | 通过标准 |
|---|---|
| 并存与卸载 | 同机安装两者，目录、快捷方式和卸载项分别存在；用 `sc.exe qc medeskService` 核对路径；卸载 medesk 后原 CrossDesk 与原驱动不受影响 |
| 自启 | 分别测试自启开／关，重启后检查服务、计划任务状态；不要用已登录时的进程状态代替冷启动检查 |
| 无屏冷启动 | 拔物理屏，重启且不登录，另一台电脑用已授权账号连接；看到登录画面并可按允许的方式输入 Windows 账号 |
| 锁屏 | 已登录后 Win+L；验证画面、鼠标和键盘；不自动解锁、不关闭 UAC |
| 显示分辨率 | 1080p、1440p、4K 至少测两档；在被控 Windows 显示设置确认实际模式，不只看客户端画面缩放；测不支持模式、锁屏、断线恢复 |
| 认证 | 未授权客户端拒绝；已配对且首次保存凭据后重启主控只输 ID；主控安全连接打开后提示密码；被控删除主控信任后连接失败；另一信令服务器的同 ID 不重复使用凭据 |
| 回归 | 不弹上游更新或消息；画面无双光标；失效的保存密码回落至密码提示。检查原 CrossDesk 仍可运行、自启和卸载 |

## 已验证和待验证

Slint UI 编译、显示模式与设备识别单元测试，以及 Windows 自启/清单/服务输入 IPC/无人值守策略的可移植测试在 Linux 上运行；完整 Windows 构建、实体 VDD、服务器可用性、锁屏和双机联测未验证。

## 现有 Amyuni 的排查（不改变原 CrossDesk）

在失败的被控机上可以手动运行 `scripts/medesk/check-headless.ps1`。它只读取驱动签名与版本、已出现的显示设备、当前会话活跃的屏幕，以及服务状态；不安装、不提权、不上传。不要在微软 RDP 会话里拿它判断本机控制台的拓扑。

- 驱动未出现或设备报错：先查设备管理器和原 CrossDesk 被控端日志中的驱动安装结果，不能只看安装目录有没有驱动文件。不要关签名。
- 驱动出现但无虚拟显示：试着在连接期间看设备管理器和显示设置。原 CrossDesk 按会话挂载；断开后看不到，不能单凭这一点判断失败。
- Windows 已有活动屏但原 CrossDesk 黑屏：问题可能在采集后端、会话或权限，不必重复安装驱动。对照「已登录 → Win+L → 冷启动未登录」分别测试，记录是哪一步开始黑屏。仅凭目前信息不能判断你的失败属于哪一类。

另有一项上游 `windows_sas_guard_test` 依赖旧界面和旧 Winlogon 源码字符串：在未修改基线和 medesk 上出现相同的 5 项断言失败。它不算通过，也不足以判定 Ctrl+Alt+Del 是否能用；需 Windows 实机验收。

### Windows x64 headless installer (1.7.6.1)

Run the same medesk installer on both computers. In Choose Components,
select **虚拟显示屏（仅在被控电脑安装）** only on the Windows PC you
will control without a screen. This is the unmodified, signed VirtualDrivers
26.12.2 driver (MIT license). It is a persistent Windows display device. medesk
does not install it during app launch, overwrite existing driver settings, or
remove it during uninstall. Existing disabled/faulted driver installs need
manual review in Device Manager or Virtual Driver Control. Keep a local way
to restore the display and do not disable driver signature enforcement.

1. With the host's physical screen still attached, open Windows Display
   Settings and check that a virtual display is active, not disconnected.
2. On the host, run `sc.exe query medeskService` and connect once before
   checking Win+L. Boot-before-login additionally requires the host's
   existing unattended startup setting.
3. Disconnect the screen, restart without auto-logon, and reconnect.
   Under the controller's resolution menu, choose a mode advertised by the
   host (e.g. 1920×1080, 2560×1440 or 3840×2160). The default tries the
   controller's screen mode where supported. Verify the Windows display
   mode or the actual streamed pixel dimensions, not just zoom/fullscreen.
4. If 1024×768 is still the only mode, keep local access and run
   `check-headless.ps1` on the controlled machine. It only reads driver,
   active monitor and service status.

### ID-only first connection (1.7.6.2, Windows with the default server)

The desktop wall, live previews, group input, and batch actions are removed.
Ordinary remote desktop and saved recent devices remain.

1. On the controller, open Settings → Trusted Devices and copy the enrollment request.
2. On the host, paste it, compare its fingerprint with the controller, and select Add.
   Save **Only allow trusted devices** on the host, reopen Trusted Devices, paste the
   same request, and select **Issue pairing code**. In a managed installation,
   wait for the Windows host to confirm the saved policy and retry this button.
3. Transfer the returned code privately to the authorized controller and import
   it within its shown lifetime (15 minutes). Connect by host ID, including the
   first connection. The normal password prompt still exists for manual connections.
4. Remove the controller from the host's trust list to revoke its access.
   Rotate the host remote access password before switching off trusted-only mode
   or requiring manual entry again. Rotation invalidates all issued credentials.
   Do not downgrade an enrolled host to a build without the enrollment guard.

The default signaling service still requires the existing per-host credential.
It is encrypted to the requesting controller in a signed, short-lived import
code, then stored in that Windows user's Credential Manager. The host's live
trusted-device check requires a fresh signature from the allowed controller.
There is no universal password, and a device ID alone is not authorization.

### Connection status (1.7.6.3)

The connect dialog names the selected connection family. After connecting,
the remote toolbar's network statistics panel shows **LAN connection** for the
dedicated local IP path, or **Internet connection (ID)** for a server-signaled
ID session. The separate mode field shows Direct or Relay based on the
session's transport report (or a dash until known). An ID session can use P2P
media on the same network, so the ID label does not claim all traffic left
the LAN. There is no change to route selection or authentication.

### Windows x64 LAN keyboard and mouse sharing (1.7.6.4)

The optional installer component ships the unchanged portable Deskflow engine
in its own directory, with no separately installed service. Both PCs must be
signed into Windows and on the same physical Ethernet or Wi-Fi private IPv4
subnet. Select LAN mode on both. On the controlling PC, a previously connected
LAN device has a keyboard button for starting/stopping sharing and a **Sharing
screen position** item in its card menu (left/right/up/down). Use its normal
arrow for remote desktop. On the other PC, use **Receive shared input** and
enter the controlling PC's LAN IP. At first setup compare the two displayed
SHA-256 fingerprints in person and save each on the other PC. The receiving
PC must explicitly start receiving. There is no internet sharing, automatic
unattended receiver setup, or lock-screen sharing with this component.

Deskflow uses a per-Windows-user profile with TLS fingerprint checks in both
directions. No embedded/shared credentials, no clipboard sharing, no public
listener, and no router or firewall changes are made. If a firewall blocks
sharing, allow only the bundled engine on the trusted private subnet; do not
port-forward TCP 52890. Start sharing only after disconnecting full remote
desktop sessions. Layout changes apply to the next sharing session. Moving
the pointer through the corresponding screen edge switches keyboard and
mouse control; video stays on its own monitor.

The engine is the independent [Deskflow v1.26.0 Windows x64 portable
release](https://github.com/deskflow/deskflow/releases/tag/v1.26.0), GPL-2.0-only
with its OpenSSL exception. Its original notices and corresponding Deskflow
source archive for commit `760e3b99b00053647a96b405276bf614bd860075` are
included with the build outputs. medesk communicates with the separate
engine using configuration files and never links Deskflow code.

### Unified device trust (1.7.6.5, Windows x64)

Upgrade both computers to this version. Enable LAN connections on both:
for keyboard sharing the optional Deskflow installer component must also be
installed. Open **Trusted devices** on both. Copy the controller's request;
on the controlled PC paste the request, compare the displayed device
fingerprint locally, select **Remote desktop**, **Keyboard and mouse
sharing**, or both, then click **Approve and issue**. Copy the returned code
to the controller and choose **Add**. Keep the codes inside your own trusted
transfer channel; the reply expires after 15 minutes. If an installed host
service is still synchronizing just retry Issue after it acknowledges the
allowlist. Do not separately approve the fingerprint in Deskflow.

The LAN card is added on import. Its desktop arrow uses the paired LAN
identity without a password; the keyboard button uses the separately
granted sharing permission. For sharing, the controlled PC selects
**Receive shared input** (or the paired entry’s receive action if multiple
controllers are approved). Keep both PCs signed in and on the same physically
connected private IPv4 subnet. Deskflow is still not an unattended receiver.
Changing IPs may require issuing a fresh signed pairing code. Within the
same unchanged device, choose the arrow or keyboard; no independent
Deskflow certificate exchange is needed. The existing Internet ID
passwordless flow is included if the host already enables trusted-only
mode on the default server and disables manual-password-only mode. Internet
sharing stays unavailable. Direct IP with a manually entered password
remains as a legacy compatibility path for unpaired devices.

The local allowlist has explicit per-capability permissions. A LAN desktop
grant pins the host certificate and verifies a fresh domain-separated
signature with the approved controller key; no LAN password is distributed.
Deskflow uses the verified pair’s distinct certificate fingerprints and
both roles refuse to start without explicit sharing permission. Remove one
permission in **Trusted devices** on the controlled PC to stop that
capability without disturbing the other. Existing remote desktop trust
does not automatically authorize Deskflow or LAN passwordless access.
Do not downgrade an enrolled installation: the v3 trust store intentionally
cannot be interpreted by an older build as a full desktop allowlist.
