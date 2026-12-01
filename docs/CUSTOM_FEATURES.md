# WinRings-Custom Features (`v4.0.0.0`)

`WinRings-Custom` combines **upstream `WinRings v4.0.0`** (unified 2-binary architecture with Handy-style Direct2D Settings UI in `WinRingsHost.exe`, multi-profile `profiles/<id>.json` with built-in `SMenu`, `hiddenFromRing` search-only pins, up to 8 `TriggerBinding` slots with `Win`-chord recovery, `SurfaceTexture` runtime switcher, `ContextFlyout`, `SetWindowRgn` cross-process hit clipping, and `WinRingsDeltaIpc`) with 100% of Akram's unified Windows 11 desktop enhancements:

---

## 1. Unified Minimal Top Bar (`TopBarHook` + `XamlTaskbarCtrl` + `ClockFormat.h`)

- **Top Edge Docking & Zero-Bounce Sleep/Wake Lock:** Moves the native Windows 11 taskbar to the top monitor edge (`24–48 DIP` clamped height), updates the desktop work area cleanly, and uses a synchronous `Shell_TrayWnd` `WM_WINDOWPOSCHANGING` clamp (`SyncTrayTopLock`), convergent `TopBarHook::ApplyOnTaskbarUiThread`, and coalesced (`150 ms`) + drift-gated calm wake verification (`+180 ms`, `+600 ms` in `ShellController`) so Sleep/Wake never drops or bounces the bar.
- **Single-Line Compact Clock:** Custom date/time format (`topBarClockFormat`) and casing (`CompactLower`, `Exact`/`Default`, `Lower`, `Upper`, `Title`) with live preview in Settings Tab 4 (**Top Bar & Island**).
- **Selective Chrome Hiding:** Independently hide Taskbar App Buttons, Start Button, Search, Task View, and Widgets while keeping the native System Tray functional.
- **Dynamic Tray Telemetry:** Queries primary `SystemTrayFrame.ActualWidth()` via `XamlTaskbarCtrl::GetSystemTrayWidthDip()` and notifies `MediaIsland` immediately on layout shifts.
- **Quick Toggles:** Accessible via Ring right-click menu (`Toggle Top Minimal Bar`), Host tray menu, and CLI (`WinRingsHost.exe --toggle-topbar`).

---

## 2. FullWorkArea Integration (`FullWorkAreaCtrl`)

- **Zero-Hook Silent Work-Area Restore & Debounced Refit:** Restores `rcWork = rcMonitor` silently via `SystemParametersInfoW(SPI_SETWORKAREA, 0, &rc, 0)` (`fWinIni = 0`, `RestoreFullWorkAreaOnly`) with zero `SystemParametersInfoW` IAT hooks in `explorer.exe` or `Taskbar.dll`, and coalesces wake/storm refits into a single-shot `RefitPushedMaximizedWindows` via `ComputeDebouncedRefitDelayMs` (`140 ms` quiet delay, `450 ms` max-wait cap).
- **Zero-Flicker Post-Wake Refit (Medium & High-IL):** Subscribes to Modern Standby `GUID_CONSOLE_DISPLAY_STATE` display-on power broadcasts in both `FullWorkAreaCtrl` and `WinRingsHost`, skips true fullscreen windows via `ShouldSkipRefitForFullscreenWindow`, emits zero synthetic `WM_SETTINGCHANGE` broadcasts in both Medium-IL and High-IL, and performs `DWMWA_EXTENDED_FRAME_BOUNDS`-compensated `SetWindowPos` refit (`WINRINGS_ADMIN_ACT_REFIT_MAXIMIZED` relay for elevated Admin windows).
- **Pill Click-Through & Auto-Hide Sync:** Guards `Shell_TrayWnd` region/bridge updates when a fullscreen window sits above the taskbar, notifies `MediaIsland` on taskbar auto-hide (`OnTaskbarVisibilityChanged`), and supports `Win+\`` hotkey toggles (`fullWorkAreaHotkeys`).

---

## 3. Dynamic Media Island (`MediaIsland`)

- **GSMTC Now-Playing Pill:** Displays album art thumbnail, title, and artist inside the Top Bar height using Windows `GlobalSystemMediaTransportControlsSessionManager`.
- **Event-Driven `0 ms` Fullscreen Detection:** Uses `SetWinEventHook` (`EVENT_SYSTEM_FOREGROUND`, `EVENT_OBJECT_LOCATIONCHANGE`) filtered strictly to foreground top-level windows to hide/restore at `0 ms` on YouTube/browser fullscreen transitions, backed by a relaxed `1000 ms` fallback poll (killed when hidden).
- **Zero-Thrash Rendering Pipeline:** Gates `SetWindowPos(HWND_TOPMOST, ..., SWP_SHOWWINDOW)` strictly on `!m_isShown || m_needTopmostAssert` so 45ms marquee/volume updates call only `UpdateLayeredWindow`, caches `shcore.dll` `GetDpiForMonitor` in a `static`, and caches the GDI DIB backbuffer across frames (freed on hide/shutdown).
- **Hover Card, Dynamic Tray Avoidance & `Alt + Drag`:** Expands on hover (`mediaIslandHoverExpand`), shrinks/shifts dynamically left of `SystemTrayFrame.ActualWidth()`, supports `Alt + Drag` horizontal repositioning (`mediaIslandOffsetXPct`), right-click context menu (`Hide Media Island`, `Reset Position`, `Settings...` posting `WINRINGS_HOST_CTRL_OPEN_UI`), and scroll-wheel / `ELAN06FA` 2-finger HID volume control (`±1%` per step).

---

## 4. Gesture, Trigger & Multi-Profile Engine (`GestureEngine` + `InputEngine` + `SettingsWindow`)

- **Unified Triggers & Seamless v3 -> v6 `Win` Key Migration:** Supports up to 8 `TriggerBinding` entries bound to profiles (`default`, `SMenu`, custom profiles). Legacy v3 `winKeyTrigger: true` migrates automatically to `SoloModifier(VK_LWIN)` and stays synced without double-firing, alongside `Win`-chord system shortcut recovery (`Win+I`, `Win+E`, `Win+Shift+S`, etc.) and `isTrayPreviewOpen` input isolation inside Settings.
- **Direct Window Switch (`directSwitchEnabled`):** `Alt + F` (configurable to `Win + F` or `Alt + Q`) cycles windows immediately with MRU freeze.
- **Touchpad Physical Left-Click, Corner Tap & 2-Finger Volume (`ELAN06FA` HID):** Parses raw HID touchpad button & contact coordinates (`touchpadPhysLeftClickTrigger`, `touchpadCornerTrigger`, 2-finger scroll over Media Island) with `GetRegisteredRawInputDevices` auto-recovery.
- **2D Mouse Shake + Game/Cursor-Warp Suppression (`Bug #3` Fix):**
  - `InputEngine` (`WH_MOUSE_LL`) calls `IsLikelyCursorWarpOscillation` (`SlotMatching.h`) to reject `SetCursorPos`-style center recentering warps in 3D games (e.g., Minecraft/LWJGL) with zero Win32 API calls per packet.
  - `GestureEngine::IsGameOrFullscreenCursorCaptured(shakeSuppressFullscreen)` checks `SHQueryUserNotificationState` (D3D/presentation), hidden/null cursor, sub-monitor `ClipCursor`, and borderless/above-taskbar fullscreen (`ShouldSuppressGameMouseGesture`, carefully preserving `IsZoomed` caption windows under `FullWorkArea`) for both Hot Corner and Mouse Shake while keeping keyboard/mouse-button triggers active in games.
- **5-Tab Handy-Style Settings UI (`src/host/SettingsWindow.cpp`):** Lives inside `WinRingsHost.exe` (`General`, `Appearance` with `Selection Indicator` & `Disable Ring Blur`, `Profiles`, `Top Bar & Island`, `Gestures & Snap`), releasing all D3D11/D2D1/WIC resources on close (`0%` idle GPU).

---

## 5. Radial Ring Customizations & Drag-to-Snap (`RingOverlay` + `ContextFlyout` + `WindowSnapCtrl`)

- **Surface Textures, `disableRingBlur` & `SelectionIndicatorStyle`:** Runtime switching across `A4SAcrylic` (WCA), `TaskbarGlass` (HostBackdrop), and `PureMatte`, custom surface/accent hex colors, `GlowOnly`/`SectorWedge`/`PointerLine` selection indicators, and `disableRingBlur` (`SW_HIDE` on `m_wcaBackdropHwnd`, shutdown `m_acrylicBackdrop`, `useNoise = false`).
- **Drag-to-Snap / Split-Screen (`dragToSnapEnabled`):** Tear-off pinned slots (`outerRadius + dragToSnapTearOffDip` after `dragToSnapHoldMs`) or drag unpinned/window cards live via decoupled ~60Hz `SWP_ASYNCWINDOWPOS` + Fluent edge ghost preview (`Direct Snap` default with DWM frame compensation, or optional `Win+Arrow` Snap Assist), plus `OLE Drag-Out` for File/Folder cards and closed-app launch-and-snap (`dragToSnapLaunchClosed`).
- **Window Card `X` Close & Taskbar-Style `ContextFlyout`:** Window Card `X` close button, `ContextFlyout` actions (`Run as Administrator`, `Close Window`, `End Task`, `Hide from Ring`, `Toggle Top Minimal Bar`, `Show Media Island`, `Settings...`), and Search Arc menu (`Open`, `Run as Administrator`, `Open File Location` with `.lnk`/UWP resolution, `Pin to Ring` / `Unpin from Ring`).

---

## 6. Full Administrator Window Support (`ElevationUtil.h` + `WinRingsHost` Admin Bridge)

- **Zero-UAC Elevated Host Task (`WinRings_Host_Elevated`):** `Deploy-WinRings.ps1` registers an interactive Scheduled Task (`RunLevel = Highest`) so resident `WinRingsHost.exe` runs elevated on logon with zero UAC prompts while `WinRingsHost.manifest` stays `asInvoker` and `explorer.exe` stays Medium-IL.
- **Selective Admin Input & Cross-IL Window Action Relay:** Captures input when elevated windows hold focus/cursor (`ShouldAdminBridgeHandle`), hands off foreground via `AllowSetForegroundWindow`, and relays authenticated `WINRINGS_COPYDATA_WINDOW_ACTION` (`48 B`) requests for Activate/Minimize/Close/End Task/Refit/Drag-Snap.
