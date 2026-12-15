# WinRings-Custom — Known Issues & Resolutions (`v4.0.0.0`)

Record of all issues tracked from Obsidian notes and live user testing across `v3.0.1.0` through `v4.0.0.0`.

## Fixed in `v4.0.0.0`

| # | Reported Issue | Root Cause | Resolution in `v4.0.0.0` |
| :-: | :--- | :--- | :--- |
| **1** | **Maximized windows bounce up & down (~3s) on Sleep/Wake** | Even with `Shell_TrayWnd` top-locked, `explorer.exe` / `Taskbar.dll` called `SystemParametersInfoW(SPI_SETWORKAREA)` repeatedly across wake/unlock/display events, shrinking `rcWork` briefly before `FullWorkAreaCtrl` restored it, while `FullWorkAreaCtrl` immediately ran `RefitPushedMaximizedWindows` on every burst tick, High-IL `WINRINGS_ADMIN_ACT_REFIT_MAXIMIZED` sent a synthetic `WM_SETTINGCHANGE` pre-refit broadcast, and `ShellController` fired uncoalesced 4-step wake timers. | Replaced immediate burst refits with zero-hook silent `fWinIni = 0` `rcWork` restoration (`FullWorkAreaCtrl::RestoreFullWorkAreaOnly`) + debounced single-shot `RefitPushedMaximizedWindows` (`ComputeDebouncedRefitDelayMs`, `140 ms` quiet delay / `450 ms` max-wait cap); removed synthetic `WM_SETTINGCHANGE` in both Medium-IL and High-IL (`WinRingsHost.cpp`); added `ShouldSkipRefitForFullscreenWindow`; guarded pill updates against fullscreen windows; made `TopBarHook::ApplyOnTaskbarUiThread` skip redundant `SetRectEmpty` + `fnVerifySize` when converged; and coalesced `ShellController::TriggerImmediateTopBarWakeSync` (`150 ms`) with 2 calm drift-gated verify checks (`+180 ms`, `+600 ms`). |
| **2** | **Fullscreen YouTube/browser resize glitch & 22Hz `MediaIsland` Z-order/DIB overhead** | `MediaIsland` polled `GetForegroundWindow` every `350 ms`, called `SetWindowPos(HWND_TOPMOST, ..., SWP_SHOWWINDOW)` on every 45ms marquee/volume repaint, loaded/freed `shcore.dll` every frame, and reallocated a GDI DIB section on every render. | Added `SetWinEventHook` (`EVENT_SYSTEM_FOREGROUND`, `EVENT_OBJECT_LOCATIONCHANGE`) for `0 ms` fullscreen hide/restore with a relaxed `1000 ms` fallback poll killed when hidden; gated `SetWindowPos(HWND_TOPMOST)` on `!m_isShown \|\| m_needTopmostAssert` so 45ms updates call only `UpdateLayeredWindow`; cached `shcore.dll` `GetDpiForMonitor` in a `static`; and cached the GDI DIB backbuffer (`EnsureCachedBackbuffer`/`ReleaseCachedBackbuffer`). |
| **3** | **False Mouse Shake & Hot Corner triggers in Minecraft / 3D games** | 3D games (e.g., Minecraft/LWJGL) repeatedly warp the cursor back to screen center via `SetCursorPos` while the window can be borderless-fullscreen or capture the cursor, causing `InputEngine` (`WH_MOUSE_LL`) and `GestureEngine` (`HotCorner`) to misread recentering warps as rapid reversals or corner pressure. | Added `IsLikelyCursorWarpOscillation` (`SlotMatching.h`, zero Win32 API calls inside `WH_MOUSE_LL`) to reject center-recentering warps cleanly, plus `GestureEngine::IsGameOrFullscreenCursorCaptured` (`ShouldSuppressGameMouseGesture` checking `SHQueryUserNotificationState`, hidden/null cursor, sub-monitor `ClipCursor`, and borderless/above-taskbar fullscreen while preserving normal `IsZoomed` windows under `FullWorkArea`) wired to both Hot Corner (`GestureEngine::IsSuppressedContext`) and Shake (`WinRingsHost` + `ShellController`). Keyboard hotkeys & mouse buttons remain unsuppressed in games. |
| **4** | **Unable to drag Settings window / partial-overlap freeze / typing leak during live Ring preview (Upstream v4.0.0)** | Separate `WinRingsTools.exe` helper process, unclipped `760x760` transparent overlay padding over `WS_EX_NOREDIRECTIONBITMAP`, unbounded `WM_LBUTTONDOWN` capture, and un-gated `WH_KEYBOARD_LL` while editing inline Settings forms. | Merged Tray + Handy-style Settings UI into `WinRingsHost.exe` (`SettingsWindow.cpp` with `0%` GPU idle on close + `WINRINGS_COPYDATA_DELTA_V1` IPC), added kernel-enforced `SetWindowRgn` clipping (`UpdateOverlayHitRegion`, `ShouldClipOverlayToActiveRegion`), `IsRingSlotPressWithinOuterRadius`, `isTrayPreviewOpen` gating in `InputEngine`, and `RepositionTo` stage tracking. |
| **5** | **Top Bar System Tray intermittently snaps back right over `— ❐ ×`, `MediaIsland` overlap risk, overflow popup (`^`) misplacement & false hook-watchdog churn** | Self-triggered `TrayWinEventProc` loops inflated `m_trayBurstCount` causing `ScheduleTrayApply` (`>6`) to divert to `VerifyRegionOnly`, which overwrote `SetWindowRgn` to full width (`actualShift=0`); `IsFullscreenWindowCoveringPrimaryAboveTaskbar` matched maximized `WS_CAPTION` / non-foreground overlays; wake/refit/watchdog didn't verify pill drift; `11%` sat `4 px` from `—`; `MediaIsland` omitted `pillShiftPx` in `safeRightPx`; `g_hook.topDockActive` stayed `false` when PE hook skipped (`26300`); `IsProcessElevated` omitted `TokenUIAccess`; and `ShellController` rescanned on every `WM_SETTINGCHANGE`. | Switched to `12%` offset (`ComputeCenteredPillShiftPx`) with calm `SWP_NOSENDCHANGING`, added `DoesCenteredPillNeedUpdate()` self-event filtering in `TrayWinEventProc`, tightened `ShouldSuppressCenteredPillForWindowAboveTray` (ignoring non-foreground, tool/noactivate, and `WS_CAPTION && IsZoomed` apps), zero-surrender `ScheduleTrayApply`/`VerifyRegionOnly` (`ApplyCenteredPill()` heal capped at 3/2s), and `EnsureCenteredPillIfDrifted()` in wake verify, refit & 1s watchdog; updated `MediaIsland` `ComputeMediaIslandSafeRightPx`; synced `g_hook.topDockActive` in `SyncTrayTopLock`; added `TokenUIAccess` + `GA_ROOT` in `ElevationUtil.h`; and filtered `WM_SETTINGCHANGE`. |

> [!CAUTION]
> **Critical Architectural Pitfall — NEVER Synchronously Rewrite `WM_WINDOWPOSCHANGING` / `WM_WINDOWPOSCHANGED` on `DesktopWindowContentBridge`:**
> Subclassing `Shell_TrayWnd`'s `DesktopWindowContentBridge` child to synchronously override `pos->x` in `WM_WINDOWPOSCHANGING` / `WM_WINDOWPOSCHANGED` causes `Taskbar.dll` / XAML island host to detect a mid-layout offset mismatch and re-trigger `SPI_SETWORKAREA` layout loops. Always shift `DesktopWindowContentBridge` calmly with asynchronous `SWP_NOSENDCHANGING` (`FullWorkAreaCtrl::MoveBridgeProc`) paired with `TrayWinEventProc` self-event filtering (`DoesCenteredPillNeedUpdate`).

> [!CAUTION]
> **Critical Architectural Pitfall — NEVER IAT-Hook `SystemParametersInfoW(SPI_SETWORKAREA)` in `explorer.exe` / `Taskbar.dll`:**
> Live testing on **Windows 11 26H2 Build `26300.9818`** showed that intercepting `SystemParametersInfoW(SPI_SETWORKAREA)` via PE IAT hooks inside `explorer.exe` / `Taskbar.dll` causes `Taskbar.dll` to verify `rcWork` immediately after calling `SPI_SETWORKAREA` and enter an **infinite retry loop consuming ~80–100% of one CPU core**, starving `Taskbar.View.dll` (`XamlTaskbarCtrl`) and triggering **Winlogon Event `1002` Explorer restarts**. Never reintroduce a `SystemParametersInfoW` hook in `explorer.exe` or `Taskbar.dll`; instead let `Taskbar.dll` finish, silently restore `rcWork = rcMonitor` (`fWinIni = 0`), and debounce `RefitPushedMaximizedWindows` via `ComputeDebouncedRefitDelayMs`.

---

## Fixed in `v3.0.7.0`

| # | Reported Issue | Root Cause | Resolution in `v3.0.7.0` |
| :-: | :--- | :--- | :--- |
| **1** | **Maximized windows (including Admin apps) drop `42 px` below Top Bar after Sleep/Wake until clicked or several seconds later** | On wake/unlock/display-on, Windows 11 momentarily reset `rcWork.top = 42` pushing `IsZoomed` windows down by `42 px`. `FullWorkAreaCtrl` restored `rcWork` with `fWinIni = 0` without resizing pushed maximized windows, UIPI blocked Medium-IL `explorer.exe` from refitting elevated High-IL maximized windows (e.g. Antigravity), `OnWakeOrUnlockImmediate` + `WM_SETTINGCHANGE` burst-counting skipped immediate apply and throttled to `2000 ms`, `GUID_CONSOLE_DISPLAY_STATE` Modern Standby wake was unhandled, and follow-up timers stopped at `+320 ms`. | Added `ComputeMaximizedRefitRect` (`DWMWA_EXTENDED_FRAME_BOUNDS` border compensation) and `FullWorkAreaCtrl::RefitPushedMaximizedWindows` (`SWP_NOZORDER \| SWP_NOACTIVATE \| SWP_FRAMECHANGED \| SWP_ASYNCWINDOWPOS`, zero un-maximize flicker) with `WINRINGS_ADMIN_ACT_REFIT_MAXIMIZED` Host relay for Admin windows; subscribed both `FullWorkAreaCtrl` and `WinRingsHost` to `GUID_CONSOLE_DISPLAY_STATE` Modern Standby display-on events. |

## Fixed in `v3.0.6.0`

| # | Reported Issue | Root Cause | Resolution in `v3.0.6.0` |
| :-: | :--- | :--- | :--- |
| **1** | **WinRings does not trigger or manipulate windows when focused/hovering over Administrator (`High-IL`) apps** | Windows UIPI blocks Medium-IL `explorer.exe` (`WinRingsShell.dll`) from receiving `WH_KEYBOARD_LL`/`WH_MOUSE_LL`/`WM_INPUT` or sending `SetWindowPos`/`ShowWindow`/`WM_CLOSE`/`TerminateProcess` when an elevated app holds focus. | Added the elevated `WinRingsHost.exe` **Admin Input & Window Action Bridge** (`ElevationUtil.h`, selective `InputEngine`/`GestureEngine` activation, `RingOverlay::OpenAt` foreground claim, authenticated `WINRINGS_COPYDATA_WINDOW_ACTION` relay, and zero-UAC `WinRings_Host_Elevated` Scheduled Task). |

## Fixed in `v3.0.5.0`

| # | Reported Issue | Root Cause | Resolution in `v3.0.5.0` |
| :-: | :--- | :--- | :--- |
| **1** | **Top Minimal Bar flashes to the bottom edge after waking from Sleep** | On Sleep/Wake (`WM_POWERBROADCAST` / `WM_DISPLAYCHANGE`), Windows 11's taskbar temporarily repositions/resizes `Shell_TrayWnd` while `FullWorkAreaCtrl` waited `500–650 ms` to reapply `SetWindowRgn`/work area. | Added synchronous `Shell_TrayWnd` `WM_WINDOWPOSCHANGING` subclass (`TopBarHook::SyncTrayTopLock`), immediate `0 ms` `FullWorkAreaCtrl::OnWakeOrUnlockImmediate` + `MediaIsland` refresh, and `ShellController::TriggerImmediateTopBarWakeSync`. |
| **2** | **Search Arc right-click menu lacked `Pin to Ring` (and `Open`)** | `RingOverlay::ShowContextMenuAt` on `m_searchArcActive` cards only exposed `Run as Administrator` and `Open File Location`. | Added `Open` and `Pin to Ring` / `Unpin from Ring` (`ChooseSearchPinPath` & `FindPinnedSlotIndexByPath`). |
| **3** | **Watchdog spams `ReinstallHooks()` every 2s while an elevated (Admin) app is focused** | UIPI blocks `WH_MOUSE_LL` callbacks to medium-IL `explorer.exe` while `GetCursorPos` still advances. | Added `IsElevatedOrSecureDesktopBlockingMediumHooks` plus a `10 s` reinstall cooldown. |

## Fixed in `v3.0.4.0`

| # | Reported Issue | Root Cause | Resolution in `v3.0.4.0` |
| :-: | :--- | :--- | :--- |
| **1** | **Open-Shell steals `Win` key again after reboot** | Open-Shell `4.4.198` stayed installed with `HKLM\...\Run` launching `StartMenu.exe -autorun` and resetting `WinKey`. | Permanently removed Open-Shell entries and added ongoing cleanup hygiene in `Deploy-WinRings.ps1`. |
| **2** | **Mouse Shake stops working after reboot (and with Precision Touchpad / UAC)** | `InputEngine::HandleMouse` reset shake state on every `LLMHF_INJECTED` packet (dropping Precision Touchpad cursor events), cached button flags could wedge, and hooks installed before heavy boot init. | Distinguished `selfInjected` (`kWinRingsInjectedTag`) from OS Precision Touchpad packets, used live `GetAsyncKeyState`, moved `m_input.Install` after heavy init, and added cursor-heartbeat recovery. |
| **3** | **Top-Right Touchpad corner tap stops triggering** | `ELAN06FA` continuation reports overwrote `prevTipDown`, missed lifts wedged state, and boot failures were cached. | Added `remainingContinuationReports` tracking, `350 ms` idle reset, `IsNormalizedPointInTouchpadCorner`, and transient-failure non-caching. |
| **4** | **Search Arc right-click fell back to general menu** | `RingOverlay::ShowContextMenuAt` cleared submenu before hit-testing Search Arc `subSlot` cards. | Hit-tested submenu cards before clearing, added `Run as Administrator` and `Open File Location` while preserving the Search Arc. |

## Fixed in `v3.0.3.0`

| # | Reported Issue | Root Cause | Resolution in `v3.0.3.0` |
| :-: | :--- | :--- | :--- |
| **1** | **Dragged window stayed frozen in place until hitting screen edge** | Cross-process `SC_MOVE` never entered `GUI_INMOVESIZE`. | Implemented decoupled ~60Hz `SetWindowPos(..., SWP_ASYNCWINDOWPOS)` live window tracking (`kMsgLiveDragMove`). |
| **2** | **First click after Drag-to-Snap Right/Left felt like clicking thin air** | Swallowing `WM_LBUTTONUP` in `WH_MOUSE_LL` + Windows 11 Snap Assist focus steal. | Preserved `WM_LBUTTONUP` and made Direct Pixel-Perfect Snap (`ApplyDirectSnap`) the default (`dragToSnapUseSnapAssist = false`). |

## Fixed in `v3.0.2.0`

| # | Reported Issue | Root Cause | Resolution in `v3.0.2.0` |
| :-: | :--- | :--- | :--- |
| **1** | **Mouse Shake stops working after opening Volume / Quick Settings flyout** | Per-process `RegisterRawInputDevices` inside `explorer.exe` could be stolen by XAML flyouts. | Moved 2D Mouse Shake into `InputEngine` (`WH_MOUSE_LL`) and added `GestureEngine::EnsureDeviceRegistration()` watchdog checks. |
| **2** | **Scroll over Media Island didn't change volume (Precision Touchpad & top screen edge)** | Precision Touchpad 2-finger scroll bypasses `WH_MOUSE_LL`, and `y = 0..1` fell outside the pill rect. | Expanded hit-testing across `monTop .. monTop + barPx`, handled `WM_POINTERWHEEL` + `WH_MOUSE_LL` + `ELAN06FA` 2-finger HID scroll. |
| **3** | **Drag-to-Snap / Split-Screen from Ring icons & Window cards** | Dragging outside the Ring only supported `OLE Drag-Out` or reorder. | Added `WindowSnapCtrl` live drag, Fluent ghost edge preview, and optional closed-app launch-and-snap. |

## Previously Resolved in `v3.0.1.0`

| # | Reported Issue | Root Cause | Resolution in `v3.0.1.0` |
| :-: | :--- | :--- | :--- |
| **1** | **Media Island overlaps System Tray icons when many tray icons are open** | Static 26% right reserve was narrower than crowded `SystemTrayFrame` widths. | Exposed `XamlTaskbarCtrl::GetSystemTrayWidthDip()` + tray metrics callback, dynamic shrink/shift, and `Alt+Drag` persistence. |
| **2** | **Media Island stays visible during fullscreen YouTube / browser videos** | `QUNS_RUNNING_D3D_FULL_SCREEN` misses browser fullscreen windows. | Added Z-order + monitor coverage fullscreen detection (`SyncWithTaskbar`, `GamesOnly`, `NeverHide`). |
| **3** | **Quick toggle to show/hide Media Island** | No right-click or tray toggle existed. | Added `Show Media Island` to Tray, Ring, and Media Island menus + `--toggle-media-island`. |
| **4** | **Scroll wheel volume over Media Island didn't respond** | `WS_EX_NOACTIVATE \| WS_EX_TOOLWINDOW` popups miss `WM_MOUSEWHEEL`. | Intercepted `WM_MOUSEWHEEL` inside `InputEngine` (`WH_MOUSE_LL`) when hovering Media Island. |
| **5** | **Grain / black ring artifacts when blur disabled** | Synthetic noise brush continued drawing when `disableRingBlur = true`. | Guarded WCA, `AcrylicBackdrop`, and `noiseOpacity` behind `!disableRingBlur`. |
| **6** | **Mouse shake stops after Explorer reload or transient cursor hide** | `QUNS_BUSY` + `CURSOR_SHOWING == 0` suppressed shakes, and `TaskbarCreated` didn't reset `retryIndex`. | Removed false `QUNS_BUSY` suppression and reset `g_runtime.retryIndex = 0` on `TaskbarCreated`. |
