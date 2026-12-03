# PeekDeck

[简体中文](./README.md) | **English**

![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C?logo=cplusplus&logoColor=white)
![Platform](https://img.shields.io/badge/Platform-Windows%2011%20(22H2--25H2)-0078D4?logo=windows11&logoColor=white)
![Graphics](https://img.shields.io/badge/Render-D3D11%20%7C%20Direct2D%20%7C%20DirectComposition-5C2D91)
![Build](https://img.shields.io/badge/Build-CMake%20%2B%20Ninja%20%2B%20MSVC-2088FF)
![Zero Bloat](https://img.shields.io/badge/WebView-Zero-success)

**PeekDeck** is a lightweight, hardware-accelerated interactive desktop shell for Windows 11 (22H2 through 25H2), built from scratch in pure **Modern C++23 + Win32 + Direct3D 11 / Direct2D / DirectComposition / Windows.UI.Composition**.

With zero WebView or Electron overhead and `0% CPU` kernel-blocked idle operation, PeekDeck unifies **`2×2` Spatial Desktop Folder Decks**, a **Tahoe Liquid Glass Auto-Dodge Bottom Dock** (complete with native-grade multi-window DWM thumbnails and live Aero Peek), and a **2D Workflow Window Ribbon Overview**—backed by four layers of fail-safe restoration so your native Windows desktop icons and taskbar are never left broken.

---

## Key Features

### 1. Spatial Desktop Grid & `2×2` Folder Decks
- **Unified Desktop Aggregation**: Automatically scans both User Desktop and Public Desktop folders, supporting free drag-and-drop arrangement of `1×1` standalone icons alongside `2×2` frosted-glass Folder Decks, with live filesystem synchronization via `DesktopWatcher`.
- **Fluid Drag & Merge Interactions**:
  - Drop one standalone icon onto another to automatically merge them into a new `2×2` Folder Deck;
  - Click any `2×2` deck to expand a spring-animated (`Spring1D`) frosted-glass popup card, or drag items out of the popup card directly back onto the desktop grid;
  - Native OLE `IDropTarget` integration lets you drag files from File Explorer or browsers straight onto the desktop or into a specific Folder Deck.
- **Inline IME-Aware Rename**: Press `F2` or choose **Rename** from the deck context menu for full IME-compatible inline title editing, or dissolve any deck back onto the desktop in one click.

### 2. Tahoe Liquid Glass Bottom Dock & Multi-Window Live Peek
- **Fixed-Order Running Strip + Favorites Toggle**: Displays active user applications in locked, non-jumping slot order alongside a dedicated **Favorites (`常用应用`)** toggle button on the right.
- **Native Windows 11 Multi-Window Thumbnails & DWM Aero Peek**:
  - Registers multiple live GPU `DwmThumbnail` streams onto a single frosted-glass strip, sizing each window card proportionally to its true aspect ratio (with automatic overflow compression);
  - Each window card renders its `16px` app icon, live window title, and hover-revealed `×` close button (closing one window via `×` or middle-click smoothly reflows remaining cards in place);
  - Hovering any thumbnail card activates native **DWM Live Preview (Aero Peek)**—revealing the target window in place at full clarity (even if minimized or occluded), switching in `0ms` across sibling cards, and restoring all windows the instant the pointer leaves;
  - Left-clicking a single-window app toggles activate/minimize; left-clicking a multi-window app toggles the side-by-side thumbnail picker.
- **Intelligent Auto-Dodge**:
  - Automatically hides when any window is maximized to yield 100% full-screen work area, gliding up smoothly after a `160ms` bottom-edge dwell;
  - **Fullscreen Game & Video Silence**: Suppresses bottom-edge popups completely during fullscreen games, borderless fullscreen apps, and presentations;
  - **IME Candidate Bar Awareness**: Detects active IME candidate bars across Win32 Z-order bands (Microsoft Pinyin, Sogou, WeType, Rime/Weasel, etc.) and dodges automatically without stealing `HWND_TOPMOST` Z-order.

### 3. 5-Zone System Status Capsule
| Zone | Left-Click | Right-Click / Scroll Wheel |
| :--- | :--- | :--- |
| **1. Mode Dot** | Toggle Show Desktop / Restore previous window stack | — |
| **2. Tray Overflow `^`** | Open genuine Windows 11 native tray overflow flyout | Open Liquid Glass Background Apps manager (wake, locate, favorite, close, or force-quit tray apps) |
| **3. Clock & Date** | Interactive monthly calendar + live seconds clock + Notification Center (`Win+N`) | — |
| **4. Quick Cluster** | Open Windows 11 native Quick Settings (`Win+A`) | **Wheel**: Adjust master volume; **Right-click**: Open Liquid Glass Quick Hub (Wi-Fi/BT/Battery/CPU-RAM tiles, media controls, volume & DDC/CI brightness sliders) |
| **5. Power Menu `⏻`** | Open Tahoe-inspired System & Power menu (uptime, Settings, Task Manager, Terminal, Switch Native Desktop, Sleep, 2-step Restart/Shutdown, Lock Screen) | Open native `Win+X` Power User menu |

### 4. 2D Workflow Window Ribbon & Frosted Context Menu
- **Window Ribbon Overview**: Summoned via `Alt + ~` or `Ctrl + Alt + Tab`, offering multi-workflow grouping, live DWM window thumbnails, instant type-to-filter search, and keyboard navigation.
- **Nilesoft-Inspired Frosted Context Menu**: Features a top quick-action icon bar (Cut / Copy / Copy Path / Recycle / Properties), one-click Favorites deck sync, and seamless fallback to the native Windows Shell context menu.

### 5. 4-Layer Fail-Safe System Restoration
PeekDeck protects native desktop icons (`SHELLDLL_DefView`), taskbar work area (`Shell_TrayWnd` + `SPI_SETWORKAREA`), and DWM Live Preview state across **clean exit, `Ctrl + Alt + D` mode switch, `std::atexit`, and top-level SEH `UnhandledExceptionFilter` (backed by on-disk `taskbar_autohide.bak` state recovery and `crash.dmp` minidumps)**.

---

## Keyboard & Mouse Shortcuts

| Shortcut / Action | Description |
| :--- | :--- |
| `Ctrl + Alt + D` | Seamlessly toggle between **PeekDeck Desktop** and **Native Windows Desktop** |
| `Alt + ~` / `Ctrl + Alt + Tab` | Open / close the **2D Workflow Window Ribbon Overview** |
| `F2` | Inline rename the selected `2×2` Folder Deck (`Enter` to commit, `Esc` to cancel) |
| `F12` | Toggle real-time frame latency & memory telemetry HUD |
| **Middle-Click on Dock / Card** | Gracefully close the corresponding app or specific thumbnail window |
| **Scroll Wheel on Status Capsule** | Adjust system master volume directly |
| **System Tray Icon** | Left-click to toggle desktop mode; Right-click for module settings, rescan, and exit |

---

## Architecture

PeekDeck enforces a strict **5-layer unidirectional dependency graph** in `CMakeLists.txt`. `peek_core` contains zero Win32 or DirectX headers so all layout, spring physics, and serialization logic is deterministically unit-tested:

```mermaid
flowchart TD
    L5["Layer 5 · peek_app<br/>Single-Instance Guard · Zero-CPU Idle Loop · SEH Fail-Safe Recovery · --bench Suite"]
    L4["Layer 4 · peek_ui<br/>DesktopCanvas · PopupCard · BottomDock · FrostedContextMenu · WindowRibbon"]
    L3["Layer 3 · peek_render<br/>D3D11 / DXGI Flip SwapChain · Direct2D / DirectWrite · Windows.UI.Composition Live Blur"]
    L2["Layer 2 · peek_platform<br/>25H2 Progman/WorkerW Host · Shell COM · DWM Thumbnail & Aero Peek · System Controls"]
    L1["Layer 1 · peek_core<br/>Pure C++23 Grid & Multi-Window Layout · Analytic Spring1D · JSON Store (Zero OS Headers)"]

    L5 --> L4
    L4 --> L3
    L4 --> L2
    L4 --> L1
    L3 --> L2
    L3 --> L1
    L2 --> L1
```

### Directory Layout

```text
PeekDeck/
├── assets/                 # PerMonitorV2 DPI-aware application manifest (PeekDeck.manifest)
├── cmake/                  # Strict compiler warning & C++23 enforcement (/std:c++23preview /W4 /WX)
├── src/
│   ├── core/               # Pure C++23 models, grid/dock layout math, spring physics, std::expected error types, JSON store
│   ├── platform/           # Win32 desktop host, Shell scanner & menus, OLE drop target, window tracker, DWM thumbnail/peek
│   ├── render/             # D3D11/D2D1 device management, DirectComposition surface, WinRT HostBackdropBrush live blur
│   ├── ui/                 # Desktop canvas, popup card, bottom dock & 5-zone capsule, frosted context menu, window ribbon
│   └── app/                # Entry point, crash guardian, message loop, and automated benchmark runner
├── tests/                  # Deterministic unit tests for peek_core (core_tests.cpp)
├── CMakeLists.txt
└── CMakePresets.json       # Ninja + MSVC presets (release / debug / debug-asan)
```

---

## Build & Test

### Prerequisites
- **OS**: Windows 11 (x64, 22H2 / 23H2 / 24H2 / 25H2)
- **Compiler**: Visual Studio 2022 (MSVC v143+ with *Desktop development with C++* and Windows 11 SDK)
- **Build System**: CMake `>= 3.25` and Ninja

### Quick Start (inside `x64 Native Tools Command Prompt for VS 2022`)

```powershell
# 1. Configure and build Release
cmake --preset release
cmake --build --preset release

# 2. Run unit tests
ctest --preset release --output-on-failure

# 3. Launch PeekDeck
.\build\release\PeekDeck.exe
```

For memory-safety diagnostics with MSVC AddressSanitizer, use the `debug-asan` preset:

```powershell
cmake --preset debug-asan
cmake --build --preset debug-asan
ctest --preset debug-asan --output-on-failure
```

---

## CLI Options & Local Storage

### Command-Line Flags
- `PeekDeck.exe`: Launch in PeekDeck interactive desktop mode (protected by a single-instance mutex).
- `PeekDeck.exe --native` (or `--no-hide-native`): Start silently in Native Windows Desktop mode; press `Ctrl + Alt + D` anytime to switch into PeekDeck.
- `PeekDeck.exe --bench [--report=<path>]`: Run the automated performance benchmark (cold-start first-frame time, icon extraction time, 120 desktop frames + 120 spring-animated popup frames, and idle CPU/RAM footprint).

### Local Data Directory
All state is persisted atomically as UTF-8 files under `%LOCALAPPDATA%\PeekDeck\` with zero registry pollution:
- `layout.json`: Grid coordinates and contents of `2×2` Folder Decks and `1×1` standalone desktop items
- `favorites_extra.json`: Non-desktop external applications added to the Favorites (`常用应用`) deck
- `shell_config.json`: Bottom Dock and native taskbar auto-hide preferences
- `peekdeck.log`: Structured runtime log
