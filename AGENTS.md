# Repository Guidelines

## Project Structure

This Windows C++20 application captures the desktop and streams H.264 video over UDP. Source files live at the repository root. `DXGIDesktopDuplication.cpp` implements the `send` and `recv` modes and draws the receiver window. `DesktopDuplicator.*` handles DXGI/D3D11 capture, `VideoCodec.*` handles FFmpeg encoding and decoding, and `UdpStreamer.*` handles Winsock packet slicing and reassembly. The `.slnx` and `.vcxproj` define the Visual Studio build. `x64/Debug/` and `x64/Release/` contain local binaries and runtime DLLs. There are no dedicated test or asset directories.

## Build and Run

Use a Visual Studio Developer PowerShell with the MSVC `v145` toolset and Windows SDK installed. The x64 project expects FFmpeg headers at `D:\ffmpeg\include` and import libraries at `D:\ffmpeg\lib`. Set `/p:FFmpegRoot=C:\deps\ffmpeg` to use a different FFmpeg root and place matching x64 FFmpeg DLLs beside the executable or on `PATH`.

```powershell
msbuild .\DXGIDesktopDuplication.slnx /p:Configuration=Debug /p:Platform=x64
```

Use `Configuration=Release` for an optimized build. Start the receiver first, then launch the sender in a second terminal from the repository root.

```powershell
.\x64\Debug\DXGIDesktopDuplication.exe recv
.\x64\Debug\DXGIDesktopDuplication.exe send 127.0.0.1
```

Both modes use UDP port `8888`. The receiver overwrites `dump.h264` in its working directory.

## Coding Style

Use four spaces for indentation and opening braces on the declaration or statement line. Match existing names: `PascalCase` for types and methods, `camelCase` for locals and parameters, and `m_` followed by `PascalCase` for private members. Keep declarations in the matching `.h` file and implementation in `.cpp`. The project has no configured formatter or linter.

## Testing and Pull Requests

There is no automated test suite or coverage target. Smoke-test on an interactive Windows desktop by moving a window and checking that the receiver displays the updates. For transport changes, also try two machines with matching display resolutions and use the receiver’s IPv4 address in the send command.

Use short, imperative commit subjects. In pull requests, describe the behavior change, link relevant issues, and report the build configuration and smoke-test results. Include screenshots for visible changes. Keep generated binaries, IDE state, and capture dumps out of commits.
