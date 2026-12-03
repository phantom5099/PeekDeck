# PeekDeck

**简体中文** | [English](./README_EN.md)

![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C?logo=cplusplus&logoColor=white)
![Platform](https://img.shields.io/badge/Platform-Windows%2011%20(22H2--25H2)-0078D4?logo=windows11&logoColor=white)
![Graphics](https://img.shields.io/badge/Render-D3D11%20%7C%20Direct2D%20%7C%20DirectComposition-5C2D91)
![Build](https://img.shields.io/badge/Build-CMake%20%2B%20Ninja%20%2B%20MSVC-2088FF)
![Zero Bloat](https://img.shields.io/badge/WebView-Zero-success)

**PeekDeck** 是一款使用纯现代 **C++23 + Win32 + Direct3D 11 / Direct2D / DirectComposition / Windows.UI.Composition** 从零构建的轻量级 Windows 11 交互式桌面壳层。

它在彻底摒弃 WebView / Electron 内存开销的前提下，将 **桌面 `2×2` 大文件夹收纳（FolderDeck）**、**Tahoe Liquid Glass 智能避让底部栏（含原生级多窗口缩略图与 DWM Aero Peek 实时透视）** 以及 **2D 工作流窗口总览丝带（Window Ribbon）** 融合进同一套硬件加速合成管线中，空闲状态保持 `0% CPU` 内核阻塞唤醒，并具备四重故障安全机制以保证系统原生桌面与任务栏随时无损恢复。

---

## 核心特性

### 1. 空间网格桌面与 `2×2` 大文件夹收纳（FolderDeck）
- **双桌面自动聚合**：自动扫描个人桌面与公共桌面目录，支持 `1×1` 独立图标与 `2×2` 毛玻璃收纳盒自由混排拖拽，通过 `DesktopWatcher` 实时响应桌面文件增删改。
- **直觉化拖拽编排**：
  - 将一个独立图标拖到另一个独立图标上，自动合并创建新的 `2×2` 收纳盒；
  - 点击 `2×2` 收纳盒以弹簧物理动效（`Spring1D`）展开居中毛玻璃大卡片，将内部图标拖出卡片外松手即可放回桌面网格；
  - 原生实现 OLE `IDropTarget`，支持从资源管理器或浏览器直接拖入外部文件到桌面或指定收纳盒。
- **原位中文重命名与快捷管理**：选中收纳盒按 `F2` 或右键点击「改名」即可原位唤起支持中文输入法的深色编辑框；右键支持一键「解散」回桌面。

### 2. Tahoe Liquid Glass 智能底部栏与多窗口实时预览
- **纯净运行栏 + 固定槽位记忆**：主底栏仅展示当前运行的应用程序与右侧 **「常用应用」** 四宫格开关入口；运行应用槽位全程固定不随焦点跳动，兼顾肌肉记忆与清晰状态指示。
- **Windows 11 原生级多窗口缩略图 + Aero Peek 全屏透视**：
  - 同一应用打开多个窗口时，单预览宿主挂载多路 GPU `DwmThumbnail`，按各窗口真实宽高比等高自适应并排布局（窗口过多自动压缩防越界）；
  - 每张子卡片独立渲染应用图标、实时标题与悬停关闭按钮（`×` / 中键关闭单个窗口时剩余卡片原地收缩重排）；
  - 鼠标移入任意缩略图子卡片自动触发底层 DWM 实时透视预览（即使目标窗口处于最小化或被遮挡状态也能原位高清透视，相邻卡片 `0ms` 无缝切换，移出瞬间恢复）；
  - 单窗口应用左键点击「激活 / 最小化」，多窗口应用左键点击展开并排缩略图选择器（再次点击图标或按 `Esc` 收起）。
- **智能退避（Smart Auto-Dodge）**：
  - 前台窗口最大化时自动隐藏释放 100% 屏幕高度，鼠标轻触底边经 `160ms` 防误触驻留后平滑唤出；
  - **全屏游戏 / 无边框全屏 / 全屏视频严格静默**：自动识别全屏独占与演示模式，绝不在游戏底边误弹出；
  - **输入法候选窗零遮挡**：跨 Win32 Z 序层实时检测搜狗拼音、微软拼音、微信输入法、小狼毫等底部候选词框，打字时底栏自动退避且不抢占 `HWND_TOPMOST` 层级。

### 3. 右下角五区系统状态胶囊（5-Zone Status Capsule）
| 分区 | 左键交互 | 右键 / 滚轮交互 |
| :--- | :--- | :--- |
| **1. 模式圆点** | 一键显示桌面 / 恢复原窗口层级 | — |
| **2. 托盘溢出 `^`** | 唤起 Windows 11 原生托盘溢出面板（保留原生图标与右键菜单） | 打开 Liquid Glass 后台驻留应用管理面板（唤醒、定位目录、加入常用应用、关闭或彻底退出进程） |
| **3. 时钟与日期** | 展开交互式月历 + 实时秒表 + 通知中心入口（`Win+N`） | — |
| **4. 状态聚合区** | 唤起 Windows 11 原生快捷设置（`Win+A`） | **滚轮**：直接调节系统主音量；**右键**：展开 Liquid Glass 控制中心（Wi-Fi/蓝牙/电量/CPU-内存磁贴、媒体播放控制、音量与显示器 DDC/CI 亮度滑块） |
| **5. 电源菜单 `⏻`** | 展开 Tahoe 风格系统与电源菜单（运行时间、系统设置、任务管理器、终端、切换原生桌面、睡眠、二次点击确认重启/关机、锁屏） | 唤起系统 `Win+X` 高级用户菜单 |

### 4. 2D 工作流窗口丝带与 GPU 毛玻璃右键菜单
- **横向窗口总览丝带（Window Ribbon Overview）**：通过 `Alt + ~` 或 `Ctrl + Alt + Tab` 随时唤出，支持多工作流标签页管理、实时 DWM 窗口缩略图、即时键入搜索过滤与键盘方向键导航。
- **Nilesoft 风格毛玻璃右键菜单（Frosted Context Menu）**：配备顶部快捷图标栏（剪切 / 复制 / 复制路径 / 删除至回收站 / 属性）、与「常用应用」大文件夹双向联动的收藏开关，以及一键展开系统原生 Shell 上下文菜单兜底。

### 5. 四重故障安全守护（Fail-Safe System Restoration）
PeekDeck 对系统桌面图标（`SHELLDLL_DefView`）、任务栏工作区（`Shell_TrayWnd` + `SPI_SETWORKAREA`）及 DWM 透视状态均实现了 **正常退出、`Ctrl+Alt+D` 切换、`std::atexit` 与顶层 SEH `UnhandledExceptionFilter`（含磁盘 `taskbar_autohide.bak` 状态备份与 `crash.dmp` 转储）** 四重自动恢复保护，即使进程被强制结束也不会遗留隐藏图标或异常工作区。

---

## 快捷键与操作速查

| 快捷键 / 操作 | 功能说明 |
| :--- | :--- |
| `Ctrl + Alt + D` | 无损切换 **PeekDeck 桌面** 与 **Windows 原生桌面**（同步恢复原生桌面图标与原生任务栏） |
| `Alt + ~` / `Ctrl + Alt + Tab` | 打开 / 关闭 **2D 工作流窗口总览丝带** |
| `F2` | 原位重命名当前选中的桌面 `2×2` 大文件夹（`Enter` 确认，`Esc` 取消） |
| `F12` | 显示 / 隐藏实时渲染性能与内存遥测 HUD |
| **底栏图标 · 鼠标中键** | 优雅关闭对应应用的当前窗口（预览卡片上中键关闭指定子窗口） |
| **状态胶囊 · 鼠标滚轮** | 在 Wi-Fi / 音量 / 电量区域滚动直接调节系统主音量 |
| **系统托盘图标** | 左键单击切换桌面模式；右键打开模块开关、重新扫描桌面与退出菜单 |

---

## 工程架构

项目在 `CMakeLists.txt` 中采用严格的 **五层单向依赖架构**，底层核心逻辑完全剥离操作系统头文件以便高速确定性单元测试：

```mermaid
flowchart TD
    L5["Layer 5 · peek_app<br/>单实例守护 · 零 CPU 空闲消息循环 · SEH 故障安全恢复 · --bench 基准套件"]
    L4["Layer 4 · peek_ui<br/>DesktopCanvas · PopupCard · BottomDock · FrostedContextMenu · WindowRibbon"]
    L3["Layer 3 · peek_render<br/>D3D11 / DXGI Flip SwapChain · Direct2D / DirectWrite · Windows.UI.Composition 实时模糊"]
    L2["Layer 2 · peek_platform<br/>25H2 Progman/WorkerW 挂载 · Shell COM · DWM 缩略图与 Aero Peek · 系统遥测控制"]
    L1["Layer 1 · peek_core<br/>纯 C++23 网格与多窗口排版 · 解析弹簧物理 Spring1D · JSON 持久化（零 Win32/DirectX 依赖）"]

    L5 --> L4
    L4 --> L3
    L4 --> L2
    L4 --> L1
    L3 --> L2
    L3 --> L1
    L2 --> L1
```

### 目录结构

```text
PeekDeck/
├── assets/                 # PerMonitorV2 高分屏感知应用清单 (PeekDeck.manifest)
├── cmake/                  # 编译器严格警告与 C++23 规范配置 (/std:c++23preview /W4 /WX)
├── src/
│   ├── core/               # 纯 C++23 核心模型、布局引擎、弹簧物理、无异常错误传递与 JSON 序列化
│   ├── platform/           # Win32 桌面宿主、Shell 扫描与菜单、OLE 拖放、窗口追踪、DWM 缩略图/Peek、系统控制
│   ├── render/             # D3D11/D2D1 设备管理、DirectComposition 表面与 WinRT 实时背景高斯模糊宿主
│   ├── ui/                 # 桌面画布、弹出收纳卡片、底栏与五区状态胶囊、毛玻璃右键菜单、窗口丝带总览
│   └── app/                # 程序入口、崩溃守护、事件循环与自动化性能基准测试
├── tests/                  # peek_core 纯算法与持久化单元测试 (core_tests.cpp)
├── CMakeLists.txt
└── CMakePresets.json       # Ninja + MSVC 构建预设 (release / debug / debug-asan)
```

---

## 编译构建与测试

### 环境要求
- **操作系统**：Windows 11（64-bit，完整适配 22H2 / 23H2 / 24H2 / 25H2）
- **编译器**：Visual Studio 2022（MSVC v143+，需勾选 *使用 C++ 的桌面开发* 与 Windows 11 SDK）
- **构建工具**：CMake `>= 3.25`、Ninja

### 构建与单元测试（在 `x64 Native Tools Command Prompt for VS 2022` 下执行）

```powershell
# 1. 配置并编译 Release 版本
cmake --preset release
cmake --build --preset release

# 2. 运行核心层单元测试
ctest --preset release --output-on-failure

# 3. 启动 PeekDeck
.\build\release\PeekDeck.exe
```

如需启用 MSVC AddressSanitizer 进行内存安全调试，可使用 `debug-asan` 预设：

```powershell
cmake --preset debug-asan
cmake --build --preset debug-asan
ctest --preset debug-asan --output-on-failure
```

---

## 命令行参数与本地数据

### 命令行参数
- `PeekDeck.exe`：默认启动进入 PeekDeck 交互桌面模式（内置单实例互斥锁防重复启动）。
- `PeekDeck.exe --native`（或 `--no-hide-native`）：以原生 Windows 桌面模式静默驻留启动，后续可随时按 `Ctrl + Alt + D` 切入 PeekDeck。
- `PeekDeck.exe --bench [--report=<文件路径>]`：运行无干扰自动化基准测试（测量冷启动首帧耗时、图标提取耗时、120 帧桌面与弹簧弹窗渲染延迟、空闲 CPU 与工作集内存），并输出量化报告。

### 本地持久化目录
所有运行配置与日志均以 UTF-8 原子写入方式保存在 `%LOCALAPPDATA%\PeekDeck\` 下，不污染注册表：
- `layout.json`：桌面 `2×2` 收纳盒与 `1×1` 独立图标网格坐标快照
- `favorites_extra.json`：通过底栏或后台面板加入「常用应用」的非桌面路径应用记录
- `shell_config.json`：底栏开关与原生任务栏自动隐藏配置
- `peekdeck.log`：运行诊断日志
