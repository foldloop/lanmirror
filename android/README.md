# LanMirror Android

原生 Java Android 客户端模块，包名 `com.lmf.lanmirror`，不使用 AndroidX 或 Gradle。`src/com/lmf/lanmirror` 包含程序化界面、MediaProjection 前台服务、无障碍控制和协议 v1 帧读写；`res` 保存无障碍服务配置及应用文字资源。

## 构建

运行 `./android/build-apk.sh`。脚本读取 `ANDROID_SDK_ROOT`（默认仓库内 `tools/android-sdk`，缺失时尝试 `~/workspace/lan-mirror/tools/android-sdk`）以及 `JAVA_HOME`，使用 Android 35 平台和 build-tools。可通过 `ANDROID_PLATFORM` 或 `ANDROID_BUILD_TOOLS` 覆盖版本/目录。APK 输出到 `dist/lanmirror.apk`，首次构建会在 `dist/debug.keystore` 生成调试签名密钥。

## 权限与使用

安装后允许通知权限（Android 13+），并通过「开启无障碍」进入系统设置，启用 LanMirror 无障碍服务。点击「开始投屏」并确认系统录屏授权；手机界面显示局域网 IPv4 地址和本次配对码。电脑使用该地址的 TCP 27183 端口以及配对码连接。停止按钮或常驻通知的「停止」动作会关闭会话并释放投影与编码资源。

无障碍权限用于分发手势、执行返回/主页等系统动作，以及将接收文本粘贴到当前输入焦点。局域网传输使用协议 v1 定义的单连接 TCP 帧格式。编码档位为 eco（960 长边、30 fps、2.5 Mbps）、balanced（1280、30 fps、4 Mbps）和 smooth（1920、60 fps、10 Mbps）。

## 已知限制

- Android 厂商编码器对低延迟、VBR、帧率和尺寸的实际支持不同；不支持的参数可能导致启动失败。
- 无障碍文本和按键操作受目标应用、焦点节点及输入法行为限制；backspace/enter 是尽力实现。
- Wi-Fi 地址选择取第一个非回环 IPv4 地址；多网卡设备上需确认它属于电脑可访问的局域网。
- 每次服务启动使用新配对码；只接纳一个电脑客户端。无音频、自动发现或公网连接。
