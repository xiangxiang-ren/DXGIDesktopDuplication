# 桌面互联 · DXGI Desktop Duplication

一款面向 Windows x64 的局域网远程桌面工具，侧重低延迟与桌面文字清晰度。发送端通过 DXGI Desktop Duplication 捕获桌面，接收端输入发送端 IPv4 地址后即可连接。欢迎提交 Issue 分享实测数据，也欢迎用 PR 优化采集、编码、传输和渲染。

## 下载和使用

1. 从 [Releases](https://github.com/xiangxiang-ren/DXGIDesktopDuplication/releases/latest) 下载 Windows x64 程序压缩包并解压。
2. 安装 [Visual C++ x64 运行库](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)。另行下载下方列出的 FFmpeg Windows x64 共享构建，将其 `bin` 目录下的全部 DLL 复制到程序旁边。
3. 在发送端点击「开始共享」，在接收端输入发送端显示的 IPv4 地址并连接。连接使用端口 8888，视频走 UDP。需要键鼠控制时，由发送端手动开启「允许远程键鼠」。
4. 将鼠标移到接收窗口上方中央，或按 F10，打开工具栏调整分辨率、目标帧率、压缩档位和显示模式。可以在工具栏切换统计浮层。
5. 点 × 隐藏到系统托盘，双击托盘图标恢复，右键「退出」结束进程。开启「开机自启动」后，Windows 登录时可恢复上次的发送端共享。接收端地址不会保存。

连接没有内置身份验证或传输加密。请在可信局域网内使用，避免将共享端口转发到公网。

## 显示模式

| 模式 | 适用场景 |
| --- | --- |
| 彩色 · 自动 | 小范围更新使用无损变化块，大范围更新可切换到 H.264 |
| 彩色 · 无损 | 办公、代码和小字，保留变化区域的像素 |
| 彩色 · H.264 压缩 | 视频、滚动和大面积变化，可调 H.264 目标码率 |
| 黑白 · 自动 | 发送端转灰度，按变化情况使用灰度块或 H.264 |

H.264 编码尝试 AMD AMF、Intel QSV，失败时可回退到 CPU 上的 libx264。解码可尝试 Intel QSV，并支持软件解码。实际帧率随桌面更新、显示刷新率和设备性能变化。统计浮层展示处理链路的估计延迟，点击到屏幕实际变化的时间需要另行测量。

## 从源码构建

使用 Visual Studio 2026 的「使用 C++ 的桌面开发」工作负载、MSVC v145 和 Windows SDK。准备 Windows x64 共享版 FFmpeg 开发包，确保 `include` 和 `lib` 与运行时 DLL 来自同一构建。

本版构建使用 FFmpeg 快照 `N-129609-g8538c65284`。可在 [FFmpeg-Builds 下载该快照的 Windows x64 共享构建](https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/autobuild-2026-12-06-12-40/ffmpeg-N-129609-g8538c65284-win64-gpl-shared.zip)；[FFmpeg 源码提交](https://github.com/FFmpeg/FFmpeg/commit/8538c65284488a4d6fb16e1a2f1624269b98e7bc) 可用于定位 API 版本。使用其他 FFmpeg 主版本时，请重新编译并使用对应 DLL。

在 Visual Studio Developer PowerShell 中运行：

```powershell
msbuild .\DXGIDesktopDuplication.slnx /p:Configuration=Release /p:Platform=x64 /p:FFmpegRoot=C:\deps\ffmpeg
```

构建产物位于 `x64/Release/`。将对应的 FFmpeg DLL 放在程序旁边，再启动程序。省略 `FFmpegRoot` 时，项目默认查找 `D:\ffmpeg`。

## 参与优化

详见[贡献指南](CONTRIBUTING.md)。特别欢迎 GPU 上的色彩转换与缩放、Wi-Fi 丢包后的画面恢复、Intel/AMD 跨设备测试，以及可复现的延迟基准。

项目源码采用 [GPL-3.0](LICENSE)。Release 压缩包包含本项目程序，FFmpeg 共享库由上游单独提供。
