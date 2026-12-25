# WinRings-Custom — AI Agent Instructions & Engineering Playbook

This file is the **single source of truth** for any AI coding assistant (Codex, Claude Code, Antigravity, GitHub Copilot, Cursor, etc.) working on **Akramx15/WinRings-Custom**.

---

## 1. Repository Identity & Upstream Lineage

- **Fork (`origin`):** `https://github.com/Akramx15/WinRings-Custom` (`main` branch, currently **`v4.2.0.0`**)
- **Upstream (`upstream`):** `https://github.com/AhmadotEng/WinRings` (merged through **`v4.2`**, commit `2585f86` / `v4.1.0` + `v4.2`)
- **Backup Branches:**
  - `backup/v4.1.0.0-pre-v4.2` (`652172a`) — pre-v4.2 WinRust Standalone + UIPI baseline.
  - `backup/v3.0.7.0` (`b127ac6`) — pre-v4 custom fork baseline.
  - `v2.0.1-custom-backup` (`8cf2b11`) — historical v2 custom fork baseline.

`WinRings-Custom` builds on the pure native **C++17** (`x64`, `/MT`, zero `.NET`) **WinRings v4.2** core (single-HWND `TaskbarGlass` / `PureMatte` glass pipeline with `A4SAcrylic` & dual-HWND WCA removed, Orbital Mini-Ring context menu, Click Top App to Hide, concentric curved `DwmThumbPool` PIP previews with expand-on-hover, crisp high-DPI icons, MSIX `shell:AppsFolder\<AUMID>` pinning & update survival, LZMS native installer, single combined `WinRingsHost.exe` tray + Handy-style Direct2D Settings UI, multi-profile `profiles/<id>.json` with built-in `SMenu`, `hiddenFromRing` search-only pins, up to 8 unified `TriggerBinding` slots with `Win`-chord recovery, and `WinRingsDeltaIpc`) while preserving 100% of Akram's **WinRust Standalone Mode** (`StandaloneCompat.h`, live bidirectional Explorer<->Standalone polling, Tier-2 `sihost.exe`/`explorer.exe` de-elevation without `TokenLinkedToken`, VK `0xE8` mask-key solo-Win fix), unified top-bar, `FullWorkArea` (zero-hook `RestoreFullWorkAreaOnly()` + debounced refit), `MediaIsland`, gesture, Drag-to-Snap, and Admin Bridge features.

---

## 2. Target Machine & Environment

- **OS:** Windows 11 x64 26H2 (Build `26300`)
- **Primary Display:** `1280x800`
- **Touchpad Hardware:** Precision Touchpad (`ELAN06FA` HID collection)
- **Toolchain:** Visual Studio / Build Tools 2022 (`MSVC v143` x64 + Windows 11 SDK), auto-discovered by [`tools/Build-WinRings.ps1`](tools/Build-WinRings.ps1) via `vswhere` and standard `C:\BuildTools` paths.
- **Compiler Flags:** `/std:c++17 /O2 /MT /EHsc /W4 /WX /guard:cf /Brepro /utf-8` (warnings are build-breaking errors; zero `.NET`/CLR).
- **Live User Config:** `%APPDATA%\WinRings\config.json` + `%APPDATA%\WinRings\profiles\*.json`
- **Live Diagnostic Logs:** `%APPDATA%\WinRings\shell_diag.log`, `%APPDATA%\WinRings\host_diag.log`

---

## 3. Architecture & Custom Module Map

`WinRings-Custom` v4.0.0.0 uses a **2-binary runtime architecture** (`WinRingsTools.exe` / `src/tools/` was retired and merged into `WinRingsHost.exe`):

| Binary | Role |
| :--- | :--- |
| **`WinRingsHost.exe`** | Unified resident supervisor, blue twin-ring Tray icon, elevated **Admin Input & Window Action Bridge** (`WinRings_Host_Elevated` zero-UAC task hosting `InputEngine` + `GestureEngine` for High-IL windows and handling authenticated `WINRINGS_COPYDATA_WINDOW_ACTION` relays), on-demand Handy-style Direct2D 1.1 **Settings UI** ([`SettingsWindow.cpp`](src/host/SettingsWindow.cpp) — 5 tabs: `General`, `Appearance`, `Profiles`, `Top Bar & Island`, `Gestures & Snap`, `winrings_logo.png` sticker wordmark, live `RingOverlay` stage on `Appearance` & `Profiles`, `0%` GPU idle + working-set trim on close, `WINRINGS_COPYDATA_DELTA_V1` live IPC), crash-loop circuit breaker, Explorer injector, CLI (`--status`, `--toggle`, `--toggle-topbar`, `--toggle-media-island`, `--settings`/`--open`, `--reload`, `--preview`, `--reset-safety`, `--exit`, `--version`). |
| **`WinRingsShell.dll`** | In-process `explorer.exe` DLL hosting the radial switcher and all unified shell features ([`ShellController.cpp`](src/shell/ShellController.cpp)). Exported entry points: `WinRings_GetApi`, `WinRings_RunPreview`, `DllGetClassObject`, `DllCanUnloadNow`. |
| **`WinRingsSetup.exe`** | Per-user installer embedding 2 SHA-256-verified payloads (`WinRingsHost.exe`, `WinRingsShell.dll`), supporting hot `.old.<tick>` locked-DLL upgrade and cleaning up legacy `WinRingsTools.exe` / `WinRingsTray` entries. |

### Key Shared & Custom Modules

1. **Shared Contracts & Pure Math (`src/shared/`):**
   - [`WinRingsConfig.h`](src/shared/WinRingsConfig.h) / [`WinRingsConfig.cpp`](src/shared/WinRingsConfig.cpp): Config v6 (`RingProfileConfig`, `profiles/<id>.json`, `SMenu`, `SurfaceTexture`, `triggers`, `hiddenFromRing`) + all custom `topBar*`, `fullWorkArea*`, `mediaIsland*`, `shake*`, `hotCorner*`, `touchpad*`, `dragToSnap*`, `directSwitch*`, `disableRingBlur`, `selectionIndicator`, `winKeyTrigger` fields, with lossless v3 -> v6 migration.
   - [`WinRingsDeltaIpc.h`](src/shared/WinRingsDeltaIpc.h): POD `WinRingsDeltaPacket` (`WINRINGS_COPYDATA_DELTA_V1`) carrying live look (`disableRingBlur`, `selectionIndicator`, `SurfaceTexture`, colors, radii), gestures, triggers, preview stage repositioning (`RepositionTo` / `SetOpenedForTrayPreview`), pause state, and disk reload.
   - [`SettingsLayoutMath.h`](src/shared/SettingsLayoutMath.h): `SettingsTab` (`General`, `Appearance`, `Profiles`, `TopBarIsland`, `GesturesSnap`), live Ring stage gating (`Appearance` & `Profiles` only), `SetWindowRgn` hit-region math, and sidebar card geometry.
   - [`SlotMatching.h`](src/shared/SlotMatching.h): Pure matching, reorder, search-pin, top-bar clamp, maximized-refit, debounced wake refit timing (`ComputeDebouncedRefitDelayMs`, `ShouldSkipRefitForFullscreenWindow`), and game mouse-warp/fullscreen suppression (`ShouldSuppressGameMouseGesture`, `IsLikelyCursorWarpOscillation`) helpers.
2. **Unified Minimal Top Bar** (`src/shell/TopBarHook.*`, `src/shell/XamlTaskbarCtrl.*`, `src/shared/ClockFormat.h`):
   - Docks Windows 11 taskbar cleanly to the top edge (`24–48 DIP` clamped), supports single-line compact clock formatting/casing, selective chrome hiding, live XAML `SystemTrayFrame.ActualWidth()` reporting, synchronous `Shell_TrayWnd` `WM_WINDOWPOSCHANGING` top-lock, and coalesced (`150 ms`) + drift-gated calm wake verification (`+180 ms`, `+600 ms`).
3. **FullWorkArea Integration** (`src/shell/FullWorkAreaCtrl.*`):
   - Zero-hook silent `fWinIni = 0` `rcWork` restore (`RestoreFullWorkAreaOnly`) paired with a debounced single-shot `RefitPushedMaximizedWindows` (`ComputeDebouncedRefitDelayMs`, `140 ms` quiet / `450 ms` max-wait cap, zero synthetic `WM_SETTINGCHANGE` in both Medium-IL and High-IL), `DWMWA_EXTENDED_FRAME_BOUNDS`-compensated refit (`ShouldSkipRefitForFullscreenWindow`, Medium-IL + High-IL relay), fullscreen pill guard, and `Win+\`` hotkeys.
4. **Media Island** (`src/shell/MediaIsland.*`):
   - Compact Dynamic Island GSMTC pill with hover expansion, dynamic tray-width avoidance, `Alt+Drag` repositioning, right-click context menu (`Hide`, `Reset Position`, `Settings` posting `WINRINGS_HOST_CTRL_OPEN_UI`), scroll-wheel + `ELAN06FA` 2-finger HID volume control, event-driven `SetWinEventHook` (`0 ms` fullscreen hide/restore + `1000 ms` fallback poll killed when hidden), `m_isShown`/`m_needTopmostAssert` Z-order gating, cached `shcore.dll` DPI lookup, and cached DIB backbuffer.
5. **Ring, Search, Gestures, Snap & Admin Bridge** (`src/shell/RingOverlay.*`, `src/shell/ContextFlyout.*`, `src/shell/SlotModel.*`, `src/shell/WindowTracker.*`, `src/shell/InputEngine.*`, `src/shell/GestureEngine.*`, `src/shell/WindowSnapCtrl.*`, `src/shared/ElevationUtil.h`):
   - `RingOverlay` (`SurfaceTexture` runtime switcher, `disableRingBlur` fast mode, `SelectionIndicatorStyle`, `SetWindowRgn` active clipping, Window Card `X` close, Drag-to-Snap tear-off + `OLE Drag-Out`, Search Arc right-click menu, High-IL foreground claim).
   - `InputEngine` + `GestureEngine` (up to 8 triggers with `profileId`, `Win`-chord recovery, `isTrayPreviewOpen` gating, `WH_MOUSE_LL` 2D shake with `IsLikelyCursorWarpOscillation` warp rejection, `IsGameOrFullscreenCursorCaptured` game/fullscreen suppression for shake & hot corner while keeping keyboard/mouse-button triggers active, and `ELAN06FA` touchpad HID).

---

## 4. Non-Negotiable Operational Rules & Pitfalls

1. **Sandbox / `exebox` Isolation Rule (CRITICAL):**
   - **NEVER launch `WinRingsHost.exe` from inside an agent sandbox shell (`run_command`)** (including `--preview`, `--open`, or `Deploy-WinRings.ps1` without `-NoLaunch`).
   - Inside an isolated/sandboxed desktop session, `Shell_TrayWnd` reports invisible `0,0,0,0`, Explorer injection/UI state does not attach to the user's real interactive desktop, and starting `WinRingsHost.exe` can hold the host single-instance mutex prematurely.
   - Always use `powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\Deploy-WinRings.ps1 -NoLaunch` during automated staging, then instruct the user to run `.\tools\Deploy-WinRings.ps1` directly in their interactive desktop terminal.
2. **Preserve User `config.json` & Profiles:**
   - **NEVER** overwrite `%APPDATA%\WinRings\config.json` or `%APPDATA%\WinRings\profiles\*.json` during builds or tests. Unit tests must use only in-memory JSON strings or `%TEMP%`.
3. **Lightweight Performance Budget:**
   - No `.NET`, no managed runtimes, `/MT` static CRT only.
   - `MediaIsland` relies on `SetWinEventHook` (`0 ms`) + a `1000 ms` fallback timer killed when hidden, cached DIB backbuffer, and `UpdateLayeredWindow`-only repaints without 22Hz `HWND_TOPMOST` thrashing.
   - Respect `disableRingBlur`: when enabled (or `SurfaceTexture::PureMatte`), switch to `ActiveBackdropBackend::MatteDComp`, shut down `m_acrylicBackdrop`, and force `blurSigma = 0`, `luminosityAlpha = 0`, `noiseOpacity = 0` (`useNoise = false`) in `RingThemeEngine.h` and `RingOverlay.cpp`.
4. **Strict `/W4 /WX` & Parenthesization Discipline:**
   - Zero compiler warnings tolerated. Always parenthesize `(std::min)` and `(std::max)` (avoid Windows `min`/`max` macro collisions), explicitly cast `LONG` / `size_t` operands in `std::clamp`, and avoid shadowed locals.
5. **No Recursive PowerShell Searches:**
   - Always use `C:\tools\ripgrep\rg.exe` or `fast-indexer` instead of `Get-ChildItem -Recurse`, `Select-String`, `dir /s`, or `findstr`.
6. **Mouse Wheel, Touchpad HID & Raw Input Reliability (`MediaIsland` + `InputEngine` + `GestureEngine`):**
   - `WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW` popups (`MediaIsland`) need both `WM_NCHITTEST -> HTCLIENT`, `WM_POINTERWHEEL`, top-edge full-bar hit-testing (`monTop..monTop+barPx`), `InputEngine` `onMediaIslandWheel` (`WH_MOUSE_LL`), and `ELAN06FA` 2-finger `RIM_TYPEHID` routing (with 80ms dedupe).
   - Keep `GestureEngine::EnsureDeviceRegistration()` wired to the 1s watchdog so `hotCorner` & `touchpad HID` recover automatically.
   - Keep `IsGameOrFullscreenCursorCaptured` checking `IsZoomed` vs `WS_CAPTION` / taskbar Z-order so normal maximized apps under `FullWorkArea` are never misclassified as borderless fullscreen games.
7. **`SystemTrayFrame` & Wake Sync:**
   - Primary taskbar tray icons on `1280x800` can expand past horizontal center; `MediaIsland` queries `XamlTaskbarCtrl::GetSystemTrayWidthDip()` dynamically.
   - In `WinRingsHost.cpp`, `TaskbarCreated` resets `g_runtime.retryIndex = 0` so Explorer restarts re-inject cleanly.
   - Keep `ShellController::TriggerImmediateTopBarWakeSync` coalesced (`150 ms`) and `kWakeFollowUpTimerId` calm (`+180 ms`, `+600 ms` drift-gated) so `FullWorkAreaCtrl` + `TopBarHook` never fight Explorer into a post-wake bounce.
8. **Open-Shell Safe Stopping:**
   - In scripts, match Open-Shell strictly by `-Name 'StartMenu'` with path `*Open-Shell*`. Never use `StartMenu*` wildcard (it would match Windows `StartMenuExperienceHost`).
9. **NEVER IAT-Hook `SystemParametersInfoW(SPI_SETWORKAREA)` in `explorer.exe` / `Taskbar.dll` (CRITICAL):**
   - **NEVER** patch or intercept `SystemParametersInfoW(SPI_SETWORKAREA)` via PE IAT hooks (or similar in-process hooks) in `explorer.exe` or `Taskbar.dll`.
   - On Windows 11 (verified on 26H2 Build `26300.9818`), `Taskbar.dll` verifies `rcWork` immediately after calling `SPI_SETWORKAREA` and enters an infinite CPU-spinning retry loop (`~80–100%` of one core) if `rcWork` is blocked or promoted to full monitor, starving `Taskbar.View.dll` (`XamlTaskbarCtrl`) and triggering Winlogon Event `1002` Explorer restarts.
   - Instead, let `Taskbar.dll` finish `SPI_SETWORKAREA`, silently restore `rcWork = rcMonitor` via `SystemParametersInfoW(SPI_SETWORKAREA, 0, &rc, 0)` (`fWinIni = 0`, `FullWorkAreaCtrl::RestoreFullWorkAreaOnly()`), and coalesce maximized-window refits into a single-shot `RefitPushedMaximizedWindows()` via `ComputeDebouncedRefitDelayMs` (`140 ms` quiet / `450 ms` max-wait cap) with zero synthetic `WM_SETTINGCHANGE` broadcasts in both Medium-IL and High-IL.

---

## 5. Mandatory Build & Verification Gate

After **any** C++ or build script modification, ALL THREE checks must pass before committing or claiming success:

1. **Full Release Build (`/W4 /WX`):**
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\Build-WinRings.ps1
   ```
   Expected: `Build-WinRings: SUCCEEDED` (exit code `0`) producing `WinRingsHost.exe`, `WinRingsShell.dll`, `WinRingsSetup.exe`, and `WinRingsTests.exe` (with zero `WinRingsTools.exe`).

2. **Unit & Config Round-Trip Tests:**
   ```powershell
   & .\build\tests\WinRingsTests.exe
   ```
   Expected: `WinRingsTests: ALL PASSED` (exit code `0`).

3. **Non-Injecting Product & Export Gate:**
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\Test-WinRingsProduct.ps1
   ```
   Expected: `Test-WinRingsProduct: ALL CHECKS PASSED` (verifies x64 PE headers, zero CLR imports, `WinRingsShell.dll` exports `WinRings_GetApi` / `WinRings_RunPreview` / `DllGetClassObject` / `DllCanUnloadNow`, `--version` exit codes, `WinRingsAbiProbe: OK`, and `WinRingsTests: ALL PASSED`).

---

## 6. Syncing New Upstream `AhmadotEng/WinRings` Releases

When merging a future upstream tag (e.g., `v4.3`):

1. `git fetch upstream --tags`
2. Compare changed upstream files against our fork delta (`git log --oneline upstream/main..main` or diff against custom modules list above).
3. Keep custom standalone files (`StandaloneCompat.h`, `ClockFormat.h`, `TopBarHook.*`, `XamlTaskbarCtrl.*`, `FullWorkAreaCtrl.*`, `GestureEngine.*`, `MediaIsland.*`, `WindowSnapCtrl.*`, `ElevationUtil.h`) and merge upstream improvements into shared/shell/host/setup files (`src/shared/*`, `WinRingsHost.cpp`, `SettingsWindow.*`, `WindowTracker.*`, `InputEngine.*`, `RingOverlay.*`, `ContextFlyout.*`, `SlotModel.*`, `ShellController.cpp`, `WinRingsSetup.*`, `Build-WinRings.ps1`, `Test-WinRingsProduct.ps1`, `WinRingsTests.cpp`).
4. Never re-introduce `Hooked_SystemParametersInfoW` in `FullWorkAreaCtrl.cpp` or Tier-1 `TokenLinkedToken` in `SlotModel.cpp`.
5. Run the **Mandatory Build & Verification Gate** (Section 5), bump `WINRINGS_PRODUCT_VERSION_*` in `src/shared/WinRingsIdentity.h`, update `CHANGELOG.md`, `docs/CUSTOM_FEATURES.md`, and `docs/KNOWN_ISSUES.md`, and commit cleanly.

---

## 7. Communication Preferences

- When communicating with **Akram**, write explanations, diagnostics, and summaries in **clear, natural Arabic**.
- Keep all C++ symbol names, JSON keys, CLI flags, UI element labels, and file paths in **English** with clickable markdown links.
