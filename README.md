# LevelUp-NX

Nintendo Switch 1（Horizon OS / Atmosphere + libnx）上的 **LevelUp 云游戏原生客户端**，产物是单个 `.nro` 文件：扫码登录 → 云端游戏大厅 → 一键起流，视频走 Tegra X1 的 NVDEC 硬解 + deko3d 上屏，手柄/震动/触屏直通云端。

> Native LevelUp Cloud Gaming client for Nintendo Switch 1 (`.nro`), forked from [`XITRIX/Moonlight-Switch`](https://github.com/XITRIX/Moonlight-Switch) and released under the same **GPL-3.0**, with the Moonlight host-discovery/pairing stack replaced by the LevelUp + YTCX + `libdatachannel` WebRTC stack.

---

## 功能

- **视频**：H.264（High Profile）→ `libdatachannel` RTP 重组 → `switch-ffmpeg` **NVDEC 硬解** → deko3d 上屏；底座固定申请 `1920x1080@60`，掌机默认 `1280x720@60` 且可在大厅设置切为 `1920x1080@60`（720p 屏超采样；按 `1088` 对齐解码后裁掉底部 8px）。画质**固定「高清」，不再提供档位选项**。
- **音频**：WebRTC Opus 48 kHz 立体声 → 独立抖动缓冲（按 RTP 序号重排 + 缺包 PLC 补偿）→ `libopus` 解码 → `audren` 按队列深度定速喂料，网络抖动不再表现为断音/爆音。
- **输入**：Joy-Con / Pro 手柄原生 Nintendo 语义直通（**无 ABXY 反转**）、单指触屏绝对坐标映射、HD 震动（比例振幅，60 Hz 合批 + 3 s 归零）。
- **大厅**：顶栏账号 / VIP 到期 / HP·MP 时长，分类切换、中文搜索、最近游戏、游戏详情、设置面板；封面异步下载并缓存到 SD 卡，**按卡片在屏上的实际像素解码**（掌机 720p / 底座 1080p 自动切换预算，插拔底座会重解码），不再被固定小尺寸拉伸糊掉。最上方固定展示 **B站 UP主「牛巨眼」** 署名条。
- **健壮性**：BE 心跳双保活、首帧上报、丢包后自动补 PLI/FIR、解码异常自动重建；**信令 WebSocket 断开不再中断串流**（媒体走 SRTP/UDP 独立通道，后台自动重连信令）；退出/掉线均先释放云端实例再拆传输层，**退出游戏不再闪退**；上次残留实例靠落盘标记在下次启动时强制回收。
- **边缘节点选路（v0.2.0 起，v0.3.3 正式版定型）**：开流稳定后后台对「除当前节点外」的各区域机房做延迟探测（`/v1/speed/dialpoints` 拉表 → 逐点用**非阻塞 socket + poll 计 TCP 握手**测 RTT，900 ms 超时、取 p95），结果落盘 `dial_rtt.json`（最多 10 条），下一次申请实例时随 `dialtest_history_data` 上报给调度；v0.3.0 起还会在**大厅空闲时预热测速**（无实例、无 flow，不消耗时长），并把上一局真实的 WebRTC RTT / 丢包 / 首帧耗时回流进缓存给区域打分，apply 时按打分带上首选 `area_type` 与次选 `try_area_type`。同时解析 `spare_address`（主接入地址连不上时按序尝试）与 `area_stun_address`（作为首个 ICE STUN），退出时补上 `/v3/union/release`。

---

## 实现方式

代码分五层，除界面外大部分逻辑与 UI 解耦（可在主机上编译单测）。

| 层 | 关键实现 |
| --- | --- |
| 界面 | `Borealis`（Switch 原生 GLES/deko3d UI 框架）。大厅 = 顶栏 + 分类胶囊条 + 封面网格（`CulledGridBox` 行裁剪 + 分页，避免一次性建几百张卡片把命令缓冲顶爆）+ 模态框（详情 / 账号 / 设置 / 二维码）。封面用 `stb_image` 子线程下采样，封面与二维码纹理走同一套 RGBA 上传路径。 |
| 业务 HTTP | `client-api` 上的 JSON 接口：`getQRCode` / `getQRCodeState`（轮询扫码状态）/ `getUserInfo` / `game/list` / `game/detail` / `game/startGame` / `game/ytcx/stopGame`。每次请求注入公共参数（`t`、`appVer`、`streamingVer`、`clientInfo`（**键顺序敏感**）、`apiKey`、`sessionKey`、`ciKey`），按 `key=value` 字典序拼接 + 固定密钥做 MD5 得 `sig`。 |
| 串流调度 | 云厂商 YTCX：`/v3/union/apply`（HMAC-SHA1 签名）拿 `token` 与边缘节点 → 边缘 `POST /launch`（自签证书，跳过校验）拿编码参数与 WebRTC 信令端口 → BE **Protobuf over WebSocket**（`cmd=7` 申请、`cmd=5/6` 心跳、`cmd=17` 资源下发、`cmd=33/34` vPad 分配、`cmd=37` 首帧上报、`cmd=9` 退出）。 |
| 媒体 | `libdatachannel`（`libjuice` ICE / `libsrtp` / `usrsctp` / `mbedTLS`）作为 answerer：`onOffer` → Answer（H.264 `profile-level-id=640032`）→ **controlled** 角色、三个 m-line 各 trickle 一遍候选。收流侧自行解析 RTP 头（含 CSRC/扩展头）→ STAP-A / FU-A 重组为 Annex-B → NVDEC。 |
| 输入 | 服务端创建 `control` DataChannel，打开后依次发 `cSessionId` / `773` / `775` / `VQ_FIRST(1025)`，每秒 `1537` 心跳；手柄状态压成 **46 字节** 包（`type=518`）周期发送，`vpadID` 来自 `cmd=34`；下行 `type=518 / sub=31`（14 字节 LE）解析为 HD 震动，直接驱动 `hidSendVibrationValues`（绕开 Borealis 自带震动管线的满幅硬编码）。 |

目录速览：

```
app/src/levelup/          LevelUp 协议栈
  api_client.*            client-api：公共参数 + MD5 签名 + 各接口
  session_orchestrator.*  起流状态机（stopGame → startGame → union apply → BE → /launch → WebRTC）
  ytcx_client.*           union apply / BE Protobuf WebSocket / 边缘 /launch
  rtc_session.*           libdatachannel PeerConnection + 信令 + ICE
  video_pipeline.*        RTP → 重组 → NVDEC → deko3d
  h264_depacketizer.*     RTP 解包 + FU-A/STAP-A 重组
  input_packet.* / switch_input_bridge.* / rumble_switch.*   46 字节手柄包、按键映射、震动
  store.*                 config.json / 最近游戏 / 封面缓存 / 内置游戏库
  ui/                     大厅、串流视图
app/src/streaming/        Moonlight-Switch 遗留的探测/发现模块（桌面端仍用到，Switch 端不走）
scripts/                  Docker 交叉编译、依赖打补丁
resources/                romfs：内置游戏库、XML 布局、着色器、字体
tests/                    主机侧纯逻辑单测（协议/重组/输入/存储）
```

---

## 构建

需要 Docker（镜像基于 `devkitpro/devkita64:latest`）。

```bash
git clone https://github.com/John-L-CN/levelup-switch.git
cd levelup-switch
git submodule update --init --recursive extern/borealis extern/moonlight-common-c extern/CImg extern/mdns

# 首次编译 SDK 依赖（mbedTLS + libdatachannel，含 Horizon OS 补丁）；已有 build/deps/switch 可跳过
bash scripts/build_switch1_deps.sh

# 编译 .nro
bash scripts/build_switch1_docker.sh
```

产物：

- `build/switch/LevelUp-NX.nro` —— 拷进 Switch 即可运行
- `build/switch/Moonlight.elf` —— 带符号表，配合 `nm` / `addr2line` 排查崩溃

主机侧单测（Linux，无需 devkitPro）：

```bash
# M2 协议 / 签名 / 边缘 /launch
g++ -std=c++20 -DLEVELUP_NO_CURL -DLEVELUP_NO_RTC -Iapp/src -Ibuild/deps/switch/include \
    tests/test_m2_protocol.cpp app/src/levelup/api_client.cpp app/src/levelup/crypto_util.cpp \
    app/src/levelup/proto_lite.cpp app/src/levelup/ytcx_client.cpp -o t_m2 -lpthread && ./t_m2

# M7 多区域测速 / 选址字段（p95、缓存、apply 注入、响应解析）
g++ -std=c++20 -DLEVELUP_NO_CURL -DLEVELUP_NO_RTC -Iapp/src -Ibuild/deps/switch/include \
    tests/test_m7_dial_rtt.cpp app/src/levelup/crypto_util.cpp \
    app/src/levelup/proto_lite.cpp app/src/levelup/ytcx_client.cpp -o t_m7 -lpthread && ./t_m7
```

### 发布（GitHub Releases）

**Release 页只保留最新一版，且仅包含当版安装包及 OTA 压缩包：`LevelUp-NX-vX.Y.Z.nro` 与 `LevelUp-NX-vX.Y.Z.nro.zst`。**

本仓库是 Switch 1 单平台客户端，上游 `XITRIX/Moonlight-Switch` 的 "All Builds" 多平台产物（Android APK/IPA、Linux AppImage·deb·rpm·tar.gz、macOS、PSVita、SteamOS、Switch2、Windows 以及 100MB 的 Debug ELF）**与本项目无关，已从全部历史 Release 中删除，也不要再加回来**（每份约 860 MB，只会让下载页变乱）。v0.1.2～v0.1.7 的旧 Release 与对应 tag 已一并清理，只留当前版本。

```bash
# 打包（产出 LevelUp-NX-v0.2.0.nro）
python scripts/ci/collect_release.py v0.2.0 build/switch dist

# 发布：创建/复用 tag 对应 Release → 删除所有其它资源 → 上传 LevelUp-NX-v0.2.0.nro 与 .nro.zst → 校验只剩这两个文件
python scripts/ci/publish_release.py --tag v0.2.0 --apply
```

`publish_release.py` 的凭据取自 git 凭据管理器（`git credential fill`），不在任何文件里存 PAT；不带 `--apply` 时只做 dry-run；`--nro` 省略则自动取 `build/switch/` 下最新的 `LevelUp-NX*.nro`。打包逻辑有单测覆盖：`python -m unittest discover -s scripts/ci`。

### R36S / Gizlet OS `.gzl` 包

R36S 特化版以 `io.github.levelup.levelup` 上架 Gizlet Store，产物为
`dist/io.github.levelup.levelup-<版本>-aarch64-unknown-linux-gnu-lite.gzl`。

- 构建并打包：`./scripts/dev.sh package`（Ubuntu 交叉编译，或原生 aarch64 主机直接构建）。
- 主机单测：`./scripts/dev.sh test`。
- 本地运行：`./scripts/dev.sh run`。
- 在线更新清单：`python3 scripts/ci/publish_gizlet_update.py --tag v0.5.0 --gzl <包> --out update-gizlet.json`，
  下载节点优先使用 gh-proxy.com / ghproxy.net / ghfast.top 等 GitHub 国内加速镜像。
- 隐私说明见 [PrivacyPolicy.md](PrivacyPolicy.md)；Store 介绍页的按键表使用 Markdown 列表，Gizlet 的页面渲染器会把管道表格显示成普通文本。

**不提供 wasm32 网页包**：LevelUP 是原生 ARM64 云游戏串流客户端，依赖 Gizlet Runtime 的
SDL2/OpenGL ES、FFmpeg 解码、WebRTC 数据通道与设备登录会话，浏览器内无法提供同等的延迟、
手柄和硬件解码体验；商店页与 R36S 安装包已覆盖完整的掌机体验。

### 变更记录

#### 待发布（Linux 桌面端：修复蓝牙手柄连接时大厅卡死 / 无法操作、无法关闭）

- **大厅显示账号真实头像**：登录后拉取服务端 `userInfo.headImg`（实测约 8 KB 的 JPEG），解码后显示在顶栏账号胶囊与「LevelUp 账号管理」弹窗标题处；未登录、加载失败或账号无头像时自动退回原来的小人图标，切换账号 / 退出登录会立即清掉旧头像，头像 URL 变化才重新下载。
- **串流中键盘 `+` / `-` 改为本地调节云游戏音量**：每次 +5% / -5%（范围 0%～100%，含主键盘 `=`/`+`、`-` 与小键盘 `+`、`-`），画面底部轻提示当前音量；不再把这两个键转发给云端游戏。串流菜单或虚拟键盘打开时不拦截，避免影响菜单与文字输入。
- **更新桌面端游戏内操作说明**：`操作说明` 弹窗改为大厅（键盘 / 鼠标 / 手柄）、串流中键盘快捷键、串流中手柄与虚拟键盘三部分完整指引，标注 `F8`、`F9`、`F10`、`F11`、`Alt+Enter`、`Ctrl+Alt+Shift+P/Q` 与 `+` / `-` 音量键；大厅底栏提示与连接中加载页提示同步更新；新增 `docs/desktop-controls.md` 详细表格。

- **修复 Linux 桌面端在蓝牙手柄连接时界面卡死、鼠标键盘失灵、只能强杀的问题**：SDL2 2.30.0（Ubuntu 24.04 的 `2.30.0+dfsg-1build3`，v0.4.17 AppImage 内嵌的就是这个版本）在 `SDL_UDEV_GetProductInfo()` 里调用 `udev_enumerate_scan_devices()` 全量遍历设备，读取 `/sys/class/power_supply/hid-*-battery/uevent` 时在本机内核阻塞在 `hidp_raw_request`，主线程永远卡在 `read()`，界面在首帧前就冻结。
- 新增 `app/src/utils/LinuxPowerSupplyGuard.cpp`：在 `main()` 最前面安装进程内 udev 守卫，拦截 `open/open64/openat/openat64/fopen/fopen64` 对 `/sys/**/power_supply/*/uevent` 的读取并立即返回 `ENOENT`（libudev 视作属性不存在），不再触碰会阻塞的内核路径；输入子系统、手柄枚举和 `capacity`/`type` 等其他属性读取不受影响。Linux 桌面目标在 `CMakeLists.txt` 中自动加 `-Wl,--export-dynamic` 与 `dl` 链接；Android/Switch 目标不编译该实现。
- 新增主机单测 `tests/test_m15_linux_power_supply_guard.cpp`（路径判定 + 拦截前后文件可读性对照）并接入 `./scripts/dev.sh test`。

#### v0.5.4（2026-12-15，Gizlet 商店页与隐私说明修复）

- 修正 Gizlet Store 介绍页的按键模块：Gizlet 页面渲染器不支持 Markdown 管道表格，中英文介绍页的按键表改为列表，避免显示成一整段 `|` 文本。
- 重写 `PrivacyPolicy.md` 为中英双语 LevelUP 专用隐私政策，说明扫码登录凭据、随机设备标识、串流输入、更新镜像请求、本地缓存与诊断日志的处理及删除方式。
- 新增 `AGENTS.md` 并移出 `.gitignore`，补充本地开发、R36S / Runtime 1 打包、Store 页面 Markdown 规范和隐私维护说明。
- 商店介绍页与 README 增加隐私政策入口。

#### 待发布（unreleased）

- **大厅游戏网格真正按尺寸 / 分辨率自适应**：
  - 每行列数不再写死 560/760/1080/1500/1850 逻辑宽度断点，改为按「当前可用宽度 ÷ 卡片期望宽度」算列，卡片宽度再反算成 **正好铺满一行**，最后一个游戏右侧不再留大块空白。
  - 高 DPI 设备（Android 平板 / 系统缩放把 `windowScale` 拉高、逻辑宽度被压窄的机器）额外按 **物理像素**兜底：卡片物理宽度超过 420 px 就继续加列，2560×1600 的平板不会再只排 2 张巨卡。
  - 行数同样按可用高度自适应：720p 掌机仍是 4 行（观感不变），竖屏平板 / 超高屏会自动多排几行；PC 大屏（1920×1080 / 4K）从 5 列提升到 7~9 列。
  - 新增 `tests/test_lobby_grid_layout.cpp`：对掌机 / 底座 / PC / 4K / 平板横竖屏 / 极小屏共 2400 组尺寸做「铺满一行 + 列数 + 行数 + 卡宽」不变式校验；大厅日志新增 `cols / rows / perPage / availW / gridW / fill / window / content / scale` 便于定位各平台实际取值。
- **修复 Android 端云串流画面糊 / 码率被压到极低**：
  - 根因是 **Android 依赖树里的 libdatachannel 还是 0.21.1**：`app/platforms/android-project/app/jni/vcpkg.json` 早就把 libdatachannel override 到 0.24.9，但两个预置安装根（`build/vcpkg-android-api21` / `build/vcpkg-android-arm64-api21`）是旧版本产物，`CMakeLists.txt` 也没有版本下限，于是 APK 一直链 0.21 的旧 RTCP 实现。
  - `CMakeLists.txt` 对桌面与 Android 都改成 `find_package(LibDataChannel 0.24 CONFIG REQUIRED)`；`scripts/build-android-apk.ps1 -SkipVcpkg` 会读安装根里的 `LibDataChannelConfigVersion.cmake`，低于 0.24.0 直接报错，避免再次用旧库打 APK。
  - 生成的 SDP answer 里 **彻底剔除 `a=rtcp-fb:... transport-cc` / `rrtr` 与 transport-wide-cc 的 `a=extmap`**（音频段也一并清理）：0.21 并不支持 TWCC/RRTR，却照样回一份"支持"的 SDP，云端带宽预估器拿不到反馈就只能一路压码率。
  - H.265 / HEVC 的 PT 现在与 H.264 一样补上 `nack` / `nack pli` / `ccm fir` / `goog-remb`（此前只有 H.264 会补），RTX 的 `a=fmtp:... apt=` 与 H.265 的 `profile-id=` 保持原样。
  - **RR 的丢包字段真正写进报文**：0.21 的 `RtcpReportBlock::preparePacket()` 把 fraction / 丢包计数标成 `[[maybe_unused]]` 直接丢掉，接收端 RR 里的丢包恒为 0，服务端永远看到"零丢包"；现在显式调用 `setPacketsLost()`（0.24 下等价、0.21 下才是实际生效路径），RTCP 统计日志新增 `fir=` 计数。
  - Android MediaCodec 走 Surface（零拷贝）输出时，解码帧队列从 6 压到 3、`frames_queue_size` 收到 1，`avcodec_send_packet` 遇到 `EAGAIN` 最多重试 5 次并按需小睡 2 ms 再送，避免 Surface 队列占满后丢帧、解码线程空转。
  - 新增用例 `tests/test_m3_video_rtp.cpp` 混合 SDP 段：音频/视频的 `transport-cc`、`rrtr`、transport-wide-cc extmap 必须全部消失，H.264 与 H.265 都要拿到四条 feedback，RTX 的 `apt=` 与 H.265 的 `profile-id=` 不得被破坏。
- **修复通知胶囊跑到屏幕中间**：
  - Borealis 的 `NotificationManager` 用硬编码 `ORIGINAL_WINDOW_WIDTH(1280)` 算通知的 X 偏移，只有逻辑宽正好 1280（Switch 掌机 / 底座）时才贴右上角；PC 放大窗口、4K、高 DPI 平板上通知会浮到屏幕中间偏右（点击底栏「作者信息」弹出的提示最明显）。
  - 新增 `scripts/patch_borealis_notification_anchor.py`（幂等补丁，带 `--selftest` 校验 `contentWidth → translationX` 映射：1280→1000、1371→1091、1670→1390、1969→1689），改为按真实 `contentWidth` 在每次 `notify()` 前重新贴边；`CMakeLists.txt` 在配置阶段自动应用（找不到 python3 则跳过，不影响构建）。

#### v0.5.3（2026-12-15，**R36S / Gizlet 硬解符号修复版**）

- **修复 R36S 硬解初始化误判跳过问题**：删除 `GstH264Decoder` 动态加载检查里并不存在的 `gst_app_src_set_do_timestamp` 符号查找（此前该 `dlsym` 报错 `missing GStreamer symbol: gst_app_src_set_do_timestamp`，导致 `v4l2slh264dec` 尚未打开即回退 `软解 4T`；而 `appsrc` 的 `do-timestamp=true` 属性本就已在 `gst_parse_launch` 管线描述中启用）。同时清理另外两个未使用的强依赖符号（`gst_structure_get_name`、`gst_deinit`），并在找不到 `gst_buffer_unref` / `gst_sample_unref` 符号时回退到 `gst_mini_object_unref`。
- **补全管线异步错误与主机动态加载回归测试**：`GstH264Decoder::pullFrame()` 拉不到样本时会立即排空 `GstBus` 错误并输出具体报错及触发回退，不再静默超时；修复缺失 GStreamer 共享库时双重调用 `dlerror()` 传入空指针导致崩溃的问题；`test_m13_hw_decoder_policy`（`./scripts/dev.sh test`）现会在宿主机上实测 `GstH264Decoder::probeAvailability()` 校验全部 `dlsym` 符号真实存在。

#### v0.5.2（2026-12-15，**R36S / Gizlet 修复版**）

- **Gizlet 手柄按键错乱修复**：`scripts/patch_borealis_r36s_gamepad.py`（V2）把 dArkOS 的
  `GO-Super Gamepad`（`back:b12,start:b13,dpup:b8..dpright:b11`）与 Gizlet OS 的
  `r36s_Gamepad` 区分开：`r36s_Gamepad` 优先读取 `SDL_GameControllerMappingForDeviceIndex`
  并只交换 `a:b0` 与 `b:b1`，找不到系统映射时再回退到 Gizlet 标准 evdev 键位
  （`back:b8,start:b9,dpup:b13..dpright:b16`），彻底解决左十字键变成 `+`、Select/Start 变成上下键的问题。
- **GStreamer V4L2SL 硬解真正启用**：修复 `gst_element_set_state(..., PLAYING)` 返回值判断反转
  （`0 = GST_STATE_CHANGE_FAILURE`，`1/2/3` 均表示成功而非失败）导致每次都直接退回 `软解 4T` 的问题；
  补齐 `GstBus` 错误解析、基于 `GstVideoMeta` 的跨距对齐解包，并在首帧前对直出 NV12 失败自动切换至
  `videoconvert` 回退管线。
- **音频防卡顿与低 CPU 占用**：修复 `AudioPlayer` 喂料线程在等待乱序/释放窗口时 `jitter.size() > 0`
  导致条件变量 0µs 忙等占满一核 CPU 的问题（新增 `JitterBuffer::nextWaitMs()` 精确睡眠）；去掉对已到达包
  叠加 30ms 释放延迟的 RTT 放大效应，将积压裁剪改为幂等的 `requestTrimTo()` 防止连续扣多帧清空缓冲；
  SDL 音频块回调调回 1024 帧（21.3ms）并在 `DesktopAudioMixer` 增加 60ms 预缓冲（欠载后平滑淡出/淡入重蓄水），
  显著抑制高 RTT 抖动与软解 CPU 波动下的卡顿和爆音。

#### v0.5.1（2026-12-15，**R36S / Gizlet 修复版**）

- **启动器补齐 Gizlet Runtime 环境**：静态 `bin/launcher` 现在与 `gizlet-run` 一致地导出
  `GIZLET_FONT_DIR`、EGL/GLES/GBM/Vulkan 驱动目录、ALSA 配置、GStreamer 插件与注册表、GIO 模块目录，
  并为应用 UID 准备可用的 `XDG_RUNTIME_DIR`；修复本地安装后 SDL 创建窗口报
  `EGL not initialized` 闪退的问题，GStreamer 也能找到 Runtime 1 的插件。
- **大厅拼音搜索支持别名**：`人中之龙` 与 `如龙`（以及最终幻想/太空战士、生化危机/恶灵古堡等常见叫法）
  互相建立搜索别名，输入 `rulong`、`rl` 或 `如龙` 都能命中 `人中之龙 6`。
- **搜索键盘不再逐字母刷新大厅**：只在确认输入后应用搜索并重建网格，去掉每个字母都触发的通知，
  修复 R36S 上每敲一个字母全屏蓝底闪烁的问题。
- **HUD 恢复解码方式显示**：`解码` 字段改为 `硬解 V4L2SL / 软解 4T` + 耗时，按 640px 宽度自动缩小字号，
  不再溢出；暂停菜单和日志仍保留后端信息。
- **硬解与性能**：`v4l2slh264dec` 优先使用直接 NV12 输出，`videoconvert` 仅作回退，减少一次 CPU 转换；
  GStreamer 启动失败时记录具体原因并回退软解。打包不再重复携带 Runtime 1 的 GLib/GIO/PCRE2/FFI 等基础库，
  避免旧版 Ubuntu `libpcre2-8` 覆盖 Runtime 的 GStreamer 依赖。音频增加 30ms 抖动缓冲释放延迟、
  积压时裁剪而不是整段清空、SDL 缓冲提高到 2048 帧，降低声音卡顿和爆音。
- **Gizlet 手柄映射**：同时匹配 Gizlet OS 的设备名 `r36s_Gamepad`，按真实 GUID 注册 `a:b1,b:b0`
  的标签映射，修复系统内 ABXY 正常、串流游戏里只有 A/B 互换而 X/Y 正常的问题。

#### v0.5.0（2026-12-15，**R36S / Gizlet 专项版**）

- **全新 Gizlet OS `.gzl` 安装包**：入口改为静态 ELF 启动器，直接调用 Gizlet Runtime 1 的
  `ld-linux-aarch64.so.1 --library-path "<app>/lib:<app>/lib/ffmpeg-fallback:<runtime>/lib"`，
  不再受 `gizlet-run` 覆盖 `LD_LIBRARY_PATH` 的影响；包内补齐 13 个 Debian 13 传递依赖，
  并新增 `gizlet.toml` 与商店素材/中英文介绍。
- **资源路径改为运行时解析**：新增 `scripts/patch_borealis_resource_path.py`，
  `brls::getResourcesPath()` 依次检查 `LEVELUP_RESOURCE_DIR`、工作目录、可执行文件相邻目录
  （`<app>/resources`、`../share/LevelUP/resources` 等），去掉写死的
  `/usr/local/share/moonlight-switch` 前缀；Gizlet 包里的字体、i18n、图标和游戏库全部可直接找到。
- **界面音效与串流音频共用同一个 SDL 设备**：新增 `DesktopAudioMixer` 软件混音环（游戏 PCM +
  按键音），解决 Gizlet OS 单硬件 PCM（rk817，无 PulseAudio/PipeWire）下串流无声的问题；
  R36S 上不再需要 `AUDIODEV=dmix` 的临时绕过。
- **H.264 无状态 V4L2 硬件解码**：新增动态加载的 GStreamer `v4l2slh264dec` 后端
  （`h264parse ! v4l2slh264dec ! videoconvert ! NV12 appsink`），自动识别 R36S 的
  `/dev/video0|1`，H.265 或插件/设备不可用时回退 FFmpeg 软解；`LEVELUP_H264_DECODER`
  支持 `auto|v4l2sl|v4l2m2m|rkmpp|software`。
- **R36S 在线更新**：新增 `update-gizlet.json` 与 `.gzl` 更新流程，优先通过
  gh-proxy / ghproxy.net 等 GitHub 国内加速节点检查与下载，校验 SHA-256 和 ZIP 结构后，
  调用 `gizlet store upgrade io.github.levelup.levelup` 交给 Gizlet 商店完成屏幕确认安装；
  非商店安装时保留已校验更新包并给出本地安装路径。
- **诊断日志**：启动时记录解析到的资源目录、实际音频设备与解码器后端（`V4L2SL(Gst)` / `SW`）。
- **dArkOS / GO-Super Gamepad 修复**：新增 `scripts/patch_borealis_r36s_gamepad.py`，运行时按设备真实
  GUID 注册完整 R36S 映射（`back:b12,start:b13`、`a:b1,b:b0`）；Linux 启动时忽略旧的
  `SDL_JOYSTICK_DEVICE=/dev/input/js0`，避免同一只手柄被枚举两次。
- **小屏 UI 修复**：串流 HUD 去掉多余的“软解/硬解”徽标（避免 640 宽整行溢出）；大厅快捷菜单在
  480p 高度下自动压缩行高和间距，底部“退出游戏”完整显示。
- **自带虚拟键盘 + 拼音搜索**：虚拟键盘自适应 640×480（面板宽度不再超过屏幕），游戏内键盘不再溢出；
  大厅搜索改用同一套键盘（不依赖系统输入法），支持中文名、全拼（如 `yongjiezhi`）和首字母
  （如 `yjz`）搜索；中文拼音表由 `scripts/gen_pinyin_map.py` 生成到
  `resources/levelup/pinyin_map.txt`。搜索框在窄屏下同步缩短显示文本。

#### v0.4.17（2026-12-09，**正式版 / stable**）

- **退出入口移到快捷菜单**：设置中心的「退出游戏」移除，改为大厅快捷菜单（右上角「菜单」）末尾的
  独立分组项：电源图标 + 红色危险样式，点击直接退出。用户明确要求「退出」放菜单里、不放设置中心。
- **串流分辨率新增「自动 (按设备分辨率)」并设为桌面 / Android 默认**：640×480、800×600、1366×768
  这类非标准分辨率不再被拉到 720p/1080p，而是按设备真实分辨率向云端申请实例（宽高取偶、
  竖屏按 16:9 收拢、超过 1080p 等比缩到 1080p 以内）。设置仍可手动选 720p（省流量）/ 1080p（高清），
  Switch 端行为不变（底座恒 1080p，掌机 720/1080 两档）。
- **设备档案报真实屏幕尺寸**：`CGReqLaunchGame.deviceInfo` 的 `resolution_width/height` 从写死的
  3040×1904 改为设备本体实际分辨率；与「本次申请的编码尺寸」分开上报。
- 修复：损坏的游戏库缓存（条目缺标题）会让应用误判「缓存可用」而不再回落内置游戏库——空名条目
  现在直接丢弃。

#### v0.4.16（2026-12-09，**正式版 / stable**）

- **大厅设置新增「退出游戏」**：设置列表末尾独立分组「应用」里的红色按钮，点一下直接退出
  （走 `Application::quit()` → 主循环返回 → `main.cpp` 统一收尾），不做二次确认。
- **修复「按键翻转」按确认后瞬间变返回、直接退出菜单**：`setSwapInputKeys()` 是下一帧才按新映射
  重算按键状态的，按着确认键（A）时切换映射，同一颗物理键下一帧就被判成「刚按下 B」→ 触发背面
  的返回动作。现在改成「A/B/X/Y 四个动作键全部松开后」再生效（新增 `ui/input_swap_defer`），
  串流暂停菜单里的按键布局也一并改掉（原来靠 `brls::delay(250)` 兜底，长按仍会误退出）。
- **分类标签栏支持窄屏左右滚动**：640×480 / 800×600 这类小窗口（或分类很多时）标签条会超出可视宽度，
  右侧的「我的收藏」「分类 N」被裁掉且手柄够不到。现在换分类时会把选中药丸自动滚到可视区中央，
  分辨率/布局变化后重新居中（触摸拖拽与滚轮本来就能滚）。
- **桌面端按物理分辨率决定每行列数**：Windows/Linux 原来被 auto UI 缩放把逻辑宽压在 ~1280，
  大屏只是「整体放大」，每行恒 5 个游戏。现在桌面按 300px 的物理卡宽上限算列：
  1080p → 6 列、1440p → 8 列、4K → 10 列（掌机 Switch 与 Android 沿用原 420px 口径，观感不变）。
- **设备报文机型标识改为 `dxlinuxtv`**：`clientInfo` 的 `model` / `device` 与 `CGReqLaunchGame`
  的 `deviceInfo.model` 统一上报 `dxlinuxtv`（键顺序、其余字段与签名向量均不变）。

#### v0.4.15（2026-12-08，**正式版 / stable**）

- **网络体验优化**：
  - 优化云端节点连接、线路备用切换与退出释放稳定性，减少连接异常与无效等待。
- **界面问题修复**：
  - 修复游戏内暂停菜单状态栏内容过长时的显示溢出问题。
  - 修复大厅游戏封面选中缩放动画时的文字抖动，优化选中高亮效果。

#### v0.4.14（2026-12-07，**正式版 / stable**）

- **新增半透明内置虚拟键盘与云端中/英输入法切换**：
  - 串流时支持呼出高通透半透明内置虚拟键盘，手柄（十字键 / 左摇杆 + 快捷键）与触屏均可直接操作，底部快捷键说明配备独立高对比度底条，透视画面的同时清晰易读。
  - 接入云端中/英文输入法切换，按 `R` 或点击「中/英」即可在云端直接切换中文输入。
- **修复长按按键与暂停菜单时的异常持续震动**：
  - 修复部分场景下长按手柄按键或打开游戏内暂停菜单后手柄持续震动不停止的问题。

#### v0.4.13（2026-12-05，**正式版 / stable**）

- **接入 Switch 原生界面音效与微震动反馈**：
  - 大厅选游戏、确认点击、分类与分页切换、弹窗返回及游戏内菜单操作全面接入 Switch 系统界面音效。
  - 音量、震动强度、灵敏度滑块调节时随进度提供音高变化刻度音、松手提示音与边界提示。
  - 各项界面操作搭配轻微 HD 震动反馈（强度跟随全局震动强度调节），设置中心新增「界面音效」与「界面微震动反馈」独立开关。
  - 修复方向键连按或到达列表边界时偶发误报错误提示音的问题。
  - 修复在「最近游戏」或「我的收藏」中点开游戏详情后直接取消返回时误触发大厅列表刷新的问题。

#### v0.4.12（2026-12-05，**正式版 / stable**）

- **全界面苹果风细节统一打磨**：
  - 彻底移除设置中心、账号管理、游戏内菜单及各类弹窗主按钮下方多余阴影，改为干净的哑光圆角按钮与精致聚焦光环。
  - 将大厅分页、搜索空态及更新弹窗按钮统一为同一套胶囊按钮视觉规范，并将设置中心「完成」按钮固定在弹窗底部操作区。
  - 统一大厅底栏、顶栏胶囊、串流加载页、性能统计浮窗及触屏提示胶囊的配色与毛玻璃质感，整体观感更柔和统一。
  - 修复滑块与单项选择行无法用摇杆调节的问题，现已同时支持摇杆与十字键调节。

#### v0.4.11（2026-12-05，**正式版 / stable**）

- **大厅与弹窗界面细节打磨**：
  - 统一大厅顶栏胶囊与分类标签样式，移除菜单按钮与激活标签下方被截断的多余阴影。
  - 修复设置中心与游戏内菜单列表行选中放大被边缘裁剪的问题，改为不溢出的细腻聚焦高亮与柔和底色过渡。
  - 隐藏遮挡列表内容的粗大滚动条，替换为右侧边距内的极细胶囊滚动指示器。
  - 统一快捷菜单、游玩历史、操作说明与更新日志的选中框风格，消除不一致的粗蓝框。

#### v0.4.10（2026-12-05，**正式版 / stable**）

- **大厅与菜单视觉效果优化**：
  - 全面优化大厅、各级菜单与游戏内菜单视觉效果，卡片选中增加立体抬高动效，震动强度、灵敏度与音量支持无极滑动条调节。

#### v0.4.9（2026-12-04，**正式版 / stable**）

- **修复游戏内切换按键布局误退菜单**：
  - 在游戏内暂停菜单从 Switch 原生布局切换为 Xbox 布局时，延迟切换界面确认/取消映射，避免同一次按键瞬间关闭菜单。
  - 性能统计 HUD 的网络延迟标签明确显示为 `RTT XXms`。
- **优化热更新弹窗与设置中心**：
  - 热更新弹窗更新日志支持方向键/摇杆聚焦并上下滚动浏览完整内容，下载完成后始终提供「立即重启 / 立即退出重启」主按钮。
  - 进一步精简「设置中心」，移除与快捷菜单重复的游玩历史、清缓存、安装桌面图标及登出按钮，只保留系统与串流设置项。

#### v0.4.8（2026-12-04，**正式版 / stable**）

- **新增「游玩历史」页面**：
  - 在快捷菜单与设置中心新增「游玩历史」，可浏览最近游玩的游戏列表、云端累计游玩时长（`X小时Y分钟`）与上次游玩时间，点击条目可直接进入游戏详情。
- **竖版封面卡片与弹窗体验优化**：
  - 修复竖版封面底部半透明遮罩下边缘未对齐圆角的问题，增大遮罩高度并放大游戏名称字号。
  - 热更新弹窗的更新说明支持上下滚动浏览，更新完成后统一提供「立即重启 / 立即退出重启」主按钮。
  - 按 `+` 键直接打开与右上角一致的快捷菜单，精简「设置中心」仅保留系统与串流设置项。
  - 「操作说明」补充体感陀螺仪辅助瞄准使用指南。

#### v0.4.7（2026-12-04，**正式版 / stable**）

- **优化设置与账号信息显示**：
  - 修复设置与账号管理中的闲时/忙时说明直接显示 HTML 标签的问题，现已转为纯文本清晰排版。
  - 将设置中的「HP 能量」「MP 能量」与「VIP 到期」拆分为独立条目，解决单行文字过长导致的重叠问题。
  - 优化「账号管理」弹窗布局为可滚动双栏按钮，避免内容过多时上方卡片被遮挡。
- **恢复竖版封面卡片圆角投影**：
  - 为竖版游戏封面卡片恢复柔和圆角矩形阴影，增强卡片层次感。

#### v0.4.6（2026-12-04，**正式版 / stable**）

- **云端多设备同步**：
  - 大厅「最近游戏」与「我的收藏」改为与账号云端同步，多设备间自动保持一致，收藏/取消收藏实时同步云端。
  - 游戏详情页新增显示该游戏的云端累计游玩时长与最后游玩时间。
- **HP / MP 余额与闲时/忙时说明**：
  - 大厅顶部与设置「账号与登录」直接显示 HP / MP 数值及当前闲时/忙时状态，并在账号信息下方展示闲时/忙时定义与消耗说明。
- **竖版游戏封面与详情优化**：
  - 大厅改为 5 列竖版封面卡片，完整展示竖版封面并在底部叠加半透明信息条；点击卡片进入详情页可查看更完整的游戏介绍与游玩记录。

#### v0.4.5（2026-12-04，**正式版 / stable**）

- **修复 Switch 长时间休眠唤醒后直接进游戏卡死或进不去游戏的问题**：
  - 休眠唤醒后不再卡死在启动加载画面，也不再出现需重启软件才能重新进入游戏的情况。
  - 唤醒后自动等待 Wi-Fi 网络重新就绪再发起连接，并支持在连接或等待网络恢复期间随时按 B 取消返回大厅。

#### v0.4.4（2026-12-04，**正式版 / stable**）

- **修复双手柄同被识别为 1P 的问题，正式支持双人同屏游玩**：
  - 双无线手柄、或掌机加外接手柄，在双人游戏中默认自动分配为 1P 与 2P，并支持各自独立震动。
  - 串流暂停菜单支持在「自动（支持双人）」与「单人（合并为 1P）」之间切换，顶部状态栏可查看 1P / 2P 连接状态。

#### v0.4.3（2026-12-04，**正式版 / stable**）

- **新增双手柄游玩支持（1P + 2P）**：
  - 支持两套完整手柄同时联机游玩：底座/桌面模式连接第二套手柄（`No2`）自动识别为 2P 并行采集，同时支持在串流暂停菜单开启「掌机 1P + 外接 2P」分离模式。
  - 会话层按需向云端申请/回收第二路虚拟手柄（`vPad`），手柄数据包携带双人 `activeGamepadMask`，HD 震动按 `vPad` 分路驱动 1P / 2P 手柄。
  - 串流暂停菜单顶部状态栏实时显示 1P / 2P 连接与 `vPad` 分配状态。

#### v0.4.2（2026-12-03，**正式版 / stable**）

- **大厅导航与流畅度优化**：
  - 修复 4 列游戏网格按上/下方向键跨行时左右跳列的问题，实现同列直线上下对齐。
  - 优化大厅卡片绘制与封面纹理分帧加载，缩短焦点高亮与滚动动画时长，提升按键响应跟手度。
- **大厅 HP / MP 时长实时同步**：
  - 退出游戏返回大厅及驻留前台时自动静默刷新账号信息，顶栏 HP / MP 剩余时长实时更新。
- **游戏内支持震动强度调节**：
  - 串流暂停菜单（长按 `-` + `+`）新增 HD 震动强度 5 档调节（`0% / 25% / 50% / 75% / 100%`），支持局内实时生效。

#### v0.4.1（2026-12-03，**正式版 / stable**）

- **送福利：又为 Switch 用户申请了 6000 积分**：
  - 新用户扫码登录即可领取。
  - 老用户退出登录，在小程序里解绑设备后重新扫码登录即可领取。

#### v0.4.0（2026-12-03，**正式版 / stable**）

- **登录后自动获赠 3000 积分**：
  - 登录后账号自动获赠 3000 积分。
- **大厅导航与流畅度优化**：
  - 修复 4 列游戏网格按上/下方向键跨行时左右跳列的问题，实现同列直线上下对齐。
  - 优化未聚焦卡片阴影绘制、实现封面纹理分帧限流上传、缩短焦点高亮与滚动动画时长并提升 UI 主线程优先级，在保持原有 UI 美观的基础上大幅提升大厅浏览跟手度。
- **大厅 HP / MP 时长实时更新**：
  - 退出游戏返回大厅及驻留前台时自动静默刷新账号信息，顶栏 HP / MP 剩余时长实时同步。

#### v0.3.9（2026-12-02，**正式版 / stable**）

- **新增陀螺仪辅助瞄准（默认关闭，可随时开关）**：
  - 接入 Switch 六轴传感器（同时支持掌机模式、Pro 手柄与双 Joy-Con），参考《塞尔达传说：王国之泪》重力世界空间 + Player Space 算法解算偏航与俯仰，支持静止零偏自动校准。
  - 大厅设置与串流暂停菜单（`-` + `+`）均支持实时切换触发方式（`关闭 / 按ZL开启 / 常开`）、输出模式（`右摇杆 / 相对鼠标`）、灵敏度（`50% ~ 300%`）与 `Y 轴反转`。
  - 输入桥升级为固定 125Hz（8ms）节拍与自适应角速度低通滤波，右摇杆模式配备反死区平滑补偿并增强垂直俯仰比例，确保上下左右移动连贯跟手。

#### v0.3.8（2026-12-01，**正式版 / stable**）

- **修复部分游戏无法输入的问题**：
  - 虚拟键盘输入纯 ASCII 文本（英文、数字及常用符号）改为发送真实键盘 VK 按键序列，解决部分游戏忽略剪贴板粘贴（PasteText）导致无法输入的问题（注：受云端协议限制，中文仍无法直接输入）。
- **ABXY 按键布局升级为三档选项**：
  - 大厅设置与游戏内暂停菜单均支持三档切换：「NS 布局（游戏/软件均原生）」「游戏 Xbox / 软件 NS」「游戏与软件均 Xbox」，并修复启动时 `main.cpp` 覆盖软件按键布局导致偶发不生效的问题。
- **底座模式自动切换画质与分辨率**：
  - 插入底座时自动静默切换为 `1080p`（`videoLevel=2`，12M/s）；拔出底座后保持 `1080p 12M/s` 超采样清晰度；掌机分辨率默认改为 `1080p`（2 档 12M/s，可在设置中切回 720p 省流量）。
- **游戏内菜单新增「打开虚拟键盘」**：
  - 暂停菜单新增「打开虚拟键盘」按钮，底座电视模式下也可直接用手柄呼出系统虚拟键盘向游戏输入内容，且打开时自动收起暂停菜单并避免按键穿透。

#### v0.3.7（2026-11-29，**正式版 / stable**）

- **修复系统浅/深色主题自动切换失效**：
  - 在窗口焦点恢复事件增加 `250ms` 延迟二次校验，并在大厅处于前台时通过主循环每 `500ms` 节流轮询 `setsysGetColorSetId`，解决 `SuspendHomeSleep` 或部分系统环境下从 HOME / 系统设置切回大厅时主题不自动刷新、需点击菜单或详情才变主题的问题。

#### v0.3.6（2026-11-29，**测试版 / pre-release**）

- **自动更新链路验证版**：仅提升版本号至 `v0.3.6`（无功能代码改动），用于验证 `v0.3.5` 客户端启动检查更新、CDN 压缩包流式下载解压、SHA-256/NACP 校验、热重启与旧版自动清理全流程。

#### v0.3.5（2026-11-29，**正式版 / stable**）

- **大厅游戏收藏功能**：
  - 分类栏新增「我的收藏」分区，游戏详情弹窗支持按 `X` 或点击按钮「加入收藏 / 取消收藏」，按当前登录账号（及访客）独立持久化至 `favorites_<userId>.json`。
- **程序内在线升级（OTA 自更新）**：
  - 启动进入大厅自动检查新版（可在设置中关闭）并弹窗提示，顶栏显示可点击的「更新 vX.Y.Z」角标，设置中心与右上角快捷菜单均支持手动检查更新。
  - 优先从 Cloudflare CDN（`levelup.niujuyan.de5.net`）拉取 `zstd` 压缩包（约 41% 体积，支持流式解压并同步计算 SHA-256），主节点异常或低速时自动切换至 GitHub 加速镜像兜底。
  - 下载先写入隐藏临时文件 `.part` 并校验 SHA-256、文件大小、`NRO0` 魔数与 NACP 版本号，绝不覆盖正在运行的 `.nro`；未开流时支持 `envSetNextLoad` 一键热重启进入新版，重启进入新版后自动清理旧版 `.nro`（回滚运行旧版时拒绝误删）。

#### v0.3.4（2026-11-28，**正式版 / stable**）

- **大厅 UI 重构**：
  - 全面重构大厅视觉与组件（`LobbyPalette` / `StyledSurfaceBox` / `VectorIconView`），支持跟随 Switch 系统浅色 / 深色主题自动切换（从系统设置切回前台自动刷新）。
  - 顶栏升级为胶囊搜索框、账号胶囊与快捷菜单按钮，新增快捷菜单（含手动刷新目录、清除封面缓存、按键说明弹窗等）与更清晰的卡片/弹窗层级。
- **画质与传输优化**：
  - 提高 720p 下带宽，优化掌机画质。
- **性能优化**：
  - **优化音频 2ms 轮询**：将 Audren 音频 feeder 线程由固定 2ms 忙轮询改为条件变量事件驱动等待，减少高频 CPU 唤醒。
  - **关闭冗余 GPU 后处理**：关闭不用的 GPU 后处理管线（如 RCAS / 超分），降低 GPU 负载与发热。
- **后台挂起与功耗优化**：
  - **大厅允许系统挂起**：大厅默认启用 `AppletFocusHandlingMode_SuspendHomeSleep`，按 HOME 回桌面或按电源键息屏后由系统直接冻结进程，不再后台空转耗电发热。
  - **游戏中短时省电保活 + 超时自动挂起**：串流期间切到后台时立即暂停视频解码、音频解码 / Audren 与 GPU 渲染，仅保留 5 分钟轻量网络心跳（5 分钟内切回前台立即请求关键帧恢复画面，超过 5 分钟自动断开串流退回大厅并恢复系统挂起）。

#### v0.3.3（2026-11-27，**正式版 / stable**）

> 从这一版起 `v0.3.x` 系列退出「实验性」：优选节点选路、悬浮触控栏、鼠标锁定与退出链路都已在实际对局中验证稳定，作为正式版发布。以下改动自上版 `v0.3.2` 起累积。

- **优选边缘节点逻辑重做（选路真正生效）**：
  - 测速探针从 libcurl 7.69.1 `CONNECT_ONLY` 改为**非阻塞 BSD socket + `poll()`** 直接计三次握手耗时，优先直连 `dialpoints` 给出的 `rtt_ping_address` IPv4（省掉额外 DNS 查询与解析劫持），单点超时 200 ms 放宽到 900 ms（对齐 `go-client`），并支持 `spare_address` 的主机名/IPv6 兜底解析。修掉 Switch 上「所有点都记 999 ms → `pickArea` 恒为 0」导致选路形同虚设的问题。
  - **主/备双区域表态**：新增 `pickPreferredAreas()`，`union/apply` 同时上报首选 `area_type` 与次选 `try_area_type`；调度没给首选时按次选兜底，日志同时打印 `askedArea` / `askedTry`。
  - **反馈记账修正**：`mergeDialCache()` 覆盖测速条目时不再误清 `live_rtt` / 丢包 / `rejects`；服务端回包 `area=0`（未指派）不再误记一次「被拒」；`area=0` 时额外 dump apply 回包字段结构（`describeApplySchema`）便于排查。后台复测改为每点 1 次采样，缩短与首帧抢 Wi-Fi 的时间窗。
- **HUD 精简为单行**：
  - 原来两行的堆叠信息（`LevelUp | WxH fps | RTT | Loss | PLI | NACK` + 第二行 `vPad / 震动 / 音频解码·补包·延迟 / 视频解码·跳帧 / 链路状态`）合并成**一行半透明小胶囊**：`1280x720 | 59.9fps | 8.4Mbps | 网络 23ms | 解码 2.1ms | 丢包 0`，按文字实际宽度自适应，不再横向铺满整屏。
  - 新增实时指标：码率（RTP 收字节差值的指数平滑，Kbps/Mbps 自适应单位）、解码单帧耗时（NVDEC 解码往返，EMA 平滑）、**5 秒滑动窗实时丢包率**；串流暂停菜单的副标题也改用同一行紧凑格式。设置标题栏补上版本号（`LevelUp-NX 设置 v0.3.3`），一眼能确认当前跑的版本。
- **主界面快捷方式一次安装、升级 NRO 免重建**：
  - 内置轻量级链式引导器 `sdmc:/switch/levelup-nx/launcher.nro`（与 `LevelUp-NX.nro` 同仓构建并打包在 `romfs`）。桌面快捷方式统一指向该固定路径与固定 Title ID，由引导器扫描 `nro_dir.txt`、`sdmc:/switch/LevelUp-NX/`、`sdmc:/switch/levelup-nx/` 与 `sdmc:/switch/`，读取各 NRO 的 `NACP display_version` 与文件名语义版本，自动通过 `envSetNextLoad` 在同进程满血权限下链式加载最新 `LevelUp-NX-v*.nro`。
  - 后续删掉旧版 `.nro` 换成新版 `.nro` 后，旧的桌面快捷方式可直接启动新版；重装快捷方式时也会复用同一 Title ID 覆盖更新，不再多出重复图标。
- **修复主界面快捷方式显示 `ver.1.6.0`**：
  - 将 `APP_VERSION` 与 `MOONLIGHT_NACP_VERSION` 统一到单一版本变量，并在 `patchNacp()` 中显式清零并覆盖 `display_version`（同时清零 `lang.name/author`），避免沿用上游 Moonlight 默认的 `1.6.0` 或宿主游戏版本号。
- **修复优选边缘节点测速在 Switch 上全记 `999ms` 导致 `pickArea=0`**：
  - 把测速探测从旧版 `libcurl 7.69.1 CONNECT_ONLY` 改为直接非阻塞 BSD socket + `poll()` TCP 三次握手，优先直连 `dialpoints` 返回的 `rtt_ping_address` IPv4（跳过额外 DNS 查询与解析劫持），超时放宽到 900 ms（对齐 `go-client`），并在 `union/apply` 中同时上报次选区域 `try_area_type`。
  - 修复 `mergeDialCache()` 覆盖测速条目时误清 `live_rtt` / 丢包 / 拒绝惩罚的缺陷，以及 `unionApply` 回包 `area=0` 时误记一次拒绝的缺陷。
- **串流鼠标新增「鼠标锁定」模式与不遮挡底部轻提示**：
  - 触屏鼠标模式扩展为三档轮换：**点击模式** → **触控板模式** → **鼠标锁定**（锁定后触屏操作不传递到云端游戏，仅响应左上「虚拟键盘」与右上「鼠标模式切换」两个悬浮按钮），并同步接入大厅设置与串流暂停菜单。
  - 切换模式后的提示改为串流画面**底部居中非交互轻提示**（1.9s 自动淡出），不再使用右上角系统通知条遮挡切换按钮，支持连续点按切换。
- **彻底修复 Switch 退出期 `[FATAL] std::terminate` / 「由于发生错误，软件已关闭」**：
  - 查明 `libnx` 下 `pthread_detach()` 恒返回 `ENOSYS`，导致 `std::thread::detach()` 一定会抛出异常并在析构时触发 `std::terminate()`。`exit_guard` 改用 `libnx` 原生 `Thread` + `svcExitProcess()` 兜底、正常退出调用 `finishExitGuard()` 回收线程，并将 `rtc_session` 的 `graveyard` 改为进程常驻堆分配以避免 `__cxa_finalize` 析构 `libdatachannel` 全局态再次调用 `detach()`。

#### v0.3.2（2026-11-26，**实验性** / pre-release）

- **串流画面悬浮触控栏（点击屏幕显示，3 秒无操作自动隐藏）**：
  - **左上角「虚拟键盘」**：点击直接呼出 Switch 系统自带软键盘（支持中英文输入），确认后通过控制通道（`type=518, sub=50`）将文本直发云端游戏；键盘打开期间自动暂停背景手柄/触屏上报，关闭后恢复。
  - **右上角「鼠标模式切换」**：支持在 **点击模式**（触屏绝对坐标直接点击，默认）与 **触控板模式**（单指拖动相对移动光标、单指轻点左键、双指轻点右键、双指上下滑动滚轮）之间一键切换，并持久化到 `config.json`（`touchMouseMode`）。
  - 仅在游戏串流界面生效，不占用大厅界面；点击两个悬浮按钮时会自动屏蔽该次触屏穿透到云端游戏。
- **修复底座切手持退出崩溃与配置损坏无法启动**：
  - 大厅预热测速线程改为可 `join` 并在析构时汇合，避免退出时与 `curl_global_cleanup()` 竞争；`dialProbeOnceMs` 接入退出中止回调，切手持重绘与封面线程在退出期立即早退，退出前关闭 `levelup.log` 句柄。
  - `dial_rtt.json` 改为 `.tmp` + `rename` 原子写盘；`parseLibraryJson` 与 `dialCacheFromJson` 全部字段提取纳入 `try/catch`，损坏时安全回落，不再在启动期抛未捕获异常导致无法进入软件。

#### v0.3.1（2026-11-26，**实验性** / pre-release）

> 基于 `v0.3.0` 增加「掌机模式可选 1080p 超采样」。由于云端对 1080p 流的码率与编码参数上限更高，720p 掌机屏下申请 1080p 经 GPU 下采样呈现后锐度与细节明显优于直接申请 720p。

- **掌机分辨率设置**：大厅设置新增「掌机分辨率 (底座固定1080p)」选项（`720p (默认)` / `1080p (超采样更清晰)`），改完立即写入 `config.json`（字段 `handheldResolution`，缺省或旧配置默认 `720`）。
- **底座行为不变**：底座/主机模式始终固定向云端申请 `1920x1080@60`，不受该选项影响。
- **界面与日志同步**：顶栏输出徽标（`掌机 720p60` / `掌机 1080p60` / `底座 1080p60`）和游戏详情页摘要实时联动，插拔底座也会自动刷新顶栏；起流日志新增 `[StreamView] target resolution WxH (mode=..., handheldSetting=...p)` 便于核对。

#### v0.3.0（2026-11-26，**实验性** / pre-release）

> 这一版是「优选边缘节点」的实验分支：核心逻辑全在本地，起流链路零等待，但 `area_type` 是否被服务端采纳仍需实测。日志里 `askedArea=` 与 `area=` 的对照就是判据。

- **大厅预热测速**：学到 LP `uuid` 与游戏 `pkgName` 后（`config.json` 持久化），一进大厅就在后台拉 `dialpoints` 并对各区域探测——此时**既没有云实例也没有 flow，完全不消耗云游戏时长**。于是「点启动」之前手里就是新鲜的全区延迟表，不再像 v0.2.0 那样要等玩过一局才有数据。
- **真实会话质量回流**：退出时把这一局在命中 `area/idc` 上的 WebRTC RTT、丢包千分比、首帧耗时写回 `dial_rtt.json`。打分权重 **live 0.6 / probe 0.4**；丢包 ≥1% 加 200、≥5% 加 800，首帧 >8s 加 100，会话直接失败加 3000。
- **申请时按打分表态**：`area_type` 取综合得分最优区域。数据不足、得分超过信任阈值（900）、被服务端拒过两次、或该区域在排队 → **不指定**，回落到官方行为（`area_type=0` 交给服务端）。服务端没给到请求的区域 → `rejects++`；响应 `queue_info.rank>0` → 排队惩罚。两者都写回缓存影响下次排序。
- **后台复测节奏**：改成「首帧之后再等 10s」才启动，采样 5 次 → **3 次**、并发 2 路，最坏耗时从 ~13s 压到 ~5s，且不与首帧抢 Wi-Fi 队列。
- **配置/缓存兼容**：`config.json` 新增 `lpUuid`、`lastPkgName`；`dial_rtt.json` 新增 `live_rtt / loss_permille / first_frame_ms / live_ok / live_ts / rejects / queue_rank`，旧文件缺字段按默认值读取，不会丢已有数据。
- **日志**：`[Lobby] dial prewarm start|skipped`、`[Dial] prewarm points=/done entries=/bestArea=`、`[Session] dial history= pickArea= score=`、`unionApply OK … area= idc= queue= askedArea=`、`scheduler ignored asked area=`、`[Dial] live area= rtt= loss= first= ok=`。
- 单测 `test_m7_dial_rtt.cpp` 扩到：打分权重/惩罚、区域选择与回退、拒绝与排队记账、真实会话回流、旧缓存兼容。

#### v0.2.0（2026-11-26）

- **边缘节点首次按官方逻辑参与选址**：此前移植版每次起流都只是被动接受服务端下发的实例（`/v3/union/apply` 的 `access_info`），而原客户端（lp-sdk `muti_area_rtt`）会「开流稳定后后台测各区域机房 → 缓存 → 下一次申请时上报」。现在补齐整条链路：
  - `GET http://union-access.yuntiancloud.com:18088/v1/speed/dialpoints` 拉全量测速点（明文 http、无签名，按用户返回 `area_type/idc/isp/rtt_ws_url/rtt_ping_address`），跳过当前所在节点；
  - 每个区域用 libcurl `CONNECT_ONLY` 做 TCP 建连测 RTT（官方是 WS 每 100ms 发毫秒时间戳回显、>200ms 记 `999` 的等价实现），丢超时样本后取 **p95**；
  - 以官方 key 形状 `<公网IP>-<area_type>-<idc>` 落盘 `sdmc:/switch/levelup-nx/dial_rtt.json`，只保留最近 **10** 条；
  - 下一次 apply 时带 `dialtest_history_data`（`ts/ip/isp/country/province/city/area_type/idc/rtt_95`）交给调度；**首发没有历史时仍与官方一致**：`area_type=0`，由服务端按出口 IP 判断；
  - apply 响应新增解析并使用 `area_type`、`idc`、`spare_address[]`（BE 主接入地址连不上时按序尝试备用地址）、`area_stun_address/port`（作为首个 ICE STUN）、`uuid`、`dialpoint.rtt_ws_url`；
  - 退出流程补上官方 `/v3/union/release`（`stopGame` 之后 best-effort，失败只记日志）。
- **日志**：新增 `[Dial] area=… idc=… p95=…ms`、`[Dial] best area=…`、`[Dial] cache saved entries=…`，以及 `unionApply OK … area=… idc=… spare=…`，可直接对照判断这次被分到哪个机房。
- **单测**：新增 `tests/test_m7_dial_rtt.cpp`（p95 与超时剔除、缓存 key/JSON 往返/10 条上限/同 key 覆盖、apply 注入 `dialtest_history_data`+`area_type`、apply 响应解析 spare/STUN/uuid）。

#### v0.1.9（2026-11-25）

- **无线 Joy-Con 一进程序就小幅持续震动**：`borealis` 的 `SwitchInputManager::clearVibration()` 把频率（160/320）当成电机强度传给 `sendRumbleInternal()`，实际写出 `amp = 320`（`HidVibrationValue` 的幅值区间是 0~1，1.0 即满幅）配上 160/204 ≈ 0.78 Hz、320/204 ≈ 1.57 Hz 的次共振频率 —— 线性谐振马达这样驱动只会**微弱而持续地抖**，不是满幅狂震。它在控制器 style set 变化时被调用，正好命中「手柄已取下（无线连接）+ 启动程序」的时机；按 HOME 回桌面再进来 style 不再变、不再调用它，所以"出去再进来就好了"。现在：配置期打补丁把它改成真正的幅值 0；空闲震动看门狗重做为 45 个句柄全枚举（`Handheld` + `No1..No8` × `FullKey/JoyDual/Handheld/JoyLeft/JoyRight`）、不再因 `hidInitializeVibrationDevices()` 激活失败而放弃发送、启动后 ~60 Hz 突发补零并在 style 变化时重来、每秒回读实际幅值写进日志。
- **底座模式串流画面不全屏**：`LevelUpStreamView::draw()` 拿到的是 Borealis 内容单位而不是像素，底座下 `windowScale = 1.5` 时视频只画进 1920×1080 framebuffer 左上角的 1280×720 区域。现在按 `Application::windowScale` 换算出真实像素尺寸。
- **按 HOME 退出后系统提示「软件无法关闭」**：新增退出守卫（`OnExitRequest` → 撤回媒体播放声明、停震动看门狗并归零、3 秒硬退出兜底），退出时取消在途 curl 请求（`stopGame` 走关键请求通道，保证云端实例被释放），窗口失焦时降到 5 fps，避免主循环卡在 present。
- **串流中 HD 震动可能整段哑掉**：不再因震动设备激活失败而放弃发送。

#### v0.1.8（2026-11-24）

- 首页前向器（Home forwarder）换成官方图标；封面按控件实际像素解码；信号丢失时保留媒体、退出前先释放云端实例。

---

## 使用说明

### 1. 环境要求

- Switch 1（Erista / Mariko 均可），系统已装 **Atmosphere**，能从 `hbmenu` 启动自制程序。
- 一张放 `.nro` 的 SD 卡；外网可访问 LevelUp 服务（建议下行 ≥ 50 Mbps、延迟稳定，**优先 5 GHz Wi-Fi 或 USB 有线网卡**）。
- 一个已注册的 LevelUp 账号（微信 / LevelUp App 扫码登录）。

### 2. 安装

1. 从 [Releases](https://github.com/John-L-CN/levelup-switch/releases) 下载 `LevelUp-NX-vX.Y.Z.nro`，拷到 SD 卡：`sdmc:/switch/LevelUp-NX/`
   （文件名带版本号，方便保留旧版回滚；放进去的文件名随意，程序会在 `sdmc:/switch/levelup-nx/` 建自己的配置目录。）
2. 桌面图标（可选）：启动客户端后 `+` 进设置 → **安装到 Switch 主界面（桌面图标）**，返回桌面即可看到入口（需要大气层签名补丁 / `sys-patch`）。自 `v0.3.3` 起，快捷方式通过内置 `sdmc:/switch/levelup-nx/launcher.nro` 动态查找最新 `LevelUp-NX-v*.nro`，安装一次后**后续升级删除旧版 `.nro`、放入新版 `.nro` 无需重建快捷方式**（若之前装过 `v0.3.2` 或更早版本的旧桌面图标，删掉旧图标并在新版里重装一次即可）。
3. **必须以 Title Override（全内存）模式运行**：按住 `R` 键点开任意已安装游戏进入 `hbmenu`，再启动本程序。
   直接用相册（Album Applet）启动内存不够，大厅顶部会弹橙色提示，串流会失败。

### 3. 首次登录

1. 启动后按 `X`（或设置里的“微信 / App 扫码登录”）→ 屏幕显示登录二维码。
2. 手机微信 / LevelUp App 扫码 → 手机上确认登录。
3. 客户端每 2 秒轮询一次状态，成功后自动拉取账号信息（昵称、UID、VIP 到期时间、HP/MP 剩余时长），并把登录态写入 SD 卡，下次启动免登录。
4. 换号 / 登出：`+` → 设置 → **退出登录 (登出)**（只清本机凭据，不动云端账号）。

### 4. 大厅操作

| 按键 | 功能 |
| --- | --- |
| `A` / 触屏点卡片 | 打开游戏详情（详情页 `A` = 启动云游戏） |
| `B` | 关闭当前弹窗 / 返回 |
| `Y` | 打开系统软键盘搜索游戏（中 / 英 / 拼音关键字均可） |
| `X` | 未登录 → 扫码登录；已登录 → 账号详情（UID / 手机号 / VIP / 算力明细） |
| `L` / `R` | 上一个 / 下一个分类；触屏点顶部分类胶囊同效 |
| `ZL` / `ZR` | 上一页 / 下一页 |
| `+` | 打开设置 |
| `-` | 有搜索词时=清空搜索；否则=联网刷新账号与游戏库 |

顶栏从左到右：账号昵称（或 UID）、VIP 到期时间、`HP` / `MP` 剩余可玩时长（服务端返回秒数，界面按分钟显示）。

### 5. 设置项

`+` → 「LevelUp-NX 设置」：

| 分组 | 项 | 说明 |
| --- | --- | --- |
| 账号与登录 | 当前账号 / 扫码登录 / 退出登录 | 账号状态与凭据管理 |
| 串流与控制 | HD 手柄震动 | 震动总开关 |
| | HD 震动强度 | 0 / 25 / 50 / 75 / 100 % |
| | 掌机分辨率 (底座固定1080p) | 720p (默认) / 1080p (超采样更清晰)；仅掌机生效，底座始终 1080p |
| | 画质 | **固定「高清」**，不可调（云端档位 2）；弱网下云端会自动降码率 |
| | 画质优先模式 (VQ_FIRST) | 开启后云端按画质优先分配码率，静态画面不会被压糊（默认开） |
| | 默认显示性能 HUD | 起流后默认叠加单行性能条（分辨率 / 帧率 / 码率 / 网络 RTT / 解码耗时 / 实时丢包率） |
| | 触屏鼠标模式 | 点击模式（触屏绝对坐标直点）/ 触控板模式（滑动移动 + 轻点左键 + 双指右键与滚轮）/ 鼠标锁定（触屏不传给云端，只响应悬浮按钮） |
| | 反转摇杆 Y 轴 | 个别游戏上下反了再开 |
| | Xbox 按键布局 | 把 `A↔B`、`X↔Y` 互换（默认关，Switch 语义与云端一致） |
| | 串流音频音量 | 0 / 25 / 50 / 75 / 100 % |
| 操作 | 刷新在线游戏库 | 重新拉取账号信息 + 在线游戏目录（不动本地缓存文件） |
| | 清除本地封面缓存 | 封面显示异常时用，之后重进大厅会重新下载 |
| | 安装到 Switch 主界面 | 生成桌面 forwarder（见 §2.2） |

设置改完立即写盘（`sdmc:/switch/levelup-nx/config.json`），下次启动沿用。

### 6. 串流中操作

- 手柄按键原生直通云端，无需任何映射设置；触屏可当鼠标/触控板用。点击屏幕左上「虚拟键盘」呼出系统软键盘，右上按钮在 **点击模式 → 触控板模式 → 鼠标锁定** 之间轮换（每次切换在画面底部弹一条 1.9 s 的轻提示，不遮挡按钮）。
- **呼出串流菜单**：长按 `-` + `+` 400 ms，或同时按 `L` + `R` + `-` + `+`（立即触发）。
  菜单项：继续游戏 / 切换性能 HUD / 请求关键帧（画面花屏、卡顿时手动刷新参考帧）/ 开关震动 / 安全退出。
- **安全退出**会按序停媒体 → BE `cmd=43`（回收 vPad）→ `cmd=9`（退出游戏）→ `stopGame`（释放云端实例），最后才拆 WebRTC 传输层；顺序这么排是为了任何一步异常都不会跳过云端释放。直接关程序偶发会残留实例，客户端会在 `pending-release.txt` 里留下标记，下次启动先强制回收。
- 画面卡住/花屏时：先等 1–2 秒（客户端的丢包自愈会自动补关键帧），仍不行再从菜单点“请求关键帧”。
- **信令断开（HUD 显示“信令重连中(媒体继续)”）**：画面/声音继续，后台每 4 秒重试一次边缘信令；只有真正 8 秒收不到视频 RTP 才会判定“连接中断”。

### 7. 画质与带宽参考

画质固定为 **高清**（云端 `videoLevel=2`），客户端不再暴露档位选项：

| 分辨率 | 画质 | 大致码率 | 建议带宽 |
| --- | --- | --- | --- |
| 1080p60（底座 / 掌机超采样） | 高清 | 8–16 Mbps | ≥ 30 Mbps，延迟 < 50 ms |
| 720p60（掌机默认） | 高清 | 5–10 Mbps | ≥ 20 Mbps |

弱网下云端会自动降码率保帧率；如果长期糊，优先换 5 GHz / 有线网络，而不是降画质。

### 8. 数据文件

全部在 `sdmc:/switch/levelup-nx/`：

| 文件 | 作用 |
| --- | --- |
| `config.json` | `deviceId`（设备指纹，**不要随便清空**）、登录态（`sessionKey` / `ciKey`）、账号信息与全部设置项（含 `handheldResolution` 掌机分辨率、`touchMouseMode` 触屏鼠标模式）；v0.3.0 起还存 `lpUuid` / `lastPkgName`（大厅预热测速用，学到后自动写入） |
| `recent_<uid>.json` | 该账号的最近游戏（最多 12 条，按账号隔离） |
| `games_library.json` | 在线目录落盘缓存（离线时展示用；程序内置一份 romfs 兜底库） |
| `covers/` | 游戏封面缓存 |
| `pending-release.txt` | 起流成功后写入的「待释放」标记（`gameId\|pkgName`），云端实例释放成功后自动删除；下次启动会据此强制回收 |
| `dial_rtt.json` | 多区域测速缓存（`key = "<公网IP>-<area_type>-<idc>"`，最多 10 条）。v0.3.0 起每条还带真实会话回流（`live_rtt` / `loss_permille` / `first_frame_ms` / `live_ok`）与调度反馈（`rejects` / `queue_rank`），用于区域打分 |
| `levelup.log` | 运行日志（起流各阶段、ICE/DTLS、首帧、音频延迟/补帧、丢帧统计），排障时看这个 |

### 9. 常见问题

- **大厅顶部橙条提示“相册模式”**：用相册启动的，内存不足。按住 `R` 开任意游戏进 `hbmenu` 再启动。
- **提示 `1030001 登录过期`**：登录态失效，按 `X` 重新扫码。
- **起流卡在“等待云端首帧”**：多见于网络受限（UDP 被挡、NAT 严格）。看 `levelup.log` 里 ICE 是否 `connected`；换 5 GHz / 有线网络重试。
- **提示 `another game running`**：云端还有上次的实例。客户端会先自动 `stopGame` 强制释放再重试 `startGame`（最多重试一次）；若仍失败，等 1–2 分钟后退回大厅重新点启动。
- **声音断续 / 爆音**：客户端已内置 80–140 ms 抖动缓冲 + 缺包 PLC，收包线程与解码/喂料线程分离。若仍存在，看 HUD 的 `延迟:` 与日志 `aud(... plc=... trim=...)`：`trim` 一直涨说明网络下行抖动极大（换 5 GHz / 有线），`plc` 一直涨说明真的在丢音频包。
- **画面模糊、码率上不去**：画质已固定高清，确认“画质优先模式”已开；网络抖动大时云端会主动降码率。
- **花屏 / 拖影**：菜单里点“请求关键帧”；持续出现则换网络。
- **手柄无响应**：确认手柄已连接且被系统识别为主手柄（Settings → Controllers and Sensors）；HUD 里能看到 vPad 已分配即链路正常。
- **震动没有**：设置里 HD 震动已开、强度 > 0；部分游戏云端本身不下发震动。
- **封面空白**：设置 → 清除本地封面缓存，返回大厅重新进。
- **封面发糊**：封面纹理已按控件实际像素（含底座 1.5× UI 缩放）解码；SD 卡里缓存的是**原图**，换版本后进大厅会自动按新尺寸重新解码，不需要清缓存。若某张图本身源分辨率就低（云端 300px 缩略图），只能等云端换图。
- **程序崩溃**：`sdmc:/switch/levelup-nx/levelup.log` 末尾一般是现场；构建产物里的 `Moonlight.elf` 可用来 `addr2line` 定位。已知的“[FATAL] std::terminate”退出闪退已在 teardown 层修复（不再析构 libdatachannel 传输对象）。

---

## 许可与致谢

**本客户端由 B站 UP主「牛巨眼」制作与分享（bilibili 搜索：牛巨眼），欢迎关注支持。**

**本项目整体以 GNU General Public License v3.0（GPL-3.0）发布，与上游协议保持一致：**

- **许可**：全文见 [LICENSE](LICENSE)（GPL-3.0 标准文本，可在 <https://www.gnu.org/licenses/gpl-3.0.html> 获取）。本项目是 [`XITRIX/Moonlight-Switch`](https://github.com/XITRIX/Moonlight-Switch) 的派生作品（`app/src/streaming/**`、`app/src/libgamestream/**`、`app/src/` 其余上游文件、`resources/xml/**` 上游布局等均源自上游），因此**整个仓库（含本仓库新增的 `app/src/levelup/**`、`scripts/**`、`resources/` 中的本项目资源、README 等原创部分）统一按 GPL-3.0 授权**——不再区分双许可，也不对任何一部分附加额外限制。
- **分发义务**：分发编译产物（`.nro`）时请一并提供本许可全文与完整对应源代码（或 GPL-3.0 第 6 条允许的书面要约），并保留上游与 B站 UP主「牛巨眼」的版权声明与署名。
- **商业使用**：GPL-3.0 本身不禁商，但任何商业分发/预装/以服务形式提供同样受 GPL-3.0 约束（须开源对应源码、保留许可与署名，且不得对接收者追加限制）。
- 上游原始说明归档在 [docs/UPSTREAM_MOONLIGHT_README.md](docs/UPSTREAM_MOONLIGHT_README.md)。
- 依赖：`borealis`、`libdatachannel`（`libjuice` / `libsrtp` / `usrsctp`）、`mbedTLS`、`switch-ffmpeg`、`libopus`、`stb`、`nlohmann/json`，各自遵循其原始许可。
- 应用图标为 LevelUp 官方美术资源，仅随本客户端一同分发，不单独授权用于其它项目。
- 仓库不含任何个人凭据：登录态、设备指纹与缓存一律在运行时写入 SD 卡。
