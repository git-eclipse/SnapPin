# SnapPin

> Lightweight native C++20 Windows screenshot, pinning, annotation, beautification, scrolling capture, GIF/MP4 recorder, and offline OCR tool — single portable executable (~883 KB), zero external runtime dependencies.

[![Build Windows x64](https://github.com/git-eclipse/SnapPin/actions/workflows/build.yml/badge.svg)](https://github.com/git-eclipse/SnapPin/actions/workflows/build.yml)
![Platform](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-0078D6)
![Language](https://img.shields.io/badge/C%2B%2B-20-00599C)
![Dependencies](https://img.shields.io/badge/Runtime%20Deps-Zero-brightgreen)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

**SnapPin** 是一款轻量、常驻系统托盘的 Windows 原生截图效率工具。使用纯 **C++20 + Win32 + Direct2D 1.1** 构建，Release 单文件仅 **~883 KB**（0.86 MB），空闲常驻内存约 **16 MB**，不依赖 Qt、Electron、FFmpeg 或 VC++ 运行库，双击即用。

---

## 核心特性与功能演示

### 1. 智能截图与全套矢量标注（GIF 演示）

自动识别窗口与 UI 元素边界并支持吸附；内置矩形、椭圆、箭头、直线、画笔、荧光笔、序号、文字、马赛克、模糊、橡皮擦。**所有标注在添加后均支持直接点击拖动调整位置**，文字标注支持双击重新编辑。

![智能截图与全套矢量标注演示](docs/assets/demo-annotate.gif)

### 2. 纯圆角导出与底图美化

纯圆角裁剪（`R`）与底图美化卡片（`Shift+Q`）为两个**独立开关**，可单独开启或叠加组合；支持导出四角 `alpha=0` 抗锯齿透明背景 PNG，方便直接粘贴进 Obsidian、Notion 等文档编辑器。

![纯圆角裁剪与底图美化对比](docs/assets/demo-rounded-beautify.png)

### 3. 桌面多形态贴图与二次标注

支持图片、文本便签与文件卡片置顶贴图；支持滚轮缩放、透明度调节、旋转/翻转、鼠标穿透，按 `Space` 可在贴图上原地打开二次标注工具栏。

![桌面多形态贴图与贴图内二次标注](docs/assets/demo-pin.png)

### 4. 区域录屏：3 秒倒计时 + GIF / MP4（GIF 演示）

框选区域后在框内居中显示 `3 → 2 → 1` 倒计时并开始录制；内置原生 GIF89a 与 H.264 MP4 编码，支持帧率切换与光标录制开关；录制完成后弹出中文导出条，一键**另存为**、**复制文件**（直接粘贴到聊天/文档工具）或**贴图**。

![区域录屏倒计时与导出演示](docs/assets/demo-record.gif)

### 5. 滚动长截图与离线 OCR / 二维码识别

- **滚动长截图（`Ctrl+Alt+S`）**：支持自动滚动拼接与手动滚动实时预览，内置回滚去重逻辑，完成后自动复制并弹出预览。
- **离线 OCR 与二维码识别（`Ctrl+Alt+O`）**：调用 Windows 原生 `Windows.Media.Ocr` 进行本地离线文字识别，并内置二维码解码能力，全程无需联网。

![滚动长截图与离线 OCR 二维码识别](docs/assets/demo-scroll-ocr.png)

### 轻量常驻与高 DPI 适配

启动后静默驻留系统托盘，支持单实例保护、开机自启与全中文界面；全局快捷键与系统或其他软件冲突时（如 `Alt+A` 被占用），自动启用低级键盘钩子兼容接管。

---

## 技术栈（零外部运行库依赖）

| 模块 | 实现方案 |
| :--- | :--- |
| UI 与窗口 | Win32 API + PerMonitorV2 高 DPI 适配 |
| 渲染与标注 | Direct2D 1.1 + DirectWrite + WIC |
| 元素探测 | Windows UIAutomation |
| 文字识别 | C++/WinRT (`Windows.Media.Ocr`) + 内置二维码解码 |
| 区域录屏 | 原生 GIF89a 编码器 + Media Foundation (`IMFSinkWriter` H.264 MP4) |
| 运行时 | 静态 CRT (`/MT`)，仅依赖 Windows 系统 DLL |

---

## 默认快捷键

### 全局快捷键（可在“设置”中自定义）

| 功能 | 默认快捷键 |
| :--- | :--- |
| 截图 | `Alt+A`（备用 `Ctrl+1`） |
| 贴图（从剪贴板） | `Ctrl+2` |
| 离线 OCR 识别 | `Ctrl+Alt+O` |
| 滚动长截图 | `Ctrl+Alt+S` |
| 区域录屏（GIF / MP4） | `Ctrl+Alt+G` |
| 显示 / 隐藏全部贴图 | `Alt+Shift+P` |
| 快速保存 | `Alt+Shift+S` |

### 截图与贴图常用操作

| 操作 | 快捷键 |
| :--- | :--- |
| 选择 / 移动标注 | `V`（或直接点击拖动已有标注） |
| 纯圆角开关 | `R` |
| 底图美化开关 | `Shift+Q` |
| 撤销 / 重做 | `Ctrl+Z` / `Ctrl+Y` |
| OCR 识别 | `Shift+C` |
| 贴图 | `Ctrl+T` |
| 另存为 / 快速保存 | `Ctrl+S` / `Ctrl+Shift+S` |
| 复制并完成 / 取消 | `Enter` / `Esc` |
| 取色复制 / 格式切换（HEX / RGB） | `C` / `Shift` |

---

## 快速使用

1. 前往 [Releases](https://github.com/git-eclipse/SnapPin/releases) 下载最新版 `SnapPin.exe`。
2. 双击运行后程序会静默驻留系统托盘（再次双击可打开“设置”窗口）。
3. 按 `Alt+A` 或 `Ctrl+1` 开始截图；右键点击托盘图标可访问全部功能与设置。

> 适用系统：Windows 10 / Windows 11 (x64)。配置文件默认保存在 `%APPDATA%\SnapPin\config.json`。

---

## 源码编译

### 环境要求

- Visual Studio 2022 / Build Tools（MSVC C++20）
- CMake 3.20+
- Ninja
- Windows 10/11 SDK（含 WinRT 与 Media Foundation 头文件）

### 构建步骤

在 **x64 Native Tools Command Prompt for VS** 中执行：

```bat
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

产物位于 `build\SnapPin.exe`。

### 运行测试

```bat
.\build\test_common.exe
.\build\test_annotation.exe
.\build\test_scroll.exe
.\build\test_recorder.exe
.\build\test_ocr.exe
powershell -ExecutionPolicy Bypass -File tests\test_e2e_smoke.ps1
```

---

## 项目结构

```text
SnapPin/
├── include/snappin/        # 公共模块接口头文件
├── src/
│   ├── common/             # 配置、剪贴板、WIC 图像读写、显示器与日志
│   ├── capture/            # 屏幕捕获、窗口/UI 元素探测、截图遮罩与工具栏
│   ├── annotation/         # 矢量标注文档与 Direct2D 渲染
│   ├── pin/                # 贴图窗口管理与卡片渲染
│   ├── recorder/           # 区域录屏、倒计时、GIF89a / MP4 编码器
│   ├── scroll/             # 滚动长截图控制与拼接算法
│   ├── ocr/                # Windows 离线 OCR 与二维码解码
│   └── app/                # 托盘常驻、设置界面、OCR 结果窗与自检入口
├── resources/              # 图标、清单文件与版本资源
├── tests/                  # 单元测试与端到端冒烟脚本
└── CMakeLists.txt          # 构建脚本
```

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
