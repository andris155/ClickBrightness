# ClickBrightness

<p align="center">
  <img src="assets/program-icon.png" alt="ClickBrightness Logo" width="128" height="128" /><br/>
  <strong>Lightweight, modern Windows 11 DDC/CI monitor brightness utility</strong><br/><br/>
  <img src="https://img.shields.io/badge/Platform-Windows%2011%20%7C%2010-0078D4" alt="Platform" />
  <img src="https://img.shields.io/badge/Framework-WinUI%203-0078D4" alt="Framework" />
  <img src="https://img.shields.io/badge/Architecture-x64%20%7C%20ARM64-success" alt="Architecture" />
  <img src="https://img.shields.io/badge/License-MIT-lightgrey" alt="License" />
  <img src="https://img.shields.io/badge/Made%20With-Vibecoding-purple" alt="Vibecoded" />
</p>

> **Note:** This is a vibecoded application (built and refined with AI assistance).

<p align="center">
  <a href="#screenshots">Screenshots</a> •
  <a href="#features">Features</a> •
  <a href="#installation">Installation</a> •
  <a href="#keyboard-shortcuts">Shortcuts</a> •
  <a href="#building-from-source">Building</a> •
  <a href="#translations">Translations</a> •
  <a href="#license">License</a>
</p>

---

## Overview

**ClickBrightness** is a native Windows 11 utility designed to effortlessly control the hardware brightness of external monitors using the VESA **DDC/CI** (Display Data Channel / Command Interface) protocol and built-in laptop/tablet displays via **WMI** (Windows Management Instrumentation).

Unlike traditional software dimmers that merely draw a semi-transparent dark overlay on your screen, ClickBrightness communicates directly with your monitor's internal hardware controller over I2C, adjusting the actual backlight level for genuine power savings, reduced eye strain, and preserved color accuracy and contrast.

Built with **C++/WinRT** and **WinUI 3** (Windows App SDK), ClickBrightness features a modern Windows 11 Fluent interface with Mica backdrops, native Dark/Light themes, smooth animations, and system accent color integration.

---

## Screenshots

### Settings Window
*Full configuration with real-time preview, Mica backdrop, monitor detection, hotkey assignment, and tray percentage customizer.*

| Dark Mode | Light Mode |
| :---: | :---: |
| <img src="assets/SettingsWindowDarkMode.png" alt="Settings Window (Dark Mode)" /> | <img src="assets/SettingsWindowLightMode.png" alt="Settings Window (Light Mode)" /> |

### Quick Flyout Slider
*Hardware brightness slider with step buttons, quick preset shortcuts (0%, 25%, 50%, 75%, 100%), and mouse wheel stepping.*

| Dark Mode | Light Mode |
| :---: | :---: |
| <img src="assets/FlyoutWindowDarkMode.png" alt="Flyout Slider (Dark Mode)" width="280" /> | <img src="assets/FlyoutWindowLightMode.png" alt="Flyout Slider (Light Mode)" width="280" /> |

### On-Screen Display (OSD)
*Modern Windows 11 floating banner with smooth animations for real-time brightness adjustments.*

| Dark Mode | Light Mode |
| :---: | :---: |
| <img src="assets/OSDDarkMode.png" alt="OSD Banner (Dark Mode)" width="360" /> | <img src="assets/OSDLightMode.png" alt="OSD Banner (Light Mode)" width="360" /> |

---

## Features

### 🖥️ Real Hardware Brightness Control (DDC/CI & WMI)
- **External & Internal Displays**: Communicates directly with external monitors via VESA DDC/CI (including a low-level VCP `0x10` fallback/force mode) and built-in laptop/tablet panels via WMI (with automatic WMI/DDC deduplication and optional laptop Fn-key sync).
- **Flexible Multi-Monitor Support**: Control monitors together in **Sync** mode (with optional Sync Overscroll) or independently in **Separate** mode, with **Main Display** selection and per-monitor **Min / Max brightness clamping**.
- **Smart State & Session Awareness**: Detects switched-off/sleeping monitors with optional control suppression, automatically disables controls and schedules during **Remote Desktop (RDP)** sessions and session locks, and recovers cleanly from GPU driver resets and display hotplug events.
- **Responsive Caching**: High-performance asynchronous background communication with debouncing and hardware-stable monitor IDs ensures smooth slider movement even on slow-to-respond displays.

### ⏰ Per-Monitor Schedules & Power Rules
- **Brightness Scheduling**: Configure per-monitor brightness schedules using fixed times or automatic **Sunrise / Sunset** mode (with polar day/night handling) and optional Schedule OSD notifications.
- **Battery & Energy Saver Rules**: Automatically adjust per-monitor brightness when switching between **AC power**, **DC/battery**, and **Windows Energy Saver**, including **Sunrise / Sunset** mode with separate day/night target brightness levels.

### 🔔 Modern Windows 11 Fluent UI
- **WinUI 3 Interface**: Native Windows 11 controls, typography, and layout.
- **Mica & Acrylic Backdrops**: Sleek transparency effects that seamlessly blend into the Windows desktop (can be toggled on/off).
- **Dark & Light Modes**: Supports *Follow Windows*, *Always Dark*, and *Always Light*, with dynamic real-time DWM caption and border synchronization.
- **Accent Color Customization**: Use your Windows system accent color or define custom accent colors with the built-in color picker.

### 📌 Smart System Tray Integration
- **Dynamic Brightness Indicator & Custom Icons**: Shows current brightness percentage directly on the tray icon in real time, with custom tray icon presets, a Windows icon picker, and customizable icon percentage colors.
- **Customizable Font & Placement**: Adjust font family, font size (1-2 digits and 100%), and vertical pixel offset (DPI-scaled).
- **Quick Controls & Submenu**: Scroll your mouse wheel over the tray icon, middle-click to jump to a predefined brightness level (e.g. 50%), or use the **Brightness** tray submenu (with `"Brightness: <percentage>%"` tooltip on single-monitor setups).

### 🎚️ Quick Flyout Slider
- Left-click the tray icon to open a sleek single-monitor or multi-monitor quick flyout.
- High-precision slider(s) with step buttons and quick preset buttons (0%, 25%, 50%, 75%, 100%).
- Full mouse wheel support over the flyout card and optional keyboard navigation (disabled by default).

### 🌟 Windows 11 On-Screen Display (OSD)
- Beautiful floating OSD banner with smooth show/disappear animations (can be toggled via **Show OSD Animation**).
- Displays the current brightness level with a dynamic sun glyph and configurable timeout.
- Can be toggled on or off independently for hotkeys, mouse wheel scrolling, middle-click actions, and schedules, with an option to suppress OSD during **Windows Do Not Disturb / Focus Assist**.

### ⌨️ Global Hotkeys & Presets
- **Brightness Stepping**: Increase / decrease brightness from anywhere (defaults: `F14` / `F13`).
- **Brightness Presets**: Instant shortcuts for dedicated levels (defaults: `F15` @ 30%, `F16` @ 80%).
- **Interactive Key Capture**: Assign any key combination with `Ctrl`, `Alt`, `Shift`, and `Win` modifiers.
- **Continuous Hold / Repeat Rate**: Configurable repeat delay and interval for rapid adjustments without stutter.

### 🌍 Multi-Language Support
- Built-in **English** (`en-US`) and **Hungarian** (`hu-HU`).
- Dynamic JSON-based localization engine: drop a new `.json` file into the `lang/` folder to instantly add a new language without recompiling.

### 🚀 Self-Contained & Lightweight
- **Zero Runtime Dependencies**: Includes self-contained Windows App SDK and app-local C++ CRT runtime DLLs. No need to install separate redistributable packages.
- **Single-Instance Protection**: Opening the app when already running brings the existing instance to the foreground or opens Settings.
- **Auto-Start with Windows**: Toggle automatic startup directly in the settings.

---

## Architecture & Requirements

- **Operating System**: Windows 11 (build 22000 or newer) / Windows 10 (version 1809+, build 17763 or newer)
- **Supported Architectures**:
  - **x64** (Intel & AMD 64-bit)
  - **ARM64** (Snapdragon X Elite, Surface Pro, ThinkPad ARM, etc.)
- **Hardware Requirement**: A monitor connected via DisplayPort, HDMI, USB-C, or DVI with DDC/CI enabled in its on-screen menu (OSD).

---

## Installation

### Option 1: Windows Installer (MSI)
Download the latest installer matching your CPU architecture from the releases:
- **x64**: `ClickBrightness-2.0.1-x64.msi`
- **ARM64**: `ClickBrightness-2.0.1-arm64.msi`

The installer includes:
- Per-machine installation in `Program Files\ClickBrightness`.
- Start Menu shortcut.
- Optional Desktop shortcut checkbox.
- Clean upgrade and uninstallation via Windows Settings / Control Panel.

### Option 2: Portable / Standalone
1. Download or compile `ClickBrightness.exe` and its associated runtime files.
2. Place the executable and the `lang/` directory into any folder of your choice.
3. Run `ClickBrightness.exe`. Settings will be saved automatically to `settings.ini` in the application folder.

---

## Keyboard Shortcuts & Quick Controls

| Action | Default Shortcut / Gesture | Description |
| :--- | :--- | :--- |
| **Increase Brightness** | `F14` | Increases brightness by configurable step (default: +5%). |
| **Decrease Brightness** | `F13` | Decreases brightness by configurable step (default: -5%). |
| **Preset 1 (Dim)** | `F15` | Instantly sets brightness to Preset 1 (default: 30%). |
| **Preset 2 (Bright)** | `F16` | Instantly sets brightness to Preset 2 (default: 80%). |
| **Preset Toggle** | `F17` | Toggles between Preset 1 and Preset 2 brightness levels. |
| **Tray Scroll** | `Mouse Wheel` over Tray Icon | Increases/decreases brightness directly from the taskbar. |
| **Tray Middle-Click** | `Middle-Click` on Tray Icon | Instantly jumps to the middle-click target level (default: 50%). |
| **Open Quick Flyout** | `Left-Click` on Tray Icon | Opens the Windows 11 brightness slider flyout. |
| **Open Settings** | `Right-Click` Tray Icon → *Settings* | Opens the full configuration window. |

*(All hotkeys and gestures can be remapped or toggled on/off in the Settings window.)*

---

## 💻 Command-Line Interface (CLI)

ClickBrightness features a fast, low-overhead CLI with single-instance Inter-Process Communication (IPC). You can easily integrate ClickBrightness into scripts, batch files, Task Scheduler, Stream Deck keys, or terminal workflows:

- If ClickBrightness is **already running**, CLI commands signal the background instance instantly without launching duplicate processes.
- If ClickBrightness is **not running**, standalone commands (`--get`, `--monitors`, `--help`) execute and exit cleanly without starting a background service, while adjustment commands launch the service directly into the system tray.

### Command Reference

| Command | Short Flag | Description |
| :--- | :--- | :--- |
| `--set <0-100>` | `-b <0-100>`, `--brightness <0-100>` | Set hardware brightness to an exact percentage (e.g. `--set 65`). |
| `--up [step]` | — | Increase brightness by `step`% (or configured step if omitted). |
| `--down [step]` | — | Decrease brightness by `step`% (or configured step if omitted). |
| `--toggle` | `-t` | Toggle between Preset 1 and Preset 2 brightness levels. |
| `--preset <1\|2>` | `-p <1\|2>`, `--preset1`, `--preset2` | Jump directly to Preset 1 or Preset 2 brightness level. |
| `--get` | `-g` | Query and print current monitor brightness percentage to the console. |
| `--monitors` | `-m` | List all detected DDC/CI physical displays, friendly names, and ranges. |
| `--flyout` | `-f` | Open the Windows 11 brightness slider flyout popup near the tray. |
| `--settings` | `-s` | Open or bring the Settings window to the front. |
| `--sim-ac` | — | Simulate AC power mode (for battery brightness testing). |
| `--sim-dc` | `--sim-battery` | Simulate DC/battery mode (for battery brightness testing). |
| `--exit` | `-e` | Cleanly terminate the running background application. |
| `--help` | `-h`, `/?` | Display command-line usage and examples. |

### Options & Modifiers

| Option | Description |
| :--- | :--- |
| `--monitor <target>` | Target a specific display by index (`1..N`), ID, name, or `sync`. |
| `--all`, `-a` | Apply adjustment to Main/Sync and all Separate displays. |
| `--osd` | Display the on-screen brightness banner during adjustment (default). |
| `--no-osd` | Suppress the on-screen display banner (silent hardware adjustment). |

### CLI Examples

```cmd
:: Set brightness to 75%
ClickBrightness.exe --set 75

:: Silent brightness change on monitor 2 without showing the OSD overlay
ClickBrightness.exe --monitor 2 --set 40 --no-osd

:: Increase brightness by 10% on a monitor matching "ASUS"
ClickBrightness.exe --monitor "ASUS" --up 10

:: Set all Main/Sync and Separate displays to 50%
ClickBrightness.exe --all --set 50

:: Toggle between configured day/night presets
ClickBrightness.exe --toggle

:: Query current brightness on monitor 2
ClickBrightness.exe --get --monitor 2

:: List all connected displays
ClickBrightness.exe --monitors

:: Open flyout slider for monitor 2
ClickBrightness.exe --flyout --monitor 2
```

---

## Building from Source

### Prerequisites
1. **Visual Studio 2022** (v17.4 or newer, Community / Professional / Enterprise)
   - Workload: **Desktop development with C++**
   - Individual Components:
     - *C++ (v143 or v145) Universal Windows Platform tools*
     - *MSVC v143/v145 - VS 2022 C++ ARM64 build tools* (if building ARM64)
     - *Windows 10/11 SDK* (10.0.26100.0 or 10.0.22621.0)
2. **WiX Toolset v5** (only required if building `.msi` installers):
   ```cmd
   dotnet tool install --global wix --version 5.0.2
   wix extension add WixToolset.UI.wixext/5.0.2
   wix extension add WixToolset.Util.wixext/5.0.2
   ```

### Building

#### Method 1: Batch Scripts (Recommended — Quick & Self-Contained)
You can directly run or double-click the included batch scripts in Explorer or a terminal:

| Target | Architecture | Binary Build | Installer (MSI) | Portable ZIP |
| :--- | :--- | :--- | :--- | :--- |
| **x64** | Intel / AMD 64-bit | `build.bat` | `build-installer.bat` | `build-portable.bat` |
| **ARM64** | Snapdragon X, Surface ARM | `build-arm64.bat` | `build-installer-arm64.bat` | `build-portable-arm64.bat` |

> **First-time build:** `nuget.exe` and `packages/` are not included in the repository. If `packages/` is missing, `build.bat` will automatically run `nuget restore ClickBrightness.sln` when NuGet CLI is installed (e.g. `winget install Microsoft.NuGet`), or you can restore packages by building once in Visual Studio.

*Common Commands:*
```cmd
:: Build x64 Release binary (self-contained with MSVC CRT DLLs)
build.bat

:: Build ARM64 Release binary
build-arm64.bat

:: Clean rebuild or Debug build
build.bat --clean
build.bat Debug x64 --no-pause

:: Build MSI installer (runs incremental build automatically; supports x64, arm64, all)
build-installer.bat
build-installer.bat all --no-pause

:: Create Portable ZIP (run build.bat / build-arm64.bat first; supports x64, arm64, all)
build-portable.bat
build-portable-arm64.bat
```

*Options:*
- `build.bat [Release|Debug] [x64|ARM64] [-c|--clean] [--no-pause] [-h|--help]`
- `build-installer.bat [x64|arm64|all] [--no-pause] [-h|--help]` (auto-installs WiX v5.0.2 & extensions if missing)
- `build-portable.bat [x64|arm64|all] [--no-pause] [-h|--help]` (defaults to `x64`; `build-portable-arm64.bat` targets `ARM64`)

Outputs are placed in `bin\<Platform>\Release\` (binaries) and `bin\` (`.msi` installers and `-portable.zip` archives).

#### Method 2: Visual Studio
1. Open `ClickBrightness.sln` in Visual Studio 2022.
2. Select your desired Configuration (`Release`) and Platform (`x64` or `ARM64`).
3. Press `Ctrl + Shift + B` (or **Build** → **Build Solution**).

#### Method 3: MSBuild Command Line
Open a Developer Command Prompt or PowerShell in the repository root:

```cmd
:: Build x64 Release
msbuild ClickBrightness.sln /p:Configuration=Release /p:Platform=x64 /m

:: Build ARM64 Release
msbuild ClickBrightness.sln /p:Configuration=Release /p:Platform=ARM64 /m
```

Binaries will be placed in `bin\<Platform>\Release\`.

---

## Translations

ClickBrightness features a flexible JSON translation framework. To add your own language:

1. Navigate to the `lang/` folder.
2. Duplicate `en-US.json` and name it with your locale code (e.g. `de-DE.json`, `fr-FR.json`, `es-ES.json`).
3. Set the metadata fields in the JSON file:
   ```json
   {
     "__language_code": "de-DE",
     "__language_name": "Deutsch",
     ...
   }
   ```
4. Translate the strings. Any missing keys automatically fall back to English.
5. Save the file. ClickBrightness will automatically detect and show your language in the Settings menu!

---

## License

This project is licensed under the [MIT License](LICENSE).
