# SP Flash Tool V5.2404 — macOS 移植源码

SP Flash Tool（Smart Phone Flash Tool）是 MediaTek 平台的刷机工具。本仓库是 **SP Flash Tool V5.2404
的 macOS（Apple Silicon）+ Qt 6 移植源码**：

- 界面源码来自公开的 SP Flash Tool v5.1720 源码（Qt 4，GPLv3，见 [LICENSE](LICENSE)），
  已移植到 Qt 6，并按 5.2404 的实际界面补齐差异；
- 原本闭源的 FlashToolLib 核心由 `source/CoreCompat/` 的 macOS 原生实现替代：
  BROM/DA 握手、DA 下载、XFlash 下载、格式化、回读等协议；
- USB 访问基于 macOS 原生 IOKit / IOUSBHost，不依赖 Wine、虚拟机或 Windows 驱动。

已在 macOS 15.5 arm64、Xcode Command Line Tools、Homebrew Qt 6.11.2 下构建通过；
在 MT6765（H506）真机上验证了 Download Only、Firmware Upgrade、Format、Readback。

## 功能状态

| 功能 | 状态 |
| --- | --- |
| Download Only（含 Android sparse 镜像展开） | ✅ 真机验证（2.48 GB 固件完整写入并可正常开机） |
| Firmware Upgrade | ✅ 真机验证 |
| Format（Auto Format Flash：全盘 / 除 Bootloader） | ✅ 真机验证 |
| Readback（读回分区并保存文件） | ✅ 真机验证 |
| Scatter 解析、下载列表、地址/分区显示 | ✅ |
| 5 个页面与菜单（按 5.2404 UI 对齐） | ✅ |
| NAND / NOR 信息、内存测试 | 🟡 已实现，尚未真机验证 |
| OTP / SLA | 🟡 旧协议已实现，尚未真机验证；5.2404 的 Ex OTP zone 新路径未接入 |

## 目录结构

```
.
├── source/                     # Qt 6 源码（qmake 工程）
│   ├── SPFlashToolAPCore.pro   # qmake 工程文件
│   ├── CoreCompat/             # FlashToolLib C API 的 macOS 兼容实现
│   ├── Host/Mac/               # macOS 宿主层：IOUSBHost 传输、BROM 协议
│   ├── compat/Qt5Compat.h      # Qt5 → Qt6 兼容头
│   ├── UI/                     # 界面、表单、资源、帮助
│   └── ...                     # 其余界面 / 命令 / 设置 / 解析源码
├── scripts/
│   ├── deploy_qt_macos.sh      # macdeployqt 打包为自包含 .app
│   ├── fix_bundle_rpaths.py    # 修复 bundle 内 @rpath，重新 ad-hoc 签名
│   └── check_api_surface.py    # 对照 BootRom/flashtool_api.h 统计 API 覆盖
├── tests/                      # 离线协议/解析自测程序源码 + 样例 scatter
├── LICENSE                     # GPLv3（继承自上游界面源码）
└── README.md
```

## 构建

### 1. 环境准备

- Apple Silicon Mac，macOS 14 及以上（开发验证环境：macOS 15.5 arm64）
- Xcode Command Line Tools：`xcode-select --install`
- Homebrew 的 Qt 6 与 OpenSSL 3（`qt` 公式包含 QtWebEngine、Qt5Compat、QtSvg、QtVirtualKeyboard 等模块）：

```bash
brew install qt openssl@3
```

工程要求 Qt 6（`QT += core gui xml network widgets concurrent core5compat webenginewidgets`），
并链接 Homebrew 的 `/opt/homebrew/opt/openssl@3` 的 `libcrypto`。

### 2. 编译

在仓库根目录执行：

```bash
cd source
qmake6 SPFlashToolAPCore.pro -spec macx-clang CONFIG+=release
make -j"$(sysctl -n hw.ncpu)"
```

> `qmake6` 不在 PATH 时：`export PATH="/opt/homebrew/opt/qt/bin:$PATH"`，
> 或直接用 `/opt/homebrew/opt/qt/bin/qmake`。

产物为 `source/flash_tool.app`（可执行文件 `flash_tool.app/Contents/MacOS/flash_tool`）。
如 qmake 生成的 Info.plist 缺少标识，可补齐：

```bash
/usr/libexec/PlistBuddy \
  -c "Set :CFBundleIdentifier com.mediatek.spflashtool.mac" \
  -c "Add :CFBundleShortVersionString string 5.2404" \
  -c "Add :CFBundleVersion string 5.2404" \
  flash_tool.app/Contents/Info.plist
```

### 3. 准备运行时数据文件（必须）

本仓库**只包含源码**，不包含 MediaTek 的 DA 镜像、配置文件和帮助编译产物。
编译出的 `.app` 的 `Contents/MacOS` 下没有数据文件，需要从你自己的 SP Flash Tool 5.2404
Windows 发行包（或 v5.1720 源码包的 `Lib/` 目录）中拷入 `flash_tool.app/Contents/MacOS/`：

- 配置 / 描述文件：`platform.xml`、`storage_setting.xml`、`usb_setting.xml`、`download_scene.ini`、
  `option.ini`、`registry.ini`、`key.ini`、`CustPT.ini`、`BromAdapterTool.ini`、`console_mode.xsd`、
  `dl_without_scatter.xml`、`rb_without_scatter.xml`、`readback_ui_bak.xsd`
- DA 镜像：`MTK_AllInOne_DA.bin`、`DA_PL.bin`、`DA_PL_CRYPTO20.bin`、`DA_SWSEC.bin`、`DA_SWSEC_CRYPTO20.bin`
- 帮助（可选）：`flashtool.qch`、`flashtool.qhc`

没有这些文件时程序仍能启动，但无法载入 scatter 或连接设备。
请勿把这些闭源数据 / 固件提交到仓库。

### 4. 打包为自包含 .app（可选）

```bash
cd ..                      # 回到仓库根目录
./scripts/deploy_qt_macos.sh source/flash_tool.app
```

脚本调用 `macdeployqt` 把 Homebrew Qt（含 QtWebEngine 资源）放进 `.app`，再用
`fix_bundle_rpaths.py` 把 `@executable_path/../Frameworks/...` 依赖改为 `@rpath/...`、
为 bundle 内 Mach-O 添加 `@loader_path` rpath 并重新 ad-hoc 签名。
非默认 Qt 安装位置可用 `QT_PREFIX=/path/to/qt ./scripts/deploy_qt_macos.sh …` 覆盖。

### 5. 运行

```bash
open source/flash_tool.app
```

首次启动是干净的默认状态：在 **Download** 页用 Scatter-loading File 的 `choose` 选择 scatter 文件。
样例见 `tests/sample-scatter/MT6768_test_scatter.txt`（内置的 1 KB 假数据文件，仅用于解析测试）。

## 开发与自测

`tests/` 下是开发期写的离线检查程序（源码形式，仓库不带预编译产物）：

- `tests/parser_check.cpp`：scatter 解析自测。编译并运行：

```bash
clang++ -std=c++17 -I source tests/parser_check.cpp source/CoreCompat/ScatterParser.cpp -o parser_check
./parser_check tests/sample-scatter/MT6768_test_scatter.txt
```

期望首行：`ret=0 roms=6 version='V1.1.1' platform='MT6768' storage='EMMC' head.name='MTK_PLATFORM_CFG' block=0x20000`。

- `tests/brom_protocol_check.cpp`：用 `FakeIo` 模拟传输的 BROM / XFlash 协议单测（不需要真机）。
- `tests/autoformat_check.cpp`、`tests/partition_info_check.cpp`、`tests/emi_extract_check.cpp`：
  EMMC 自动格式化 / 分区 / scatter 的离线单测。
- `tests/verify_sla.py`：SLA 签名的数学自检。
- 其余 `*_check.cpp` / `*_probe.cpp` 是各模块的离线验证程序；每个都是带 `main()` 的单文件，
  可按其 `#include` 与对应模块的 `.cpp` 一起用 clang++ 编译。

`scripts/check_api_surface.py` 会静态对照 `source/BootRom/flashtool_api.h` 与
`source/CoreCompat/CoreCompat.cpp`，统计 FlashTool C API 的覆盖情况。
它需要 `docs/api_surface_audit.txt`（审计快照没有随源码提交，可按脚本注释的说明生成后再运行）。

## 实现要点

- **CoreCompat**（`source/CoreCompat/`）：实现 `BootRom/flashtool_api.h` 里的 FlashTool C API，
  包括 `FlashTool_Connect` / `FlashTool_Download` / `FlashTool_Format` / `FlashTool_Readback` 等；
  内含 BROM 握手、DA loader 解析、SLA 挑战签名（`SlaCrypto.cpp`）以及 scatter 解析（`ScatterParser.cpp`）。
- **Host/Mac**（`source/Host/Mac/`）：`UsbTransport.mm` 是 IOKit / IOUSBHost 的控制与批量传输、
  设备枚举；`BromProtocol.cpp` 实现 BROM / DA / XFlash 命令协议（约 2500 行）。
- **UI**：5.1720 界面源码移植到 Qt 6（`QWebView` → `QWebEngineView` 等），
  `compat/Qt5Compat.h` 提供 Qt5 → Qt6 的兼容定义；界面文字 / 布局按 5.2404 对照补齐。
- **格式化 / PGPT 修复**：`FlashTool_Format` 前保存 PGPT 快照；格式化后若 PGPT 无效，
  根据 SGPT 重建主 GPT（`ex_build_primary_gpt_from_sgpt`），并在 preformat 时恢复。
- **下载进度**：每个分区单独从 0 到 100% 计数（`download_flash_progress` 以当前镜像为分母），
  `slot_DownloadFlashInit` 首次启动计时器。

## 已知限制 / 待完善

- 仅 arm64 验证；ad-hoc 签名，未公证。Intel 与更新版本的 macOS 未验证。
- NAND / NOR 查询、内存测试、部分 OTP / SLA 路径没有真机验证。
- 5.2404 Ex 库的 OTP zone 新协议（XFlash 0x01000C / 0x01000D）尚未接入。
- `FlashTool_*` API 兼容面已按头文件补齐，但个别旧接口只是兼容包装。
- 逆向对照用的 Windows 二进制、Ghidra 工程、USB 抓包、日志和真机固件均不在仓库内。

## 许可与致谢

- `source/` 界面源码基于 SP Flash Tool v5.1720 的公开 Qt 源码（GPLv3，见 [LICENSE](LICENSE)）。
- 新增的 macOS 移植代码同样以 GPLv3 发布。
- SP Flash Tool、MediaTek 及相关商标归其权利人所有；本项目与 MediaTek 无关，仅供学习研究。
  刷机有风险，操作前请先备份。
