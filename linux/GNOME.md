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
