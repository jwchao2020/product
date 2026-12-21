# 共产 · Ubuntu 22.04 GNOME

同一个 amd64 安装包兼容 GNOME Wayland 与 Xorg。为支持原地升级，沿用 Debian 包名 `tailremote-x11` 和命令 `tailremote`。请从已登录的桌面会话运行，使用兼容 NVENC 或 VA-API 的硬件编码器。

## 使用

```bash
sudo apt install ./Gongchan-2.1.0-ubuntu22.04-amd64.deb
/usr/bin/tailremote --version
/usr/bin/tailremote up --direct --web-dir /usr/share/tailremote/web
```

在可信局域网内打开终端显示的 Viewer URL。直连模式在所有 IPv4 接口监听，网页使用 HTTP。链接含控制凭证，请勿分享或将端口映射到公网。按 Ctrl+C 停止共享。

跨网络时，让两台设备加入同一 Tailscale 网络。在主机上启用 MagicDNS 和 HTTPS 并允许使用 Tailscale Serve 后，停止直连模式，运行以下命令。

```bash
/usr/bin/tailremote up --web-dir /usr/share/tailremote/web
```

使用实际显示的 https://主机名.网络名.ts.net:7443 地址。若只显示 127.0.0.1，请检查登录、Serve 权限和网络访问规则。将访问权限限制为可信设备。详见 [Tailscale Serve](https://tailscale.com/kb/1312/serve)。

## 实现与范围

GNOME 42 使用 Mutter DisplayConfig 获取显示器，关联 [ScreenCast](https://raw.githubusercontent.com/GNOME/mutter/42.9/data/dbus-interfaces/org.gnome.Mutter.ScreenCast.xml) 和 [RemoteDesktop](https://raw.githubusercontent.com/GNOME/mutter/42.9/data/dbus-interfaces/org.gnome.Mutter.RemoteDesktop.xml) 会话，使用 PipeWire 共享内存传输画面。输入绑定到对应的显示器流。仅当 WebRTC 已连接才创建远控会话。登录桌面用户必须有权调用这些会话接口。不要作为 root 运行。

测试环境为 Ubuntu 22.04、GNOME Shell 42.9、关闭 Xwayland 的独立 Mutter 会话、1280×720 虚拟显示器、Chromium。浏览器检查视频变色，GTK 窗口检查左右键坐标、滚轮、Shift+A、按键释放和数字输入，断开后重复一次。没有验证物理 Wayland 显示器、分数缩放、多显示器、锁屏、中文输入法或手机跨网操作。GNOME 后端当前不提供剪贴板同步和虚拟屏幕管理，光标嵌入选项在建流时读取。Xorg 说明见 [X11.md](X11.md)。

## 构建与复测

在 [X11 构建依赖](X11.md) 基础上安装 libglib2.0-dev、libpipewire-0.3-dev、libspa-0.2-dev、dpkg-dev 和 desktop-file-utils。

```bash
cmake -S linux -B linux/build -DCMAKE_BUILD_TYPE=Release -DCMAKE_SKIP_RPATH=ON -DTAILREMOTE_VERSION=2.1.0+ubuntu.1
cmake --build linux/build -j4
ctest --test-dir linux/build --output-on-failure
linux/tests/gnome_integration.sh
linux/packaging/ubuntu-deb.sh
```

集成测试需要 gnome-shell、pipewire、pipewire-media-session、dbus-run-session、Python 3 GI、GTK 3、python3-gi-cairo、Node 20+、Playwright 和 Chromium。可用 CHROMIUM 指定浏览器路径。测试使用临时 HOME 和独立 D-Bus，不接管现有桌面。

本地调试时，以下命令会把已跟踪的网页文件连同尚未提交的修改打入独立的 `local.3` 安装包，保留之前的安装包。安装 `xvfb`、`xauth` 和 `xclip` 后再配置 CMake，CTest 会在独立的虚拟屏幕上验证 X11 调帧、断开恢复、节能、共享内存回退、显示器热插拔和剪贴板读写。

```bash
cmake -S linux -B linux/build -DCMAKE_BUILD_TYPE=Release -DCMAKE_SKIP_RPATH=ON -DTAILREMOTE_VERSION=2.1.0+ubuntu.1.local.3
cmake --build linux/build -j4
ctest --test-dir linux/build --output-on-failure
linux/packaging/ubuntu-deb.sh linux/build --local
```

### Xorg 采集

编译时安装 `libxdamage-dev` 和 `libxcb-shm0-dev` 即可启用两项优化。连接后查看主机终端的 `[x11] capture=MIT-SHM updates=XDamage` 日志，确认实际使用的采集路径。GNOME Wayland 仍使用 PipeWire。

- 画面静止时，XDamage 让采集线程等待画面变化，停顿后约 100 毫秒补一帧，之后每 500 毫秒刷新一次。收到画面变化、光标变化或关键帧请求时可提前唤醒。开启光标叠加时仍会查询指针的位置和形状。
- 某些 GPU 窗口可能不发送变化通知。程序会对已读取的画面抽样，检测到未通知的变化后暂时恢复高速采集。小范围变化可能未命中采样点，需等下一次定期刷新。如果仿真窗口明显卡顿，可在启动命令前加 `TAILREMOTE_X11_DAMAGE=0`，始终按配置帧率采集。
- MIT-SHM 1.2 在本地 X 服务器和采集线程之间复用共享缓冲区。共享内存不可用时，程序会改用普通 XCB 读取。可用 `TAILREMOTE_X11_SHM=0` 单独关闭共享内存。两项开关互相独立。

## 自动画质

Linux 主机默认用 WebRTC 反馈的目标码率调整编码分辨率和采集帧率。在网页工具栏选择“画质”里的“自动”，展开“高级与诊断”，可在 Host Encoder 一栏查看当前编码分辨率和帧率上限。静态桌面传输的数据量很少，程序不会据此判断网络拥塞。目标码率连续低于阈值约 1.5 秒才降档。升档需要比上一档的最低码率多出 20% 的余量，并连续保持约 5 秒，每次只升一档。

| 目标码率 | 横屏编码上限 | 帧率上限 |
| --- | --- | --- |
| ≥ 14 Mbps | 原始分辨率 | 120 fps |
| 6 至不足 14 Mbps | 2560 × 1440 | 60 fps |
| 3.5 至不足 6 Mbps | 1920 × 1080 | 30 fps |
| 1.5 至不足 3.5 Mbps | 1280 × 720 | 30 fps |
| < 1.5 Mbps | 960 × 540 | 20 fps |

这些是降档时的上限。竖屏会对调长短边，保持宽高比，同时遵守客户端协商的分辨率、解码能力和帧率限制。省流模式上限为 3 Mbps 和 30 fps。会话统计中 `requestedFps` 是浏览器请求值，`captureFps` 是当前采集上限，`qualityLevel` 从 0 到 4 依次对应上表。可在启动主机时设置 `TAILREMOTE_AUTO_QUALITY=0`，只让 WebRTC 调码率。

## Xorg 显示器和剪贴板

- 拔掉所选屏幕后，会话暂停发送画面，释放按键和拖拽状态，每 250 毫秒查找一次同名 RandR 显示器。接回、移动或变更分辨率会重新核对采集区域和输入坐标，并发送关键帧。若发起连接时原屏已断开，网页会等待原屏，也可以手动选择其他屏幕。识别依据是 RandR 名称，同一接口换接不同的物理屏幕可能沿用原名。
- 本机复制后，在远端画面按 `Ctrl+V`。远端复制或剪切后，点击提示中的“取回远端剪贴板”，也可以点击工具栏的“剪贴板”。终端的 `Ctrl+C` 同样可能是中断命令，因此只有点击取回时才读取远端内容。浏览器不允许直接访问剪贴板时，可在弹出的文本框中手动操作。
- 安装包依赖 `xclip`。它只处理用户主动操作的 `CLIPBOARD`，不监听选中文本或后台轮询。支持 UTF-8 多行文本，含纯文本的富文本按纯文本发送。远端取回仅支持文本，空内容或读取失败不会清空本机剪贴板。主机读取限 16 MiB，网页提交的整个 JSON 请求限 4 MiB。若用源码运行，可用 `tailremote` 的状态输出检查是否缺少 `xclip`。
