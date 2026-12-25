# WinRings — Building, Verification & Diagnostics Guide

This guide explains how to build all WinRings binaries from source, run the automated verification suites, and inspect runtime diagnostic telemetry.

---

## 1. Build Environment

WinRings uses a zero-external-dependency PowerShell + MSVC build pipeline (`tools\Build-WinRings.ps1`) that automatically locates the latest x64 Visual C++ toolset (`cl.exe`, `link.exe`, `rc.exe`, `dumpbin.exe`) and Windows 11 SDK (`10.0.22000.0+`).

### Compiler & Linker Flags
- **Compiler:** `/nologo /std:c++17 /utf-8 /EHsc /MT /O2 /Zi /W4 /WX /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX`
- **Linker:** `/nologo /INCREMENTAL:NO /DEBUG /OPT:REF /OPT:ICF`
- **System Libraries:** `user32.lib`, `gdi32.lib`, `shell32.lib`, `ole32.lib`, `oleaut32.lib`, `uuid.lib`, `shlwapi.lib`, `uxtheme.lib`, `comctl32.lib`, `comdlg32.lib`, `dwmapi.lib`, `d2d1.lib`, `dwrite.lib`, `d3d11.lib`, `dxgi.lib`, `dcomp.lib`, `windowscodecs.lib`, `winhttp.lib`, `windowsapp.lib`, `advapi32.lib`, `bcrypt.lib`

---

## 2. Building from Source

Run from the repository root:

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\Build-WinRings.ps1
```

### Build Stages
1. **`[1/5] WinRingsTests.exe`** — Compiles unit tests against `src\shared\*`.
2. **`[2/5] WinRingsShell.dll`** — Compiles the Explorer shell module (`src\shell\*`).
3. **`[3/5] WinRingsHost.exe`** — Compiles the supervisor & tray host (`src\host\WinRingsHost.cpp`).
4. **`[4/5] WinRingsTools.exe`** — Compiles the 4-tab Settings UI and file/media tools (`src\tools\*`).
5. **`[5/5] WinRingsSetup.exe`** — Computes SHA-256 digests of the 3 payloads (`build\gen\payload_hashes.h`), embeds them as `RT_RCDATA` resources, and links the single-file installer (`src\setup\WinRingsSetup.cpp`).

Staged outputs are written to:
- `build\stage\WinRings\WinRingsHost.exe`
- `build\stage\WinRings\WinRingsShell.dll`
- `build\stage\WinRings\WinRingsTools.exe`
- `build\stage\WinRingsSetup\WinRingsSetup.exe`

---

## 3. Running the Verification Suite

### Non-Injecting Product & Unit Test Gate (`Test-WinRingsProduct.ps1`)
```powershell
powershell -ExecutionPolicy Bypass -File .\tools\Test-WinRingsProduct.ps1
```
Performs 5 automated verification checks:
1. **PE Header & Zero-CLR Check:** Verifies `8664 machine (x64)` and confirms zero `.NET` / `mscoree.dll` imports across all 4 deliverables.
2. **DLL Export Check:** Verifies `WinRings_GetApi`, `WinRings_RunPreview`, `DllGetClassObject`, and `DllCanUnloadNow` on `WinRingsShell.dll`.
3. **CLI `--version` Check:** Verifies exit code `0` for `WinRingsHost.exe --version`, `WinRingsTools.exe --version`, and `WinRingsSetup.exe --version`.
4. **ABI Probe (`WinRingsAbiProbe.exe`):** Loads `WinRingsShell.dll` outside `explorer.exe` and verifies ABI version handshake and mismatch rejection.
5. **Unit Test Suite (`WinRingsTests.exe`):** Runs deterministic tests covering radial slot math, `18 DIP` deadzone decoupled hit-testing, outer-arc submenu angles, hover-corridor persistence and direct slot switching, DPI clamping, clock formatting (`Fri 20 Nov  4:02 pm`), crash-guard 3-in-180s rolling window, config JSON round-trip serialization, and non-destructive drop output naming.

### Opt-In Live Explorer Lifecycle Test (`Test-WinRingsLifecycle.ps1`)
```powershell
powershell -ExecutionPolicy Bypass -File .\tools\Test-WinRingsLifecycle.ps1 -AllowExplorerInjection
```
Tests live `explorer.exe` injection, `--status` state bit reporting (`ring=1 xaml=1 topbar=1 clear=1 clock=1 appsHidden=1`), `--reload`, and `--exit` restoration.

---

## 4. Runtime Diagnostics (`%APPDATA%\WinRings\shell_diag.log`)

| Artifact | Path | Purpose |
| :--- | :--- | :--- |
| **User Config** | `%APPDATA%\WinRings\config.json` & `profiles\*.json` | JSON v6 global settings + standalone per-profile pin files (`SwitcherConfig`) |
| **Favicon Cache** | `%APPDATA%\WinRings\icons\` | Cached website icons downloaded async by `SlotModel::FetchFaviconAsync` |
| **Diagnostic Log** | `%APPDATA%\WinRings\shell_diag.log` | Host/shell handshake, trigger, DWM/backdrop activation, and error telemetry |
| **Safety Lock Registry** | `HKCU\Software\WinRings\HostSafety` | `CrashGuard` crash timestamps & `InjectionDisabled` flag (cleared via `--reset-safety`) |
| **Installed Binaries** | `%LOCALAPPDATA%\WinRings\v4.2.0.0\` | `Deploy-WinRings.ps1` target installation folder (`WinRingsSetup.exe` targets `%LOCALAPPDATA%\Programs\WinRings\`) |
