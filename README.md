# WinRings-Custom (`v4.2.0.0`) — Dual-Mode Windows 11 Radial Switcher, WinRust Standalone, Top Bar & Media Island

[![Platform](https://img.shields.io/badge/Platform-Windows%2011%20x64-0078D4?logo=windows11)](https://github.com/Akramx15/WinRings-Custom)
[![Language](https://img.shields.io/badge/Language-C%2B%2B17%20%28Pure%20Native%20%2FMT%29-00599C?logo=cplusplus)](https://github.com/Akramx15/WinRings-Custom)
[![Runtime](https://img.shields.io/badge/.NET%20%2F%20CLR-Zero%20Dependencies-success)](https://github.com/Akramx15/WinRings-Custom)
[![Upstream](https://img.shields.io/badge/Upstream-AhmadotEng%2FWinRings%20v4.2-31B8FF)](https://github.com/AhmadotEng/WinRings/releases/tag/v4.2)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

**WinRings-Custom** is Akram's pure native **C++17 (`x64`, static `/MT` CRT, zero `.NET`/CLR)** fork of **[AhmadotEng/WinRings](https://github.com/AhmadotEng/WinRings)** (merged through **`v4.1.0` + `v4.2`**, commit `2585f86`). It pairs upstream's single-HWND `TaskbarGlass` / `PureMatte` radial switcher, Orbital Mini-Ring context menu, concentric curved `DwmThumbPool` PIP previews, MSIX AUMID pinning, and unified 2-binary architecture with **automatic & live-switching WinRust Standalone Mode**, **UIPI-safe Tier-2 de-elevation**, **`TopBarHook`**, zero-hook **`FullWorkAreaCtrl`**, **`MediaIsland`**, **gestures**, and **Drag-to-Snap split-screen**.

For AI coding assistants & maintainers, see **[AGENTS.md](AGENTS.md)**, **[CLAUDE.md](CLAUDE.md)**, and **[.github/copilot-instructions.md](.github/copilot-instructions.md)**.

---

## Upstream `v4.1.0` + `v4.2` Features Included

- **Orbital Mini-Ring Context Menu (`v4.2`):** Right-clicking any ring icon opens a radial in-overlay mini-ring around that icon with instant icon switching (`End task`, `Close all windows`, `Minimize`, `Open file location`, `Run as administrator`, `Pin / Unpin`, `Hide from ring`).
- **Concentric Curved Multi-Window PIP Previews & Hover Zoom (`v4.1.0`–`v4.2`):** On-demand `DwmThumbPool` (zero idle HWNDs) fans 2–9 live rounded DWM previews on a uniform curve hugging the ring with a top-right close (`×`) button and configurable **Expand on Hover** (`105%–150%`, default `125%`).
- **MSIX / Microsoft Store App Pinning & Icon Survival (`v4.2`):** Extracts stable AUMIDs via `GetApplicationUserModelId`, stores pins as `shell:AppsFolder\<AUMID>`, matches legacy `WindowsApps\` paths by PackageFamilyName, resolves friendly names via `AppIndex`, and keeps icons intact across Microsoft Store auto-updates.
- **Click Top App to Hide & Launch Foreground Promotion (`v4.2`):** Clicking an unobstructed top-layer app minimizes it (`Shift+Click` forces focus), and `AllowSetForegroundWindow` + 3.5 s `EVENT_OBJECT_SHOW` guard ensure newly launched windows surface cleanly.
- **Single-HWND Glass Cleanup & High-DPI Icons (`v4.1.0`–`v4.2`):** Consolidated onto `TaskbarGlass` (`HostBackdropBrush` + DXGI alpha mask, new default with automatic `A4SAcrylic` migration) and `PureMatte` (`MatteDComp`); removed legacy dual-HWND WCA backdrop and 20 Hz edge-sampling timer; added `128×128` / `256×256` icon extraction, framed `.zip` crop detection, `winrings_app.ico`, and LZMS native installer (`WinRingsSetup.exe`).
- **Unified 2-Binary Architecture (`v4.0.0`–`v4.2`):** Combined Tray + Handy-style Direct2D 1.1 **Settings UI** (`0%` GPU idle on close, `WinRingsDeltaIpc`) inside `WinRingsHost.exe`, multi-profile `profiles/<id>.json` with built-in **`SMenu`**, `hiddenFromRing` search-only pins, and up to 8 unified `TriggerBinding` slots with `Win`-chord recovery.

---

## Akram Custom Features (`WinRings-Custom`)

- **Automatic & Live Bidirectional WinRust Standalone Mode (`src/shared/StandaloneCompat.h`, `WinRings_StartStandalone`):**
  - Detects `topbar.exe` / `rs-shell.exe` or non-Explorer Winlogon shells automatically (or via `--standalone`), running `ShellController` directly inside `WinRingsHost.exe` without injecting `explorer.exe` and without conflicting with WinRust's `Shell_TrayWnd` / `rcWork`.
  - Polls every `1500 ms` to switch live between **Explorer Mode** and **Standalone Mode** when trying, starting, or exiting WinRust.
  - `tools/Deploy-WinRings.ps1` skips restarting `explorer.exe` when WinRust is active.
- **UIPI De-Elevation & `VK 0xE8` Mask-Key Fix (`src/shell/SlotModel.cpp`, `src/shell/InputEngine.cpp`):**
  - Launches non-admin apps at **Medium Mandatory Level** from an elevated Standalone `WinRingsHost.exe` via Tier-2 session-shell token borrowing (`sihost.exe` -> `explorer.exe` + `CreateProcessWithTokenW`). *Never uses `TokenLinkedToken` (fails with `ERROR_BAD_IMPERSONATION_LEVEL 1346` without `SeTcbPrivilege`).*
  - Treats external `VK 0xE8` mask keys (e.g., WinRust `Win+Space` language switch) as solo-Win chord cancellation so the ring never pops unexpectedly.
- **Zero-Hook `FullWorkAreaCtrl` (Explorer Mode):**
  - Replaces the old `SPI_SETWORKAREA` IAT hook (which triggered a `Taskbar.dll` 100% CPU retry loop on Win11 `26300`) with silent `RestoreFullWorkAreaOnly()` (`fWinIni = 0`) and a debounced single-shot `RefitPushedMaximizedWindows` (`140 ms` quiet / `450 ms` max-wait cap).
- **Unified Minimal Top Bar, Media Island, Gestures & Drag-to-Snap:**
  - `TopBarHook` + `XamlTaskbarCtrl` + `ClockFormat.h` (`24–48 DIP` top-docked taskbar, compact clock, live `SystemTrayFrame` width, `12%` tray shift, calm wake sync).
  - `MediaIsland` (GSMTC Dynamic Island pill, hover card, `Alt+Drag` reposition, right-click menu, fullscreen `SetWinEventHook` hide/restore, scroll-wheel + `ELAN06FA` 2-finger HID volume control).
  - `GestureEngine` (`WH_MOUSE_LL` 2D shake with cursor-warp oscillation rejection + game/fullscreen suppression, `ELAN06FA` corner tap, hot corner) and `WindowSnapCtrl` (60 Hz Drag-to-Snap split-screen + `Alt+F` Direct Switch).
  - Extended 5-tab Settings UI (**General**, **Appearance** with `SelectionIndicatorStyle` & **Disable Ring Blur (Fast Mode)**, **Profiles**, **Top Bar & Island**, **Gestures & Snap**) plus custom Search Arc & empty-ring context menu actions (`Toggle Top Minimal Bar`, `Show Media Island`, `New Collection...`).

See **[docs/CUSTOM_FEATURES.md](docs/CUSTOM_FEATURES.md)** and **[docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md)** for full details.

---

## Architecture & Binaries

```mermaid
flowchart LR
    Setup["WinRingsSetup.exe<br/>(LZMS + BCrypt SHA-256 Installer)"] -->|Installs & Verifies| Host["WinRingsHost.exe<br/>(Supervisor, Tray, Admin Bridge & Settings UI)"]
    Setup -->|Installs & Verifies| Shell["WinRingsShell.dll<br/>(Radial Switcher, Standalone or Explorer Mode)"]
    Host -->|Explorer Mode: Inject + Cookie| Shell
    Host -->|WinRust / Standalone: WinRings_StartStandalone| Shell
    Host <-->|WM_COPYDATA Delta IPC| Shell
```

| Binary | Role |
| :--- | :--- |
| **`WinRingsHost.exe`** | Unified resident supervisor, twin-ring tray icon, elevated **Admin Input & Window Action Bridge** (`WinRings_Host_Elevated`), on-demand 5-tab Direct2D 1.1 Settings UI (`0%` GPU idle), `CrashGuard`, and CLI. |
| **`WinRingsShell.dll`** | Runs in-process inside `explorer.exe` (**Explorer Mode**) or inside `WinRingsHost.exe` (**Standalone Mode**). Exports `WinRings_GetApi`, `WinRings_RunPreview`, `WinRings_StartStandalone`, `DllGetClassObject`, `DllCanUnloadNow`. |
| **`WinRingsSetup.exe`** | Single-file per-user installer embedding `WinRingsHost.exe` + `WinRingsShell.dll` with LZMS compression and `BCrypt` SHA-256 verification. |

---

## CLI Reference

```powershell
# Deployed path via Deploy-WinRings.ps1 (WinRingsSetup.exe installs to %LOCALAPPDATA%\Programs\WinRings\)
$hostExe = "$env:LOCALAPPDATA\WinRings\v4.2.0.0\WinRingsHost.exe"

& $hostExe --status                # Live host, shell, standalone, hook & island status
& $hostExe --open                  # Open Settings UI (--settings alias)
& $hostExe --toggle                # Toggle Radial Ring overlay
& $hostExe --toggle-topbar         # Toggle Top Minimal Bar (Explorer Mode)
& $hostExe --toggle-media-island   # Toggle Media Island
& $hostExe --standalone            # Force Standalone Mode (no explorer.exe injection)
& $hostExe --reload                # Hot-reload config.json & profiles/*.json
& $hostExe --preview               # Standalone Ring preview window
& $hostExe --no-tray               # Headless supervisor mode
& $hostExe --reset-safety          # Reset 3-crash-in-180s safety circuit breaker
& $hostExe --exit                  # Cleanly exit WinRings
```

---

## Building, Testing & Deploying from Source

### Prerequisites
- **Windows 11 x64** (verified on Windows 11 26H2 Build `26300`)
- **Visual Studio 2022 Build Tools** or Visual Studio 2022 (`MSVC v143` x64 + Windows 11 SDK)
- **PowerShell 5.1+**

### Build (`/W4 /WX` Zero Warnings) & Verify
```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\Build-WinRings.ps1
& .\build\tests\WinRingsTests.exe
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\Test-WinRingsProduct.ps1
```

### Deploy
```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\Deploy-WinRings.ps1
```
Cleanly swaps binaries into `%LOCALAPPDATA%\WinRings\v4.2.0.0\` (preserving previous version folders as backups), skips `explorer.exe` restart when WinRust (`topbar.exe` / `rs-shell.exe`) runs, and updates the zero-UAC `WinRings_Host_Elevated` Scheduled Task. Pass `-NoLaunch` to stage only.

---

## Documentation Index

- **[AGENTS.md](AGENTS.md)** — Authoritative engineering rules, invariants, Anti-DejaVu traps, and build gate.
- **[docs/CUSTOM_FEATURES.md](docs/CUSTOM_FEATURES.md)** — Custom features reference (Top Bar, FullWorkArea, Media Island, Admin Bridge, Gestures, Drag-to-Snap).
- **[docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md)** — Root-cause issue log and verified fixes.
- **[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)** — Process model, Explorer/Standalone handshake, and module map.
- **[docs/BUILDING_AND_TESTING.md](docs/BUILDING_AND_TESTING.md)** — Toolchain, verification gate, and `shell_diag.log` diagnostics.
- **[CHANGELOG.md](CHANGELOG.md)** — Release history through `v4.2.0.0`.

---

## License

Licensed under the [MIT License](LICENSE). Upstream copyright (c) 2026 Ahmad Mustafa ([AhmadotEng](https://github.com/AhmadotEng)).
