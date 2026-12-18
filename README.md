# LanMirror

局域网手机投屏 + 电脑操控手机，目标是两端都低占用。

**直接下载使用（不用编译）**：到 [Releases](https://github.com/foldloop/lanmirror/releases/latest) 下载 `lanmirror.apk`（手机）和 `lanmirror.exe`（电脑）；投电视下载 `lanmirror-tv.apk`（Android TV 接收端，自动发现手机、遥控器方向键移光标 OK 点按反控），照下面「使用」三步走。

- **手机端（Android APK）**：MediaProjection 抓屏，VirtualDisplay 直接喂 MediaCodec 硬件 H.264 编码（零拷贝，不碰 Bitmap）；无障碍服务执行点击、拖拽、滑动、返回/主页、文字粘贴。无需 root、无需 ADB。
- **电脑端（Windows 单文件 exe）**：Win32 + Media Foundation 硬件解码 + D3D11 渲染，只依赖 Windows 系统 DLL，无第三方库。
- **协议**：单条 TCP 连接（手机监听 27183），IP + 6 位配对码连接，三档画质（eco / balanced / smooth）。详见 [SPEC.md](SPEC.md)。

## 使用

1. 手机安装 `lanmirror.apk`，打开后按提示开启无障碍服务，点「开始投屏」，允许录屏。
2. 手机界面会显示局域网 IP 和 6 位配对码（手机与电脑需在同一 Wi-Fi）。
3. 电脑运行 `lanmirror.exe`，在设备列表点你的手机（或输入 IP），首次输入配对码连接，之后自动连接免输码；也可命令行 `lanmirror.exe <ip> <code>`。声音会同步传到电脑播放。
4. 操作：左键点击/拖拽，滚轮滑动，右键返回，中键主页，Ctrl+V 把电脑剪贴板文字粘贴到手机，F11 全屏，Ctrl+1/2/3 切画质档。
5. 游戏模式：连接后按 F9 一键全屏+鼠标锁定，WASD 虚拟摇杆、自定义按键（F10 可视化编辑：点位置按任意键绑定、拖拽挪位、右键删除）、鼠标转视角如电脑 FPS，左键开火，多点触控边走边瞄准。Esc/F9 退出。两端都会自动检测新版本并提示。

## 构建

Android（无 Gradle，javac + d8 + aapt2 + apksigner）：

```bash
JAVA_HOME=<jdk21> bash android/build-apk.sh   # 需要 tools/android-sdk 或 ANDROID_SDK_ROOT
```

Windows（llvm-mingw 交叉编译，或在 Windows 上用 MSVC 适配）：

```bash
PATH=<llvm-mingw>/bin:$PATH bash windows/build-windows.sh
```

产物在 `dist/`。

## 已知限制

- Android 14+ 每次投屏都要用户点一次录屏授权，无法静默自启（系统限制）。
- 银行、密码、DRM 等 `FLAG_SECURE` 页面投出来是黑的（系统限制）。
- 侧载安装后开启无障碍可能遇到「受限设置」，在应用信息里允许即可；用 `adb install` 可避开。
- 配对码连续输错 5 次会自动更换。
- 暂不支持文件传输、iOS。禁止内录的 App 投屏无声（系统限制）。

## 状态

MVP。两端均已实际构建通过（exe 约 956 KB、零警告；APK 签名验证通过），协议经交叉复查对齐。真机延迟与占用（目标：局域网 50–100 ms、手机 CPU 个位数百分比）待实测。
