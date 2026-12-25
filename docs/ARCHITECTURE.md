# WinRings — Technical Architecture & Internals

This document details the internal architecture of **WinRings**, how it integrates into Windows 11 `explorer.exe`, and how the Radial Switcher composites native WCA acrylic rings alongside live DWM window thumbnails. All Windows taskbar customization has been cleanly separated into the standalone **ClearTaskbar** host so **A4S-Menu**, **WinRings**, and **ClearTaskbar** run independently with zero hook overlap.

---

## 1. Binary Decomposition & Process Model

WinRings is split into four pure native x64 binaries compiled with `/std:c++17 /MT /O2 /EHsc /W4 /WX` (static CRT, zero `.NET`/CLR dependencies):

```text
WinRingsSetup.exe (Single-File Installer)
  ├── WinRingsHost.exe   (Out-of-process supervisor, Tray UI, CrashGuard, CLI)
  ├── WinRingsShell.dll  (In-process Explorer shell extension: Radial Switcher)
  └── WinRingsTools.exe  (Out-of-process dark-mode 4-page Settings UI & 1:1 GPU preview)
```

### Why Separate `WinRingsHost.exe`, `WinRingsShell.dll`, and `WinRingsTools.exe`?
1. **`explorer.exe` Isolation & Safety:** Heavy configuration UI rendering (the 4-tab Direct2D 1.1 Settings & 1:1 live preview dialog) runs out-of-process inside `WinRingsTools.exe` so `explorer.exe` stays lean and responsive.
2. **Lifecycle Supervision & Crash-Loop Circuit Breaker:** `WinRingsHost.exe` monitors the target `explorer.exe` process handle (`MsgWaitForMultipleObjectsEx`). If `explorer.exe` exits abnormally 3 times within a rolling 180-second window (`CrashGuard.h`), `WinRingsHost.exe` trips `HKCU\Software\WinRings\HostSafety\InjectionDisabled = 1` and refuses further injection until reset (`WinRingsHost.exe --reset-safety`).
3. **Clean Taskbar Restart Recovery:** When `explorer.exe` restarts, `WinRingsHost.exe` receives the registered `TaskbarCreated` broadcast, re-registers its promoted cyan ring tray icon, and re-injects `WinRingsShell.dll` automatically.

---

## 2. Explorer Injection & Handshake Protocol

1. **Target Validation (`WinRingsHost.cpp`):**
   - Locates `Shell_TrayWnd` / `Progman`, verifies the owning process is `%SystemRoot%\explorer.exe` in the same session, running under the same user SID, and matching x64 architecture.
2. **Cryptographic Attempt Cookie:**
   - Generates a random 64-bit cookie via `RtlGenRandom` (`SystemFunction036`) and publishes it on `WinRingsHost.exe`'s message window (`WinRings.HostAttemptCookie`).
3. **In-Process Bootstrap (`DllMain.cpp` & `ShellController.cpp`):**
   - `WinRingsHost.exe` maps `WinRingsShell.dll` into `explorer.exe` via `CreateRemoteThread` + `LoadLibraryW` (or sends `WINRINGS_CMD_REATTACH` if the exact DLL is already pinned in `explorer.exe`).
   - `DllMain` (`DLL_PROCESS_ATTACH`) calls `DisableThreadLibraryCalls` and spawns a lightweight bootstrap thread (`ShellController`).
   - `ShellController` creates a message-only control window (`WinRings.ShellControlWindow`), reads the host's attempt cookie, and replies with `WINRINGS_DLL_STATUS_READY`.

---

## 3. Radial Switcher, Live Acrylic Backdrop & DWM Thumbnail Engine

### `src/shared/` — Header-Only Pure Logic & Shared Config
| File | Responsibility |
| :--- | :--- |
| `WinRingsIdentity.h` | Product strings, mutexes (`Host`, `Setup`), window classes, message names, version constants (`v4.2.0.0`) |
| `StandaloneCompat.h` | WinRust / non-Explorer shell detection, live bidirectional Explorer `<->` Standalone switch predicates, and Tier-2 de-elevation launch helpers |
| `SettingsLayoutMath.h` | Pure preview-stage visibility gating, stage-center physical coordinate math, preview-clamp bounds, active `SetWindowRgn` hit-region math, and sidebar card geometry |
| `WinRingsApi.h` | Host/Shell command enums, status/pause bits, C ABI (`WinRingsApi`, `WinRings_GetApi`, `WinRings_RunPreview`, `WinRings_StartStandalone`) |
| `WinRingsDeltaIpc.h` | POD `WinRingsDeltaPacket` (`WM_COPYDATA`), `ApplyDeltaToConfig`, registry System Light/Dark & Accent resolvers |
| `TriggerModel.h` | Unified `TriggerBinding` (`MouseButton`, `RightLeftChord`, `KeyChord`, `SoloModifier`, `profileId`), key formatting, conflict analyzer |
| `WinRingsConfig.h` / `.cpp` | Config v6 schema (`SwitcherConfig`, `RingProfileConfig` under `%APPDATA%\WinRings\profiles\<id>.json`, `SMenu`, `SurfaceTexture`, `triggers`, `hiddenFromRing`) + custom fork fields |
| `RadialMath.h` | Polar sectors, `ComputeRingGeometry`, `ComputeIconArcLayout`, `ComputeWindowOuterArcRects`, `ComputeTitleColumnRects`, hover corridors, safe pointer-glide math |
| `RingThemeEngine.h` | `SurfaceTexture` (`TaskbarGlass`, `PureMatte`), `disableRingBlur` fast mode, custom surface/accent colors, 3D bezel tokens, `GenerateAcrylicNoiseBgra256()` |
| `PipLayoutMath.h` / `OrbitalMenuMath.h` / `IconScaleMath.h` / `MouseSafetyMath.h` / `WindowVisibilityMath.h` / `SetupPlanMath.h` | Upstream v4.1/v4.2 pure math modules for curved PIP previews + hover zoom, Orbital Mini-Ring, high-DPI icon scaling/cropping, mouse safety, click-to-hide/foreground promotion, and LZMS setup planning |
| `SlotMatching.h` / `SearchMatch.h` / `CrashGuard.h` | MSIX AUMID matching, Explorer/Downloads/Recycle Bin matching, debounced refit timing, game mouse-warp suppression, 4-tier search ranking, 3-in-180s crash guard |

### `src/shell/` — In-Process Explorer or Standalone Module (`WinRingsShell.dll`)
| File | Responsibility |
| :--- | :--- |
| `DllMain.cpp` | Pins DLL module, exports `WinRings_GetApi`, `WinRings_RunPreview`, `WinRings_StartStandalone`, `DllGetClassObject`, `DllCanUnloadNow` |
| `ShellController.h/.cpp` | Control HWND, `WM_COPYDATA` delta handler, Explorer vs Standalone lifecycle, coordinates `WindowTracker`, `AppIndex`, `SlotModel`, `InputEngine`, `RingOverlay`, `TopBarHook`, `XamlTaskbarCtrl`, `FullWorkAreaCtrl`, `MediaIsland`, `GestureEngine`, `WindowSnapCtrl` |
| `RingOverlay.h/.cpp` + `ContextFlyout.h/.cpp` | Single-HWND backdrop switcher (`TaskbarComposition` / `MatteDComp`), Direct3D11/Direct2D1/DirectComposition renderer, Orbital Mini-Ring & Direct2D flyout, curved PIP previews, drag-reorder, spring-load pulse, file/URL drop handling |
| `AcrylicBackdrop.h/.cpp` | `Windows::UI::Composition` `HostBackdropBrush` + D2D1 effect graph powering `TaskbarGlass` |
| `DwmThumbPool.h/.cpp` | On-demand pool of up to 9 non-layered rounded `HWND`s (`DWMWCP_ROUND`) for `DwmRegisterThumbnail` live previews |
| `InputEngine.h/.cpp` | `WH_MOUSE_LL` + `WH_KEYBOARD_LL` unified trigger evaluator, solo `Win`/`Alt` with `0xE8` mask-key awareness, `onMediaIslandWheel`, clean click-vs-drag dismiss, type-to-search |
| `DropTarget.h/.cpp` | COM `IDropTarget` + `IDropSource`/`SHDoDragDrop` (`StartFileDragOut`) |
| `WindowTracker.h/.cpp` | MRU tracking, MSIX AUMID extraction (`TryGetProcessAumid`), high-DPI icon extraction/caching, `ActivateWindow`, click-to-hide, launch foreground promotion |
| `SlotModel.h/.cpp` | Merges pins + live groups, MSIX `shell:AppsFolder\<AUMID>` launch & matching, Tier-2 de-elevation (`sihost.exe`/`explorer.exe`, never `TokenLinkedToken`), folder drops, Recycle Bin ops |
| `AppIndex.h/.cpp` | Background Start Menu `.lnk` + `shell:AppsFolder` indexer and friendly-name cache |

### 3.3 Bounded Main-Ring Hit-Testing & Submenu Hover-Corridor (`RingOverlay.cpp` & `RadialMath.h`)
- Main-ring slot hover selection is strictly bounded to the ring annulus and icon band (`dist >= ringDeadzoneDip && dist <= outerRadius + 14 DIP`) so moving the cursor out into empty outer space never accidentally activates an unexpanded slot.
- When an outer-arc submenu is expanded (`m_expandedSlot >= 0`), moving the cursor toward the outer arc keeps the submenu open via `IsPointInSubmenuCorridor`, while moving onto a different main-ring slot inside the annulus switches selection immediately.

### 3.4 System-Wide Application Indexer & Top Half-Ring Search (`AppIndex.cpp` & `SearchMatch.h`)
- Enumerates Start Menu shortcuts (`.lnk`) and `shell:AppsFolder` applications asynchronously in the background and scores queries via `ScoreSearchCandidate` (exact prefix, word-boundary prefix, substring, and subsequence matching).
- Typing while the Ring is open renders a floating top search pill (`#515151` border with search icon), highlights any matching pinned or running slot on the main ring, and displays up to 6 matching unpinned system applications in a curved top half-ring.

---

## 4. Clean Separation from Taskbar & Start Menu Tools

WinRings intentionally performs **zero** `Taskbar.dll` detours, **zero** `SystemTray.dll` detours, and **zero** `InitializeXamlDiagnosticsEx` / COM class-factory exports (`WinRingsShell.def` exports only `WinRings_GetApi` and `WinRings_RunPreview`). This guarantees conflict-free coexistence with **A4S-Menu** (Start Menu) and the standalone **ClearTaskbar** host (top taskbar, clear backdrop, FullWorkArea, and optional auto-hide boundary).
