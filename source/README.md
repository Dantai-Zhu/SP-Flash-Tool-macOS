# source/

SP Flash Tool V5.2404 的 macOS（arm64 + Qt 6）移植源码。完整介绍、环境要求与构建步骤见
仓库根目录的 [README.md](../README.md)。

- `SPFlashToolAPCore.pro` — qmake 工程（`TARGET = flash_tool`）
- `CoreCompat/` — FlashToolLib C API 的 macOS 兼容实现（`CoreCompat.cpp`、`ScatterParser.cpp`、
  `DaLoader.cpp`、`SlaCrypto.cpp`）
- `Host/Mac/` — macOS 宿主层：`UsbTransport.mm`（IOUSBHost）、`BromProtocol.cpp`（BROM/DA/XFlash 协议）、
  `DeviceConn.cpp`、`RuntimeMemory.cpp`
- `compat/Qt5Compat.h` — Qt5 → Qt6 兼容头
- `UI/` — 界面源码、`.ui` 表单、图标、翻译、帮助 HTML
- `BootRom/` — FlashTool C API 头文件与协议常量（`flashtool_api.h` 等）
- 其他目录 — 命令、设置、参数、解析器、日志等界面侧代码

原上游（v5.1720）的 README 已并入根目录 README 的构建说明；更早的 Qt4/上游 README 不再保留。
