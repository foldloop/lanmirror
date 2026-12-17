# LanMirror MVP 规格（协议 v1）

局域网手机投屏 + 电脑操作手机。两端低占用是第一约束：
手机零拷贝硬件编码，电脑用 Windows 自带 Media Foundation 硬件解码，单 exe 无第三方库。

## 架构

- 手机 APK（Java 原生，无 AndroidX 依赖，minSdk 29 / targetSdk 35，包名 com.lmf.lanmirror）
  MediaProjection -> VirtualDisplay -> MediaCodec 输入 Surface（H.264 硬编）-> TCP
  控制走 AccessibilityService.dispatchGesture + 全局动作 + 剪贴板粘贴。
- Windows 客户端（C++17 / Win32 / Winsock / Media Foundation H.264 MFT / D3D11 渲染）
  mingw-w64 交叉编译，静态链接，单文件 exe。禁止引入 FFmpeg/SDL/Electron。
- 单条 TCP 连接双向复用（全双工；手机编码写线程与控制读线程分离）。
  手机监听端口 27183。TCP_NODELAY，两端小收发缓冲，不做播放缓冲。

## 连接与配对

1. 用户在手机点「开始投屏」-> 系统授权弹窗 -> 前台服务（类型 mediaProjection）启动，
   界面显示局域网 IP 与 6 位配对码（每次启动重新生成）。
2. 电脑输入 IP + 配对码连接，先发 HELLO，手机校验通过才回 HELLO_OK 并开始推流。
3. 只允许一个客户端；新连接在已有会话时直接拒绝。配对码错误立即断开。
4. 通知栏常驻「正在投屏」+ 停止按钮。停止即断开并释放编码器。

## 帧格式（大端序，16 字节头）

| 偏移 | 类型 | 字段 |
|---|---|---|
| 0 | u8 | type |
| 1 | u8 | flags |
| 2 | u16 | reserved = 0 |
| 4 | u32 | payload_len |
| 8 | u64 | timestamp_us（发送方单调时钟，视频帧用编码 PTS） |

消息类型：
- 0x01 HELLO（PC->手机，JSON）{"version":1,"name":"PC","code":"123456"}
- 0x02 HELLO_OK（手机->PC，JSON）{"device":"...","width":1080,"height":2400,"codec":"h264","profile":"balanced"}
  width/height 为手机物理分辨率；编码分辨率以 VIDEO_CONFIG 的 SPS 为准。
- 0x03 ERROR（JSON）{"message":"..."}，发完断开
- 0x10 VIDEO_CONFIG：payload 为 Annex B 的 SPS+PPS（带 00 00 00 01 前缀）
- 0x11 VIDEO_FRAME：payload 为 Annex B 访问单元；flags bit0 = 关键帧
- 0x20 CONTROL（PC->手机，JSON，见下）
- 0x21 SET_PROFILE（PC->手机，JSON）{"profile":"eco|balanced|smooth"}
- 0x22 REQUEST_KEYFRAME（PC->手机，无 payload）
- 0x30 PING / 0x31 PONG：payload 8 字节，PONG 原样回 PING 的 payload
- 0x12 AUDIO_FRAME（手机->PC）：PCM s16le 立体声 48000Hz，payload 为原始采样，
  每包约 10ms（1920 字节）；timestamp_us 为采集时刻。手机用
  AudioPlaybackCapture（与投屏同一 MediaProjection 授权，API 29+），
  禁止内录的 App 无声属系统限制。PC 用 WASAPI 共享模式低延迟播放，
  积压超过约 100ms 丢弃旧音频保延迟。HELLO_OK 加 "audio":true 表示有音频。
- 自动连接（v0.3）：手机用 NSD 广播 _lanmirror._tcp（端口 27183，TXT 带设备名）；
  PC 发现后列出设备。首次配对输码成功后手机在 HELLO_OK 下发 token，
  PC 存 lanmirror.ini，之后 HELLO 带 {"token":"..."} 免输码；
  token 失效/手机重置后回退输码。断线后 PC 自动重连（退避 1/2/4s 上限）。

规则：
- 推流开始、旋转、切档后，手机必须先发 VIDEO_CONFIG，再发关键帧。
- PC 解码出错/丢帧恢复时发 REQUEST_KEYFRAME；手机用
  MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME 请求同步帧。
- payload_len 上限 4 MiB，超限视为协议错误断开。

## 控制消息（坐标均为 0..1 归一化，相对手机物理屏幕）

- {"action":"tap","x":0.5,"y":0.5}
- {"action":"long_press","x":0.5,"y":0.5,"durationMs":600}
- {"action":"swipe","x1":0.5,"y1":0.8,"x2":0.5,"y2":0.3,"durationMs":300}
- {"action":"stroke_start","id":0,"x":0.5,"y":0.5} /
  {"action":"stroke_move","id":0,"x":..,"y":..} /
  {"action":"stroke_end","id":0,"x":..,"y":..}
  用 GestureDescription.StrokeDescription.continueStroke 实现连续拖拽（willContinue）。
  move 节流：PC 端最多 60 次/秒合并发送。
  多点触控（v0.2）：id 区分并行手指（0..9，缺省 0 向后兼容），多个 id 可同时
  start/move/end；手机端把所有活跃手指合并进同一个 GestureDescription 分段
  dispatch（每段约 16ms，续接从各手指上一段精确终点开始，等待期间的 move
  按 id 合并为最新点；某 id end 时该手指 willContinue=false，其余继续）。
- {"action":"global","name":"back|home|recents|notifications"}
- {"action":"text","text":"要输入的文字"}：手机写剪贴板后对当前焦点节点
  ACTION_PASTE；无焦点节点时退化为仅写剪贴板。
- {"action":"key","name":"backspace|enter"}：尽力实现（backspace 操作焦点
  编辑框文本，enter 用 ACTION_IME_ENTER 或粘贴换行），失败静默。

## 画质档位（编码长边 / fps / 码率）

- eco：960 / 30 / 2.5 Mbps
- balanced（默认）：1280 / 30 / 4 Mbps
- smooth：1920 / 60 / 10 Mbps

编码器要求：AVC、无 B 帧（KEY_MAX_B_FRAMES=0，API 支持时）、
KEY_LOW_LATENCY=1（API 30+）、KEY_PRIORITY=0（实时）、I 帧间隔 2 秒、
码率模式 VBR。编码尺寸保持手机宽高比，长边对齐到 16 的倍数，短边偶数。
旋转时重建编码器与 VirtualDisplay 尺寸（或 resize + setSurface），
随后发新 VIDEO_CONFIG + 关键帧。

## Windows 客户端行为

- 启动窗口：IP 输入框（记住上次，存注册表或同目录 ini）、配对码输入框、连接按钮、状态行。
- 连接成功后窗口按手机宽高比显示画面，letterbox 黑边，鼠标坐标反算归一化坐标，
  点击黑边不发送。
- 左键按下/移动/抬起 -> stroke_start/move/end（短按自然成为 tap）；
  滚轮 -> 在光标处 swipe（向上滚 = 内容上滚方向的 swipe，幅度约 0.25 屏高，200ms）；
  右键 -> global back；中键 -> global home。
- 键盘：Ctrl+V 把电脑剪贴板文本作为 text 发送；普通字符累积，Enter 发送累积文本
  （无累积时发 key enter）；Backspace 有累积先删累积，否则发 key backspace。
  快捷键：F11 全屏切换，Esc 退出全屏，Ctrl+1/2/3 切 eco/balanced/smooth，
  Ctrl+B 返回，Ctrl+H 主页，Ctrl+R 最近任务。
- 解码：MF H.264 MFT，输入 Annex B，输出 NV12；D3D11 双纹理（R8 + R8G8）
  像素着色器 YUV->RGB（BT.601 limited range），vsync 呈现，不排队：
  解码输出只保留最新一帧，旧帧直接丢弃。
- 标题栏显示：设备名、分辨率、fps、码率、往返延迟（PING 每秒一次）。
- 断线弹窗提示并回到连接界面。命令行参数 lanmirror.exe <ip> <code> 可直连。
- 游戏模式（v0.2）：F9 开关，标题栏显示 [游戏模式]。开启后键鼠映射为多点触控：
  WASD = 虚拟摇杆（id 1，中心与半径可配，按住方向拖拽、松开回中抬起，
  斜向组合）；映射键（默认示例 Space/J/K/L/U/I，按 F10 自定义，最多 8 个 id 2..9）
  按下 = 在配置坐标 stroke_start、松开 = stroke_end（每键独立 id）；
  鼠标左键拖拽 = id 0 视角滑动（与摇杆并行）；
  游戏模式下右键/中键/滚轮/字符输入停用（防误触），F9/Esc 退出并抬起所有手指。
  F10 开关可视化按键编辑模式（标题栏显示 [按键编辑]，画面叠加显示标记与摇杆圈）：
  左键点空白新建绑定并等待按键（支持字母/数字/符号/Space/Shift/Ctrl/Alt/XButton1/2，
  W/A/S/D/F9/F10/F11/Esc 保留不可绑）、点标记改绑或拖拽移动、右键删除、
  拖拽摇杆中心、滚轮调摇杆半径，所有变更立即写入同目录 lanmirror-keys.ini 并即时生效。

## Android 界面

- 单 Activity 程序化 UI（无布局 XML）：状态、IP、配对码（大字）、
  「开启无障碍」按钮（跳系统设置）、无障碍状态提示、
  「开始投屏 / 停止」按钮、档位单选（eco/balanced/smooth，中文标签）、
  简短使用说明。深色背景，字够大。
- 无障碍服务配置：canPerformGestures=true，canRetrieveWindowContent=true，
  监听窗口状态变化即可（不要全量事件，省电）。

## 构建

- android/build-apk.sh：无 Gradle。javac（-source 17）-> d8 -> aapt2 compile/link
  -> zipalign -> apksigner（debug keystore 自动生成于 dist/，不入库）。
  工具链路径由环境变量 ANDROID_SDK_ROOT / JAVA_HOME 注入，脚本自行探测
  ~/workspace/lan-mirror/tools/ 下的本地工具链。
- windows/build-windows.sh：x86_64-w64-mingw32-g++ -O2 -std=c++17 -static，
  链接 ws2_32 mfplat mf mfuuid d3d11 dxgi user32 gdi32 ole32 uuid。
  产物 dist/lanmirror.exe。

## 非目标

二维码配对、Shizuku 增强、文件传输、剪贴板自动同步、公网连接、iOS。
（音频、mDNS 自动发现、多点触控已在 v0.2/v0.3 实现。）

## 体积预算（LMF 2026-12-17）

高质量优先，体积不再是首要指标，全部产物合计不超过 500 MB 即可（LMF 2026-12-17）。
当前 v0.3：exe 约 1.09 MiB，APK 约 37 KiB。
