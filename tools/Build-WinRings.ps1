$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot

function Find-VcVars64 {
    $candidates = @(
        'C:\BuildTools\VC\Auxiliary\Build\vcvars64.bat',
        'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat',
        'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat',
        'C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat',
        'C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat'
    )
    $vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        if ($vsPath) {
            $candidates = @((Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat')) + $candidates
        }
    }
    foreach ($p in $candidates) {
        if ($p -and (Test-Path $p)) { return $p }
    }
    throw "Could not locate VS 2022 vcvars64.bat"
}

$vcvars = Find-VcVars64

$dirs = @(
    "$root\build\obj\tests",
    "$root\build\obj\shell",
    "$root\build\obj\host",
    "$root\build\obj\setup",
    "$root\build\bin",
    "$root\build\gen",
    "$root\build\tests",
    "$root\build\stage\WinRings",
    "$root\build\stage\WinRingsSetup"
)
foreach ($d in $dirs) {
    New-Item -ItemType Directory -Force -Path $d | Out-Null
}

# v4.0.0.0: WinRingsTools.exe was retired (Settings now live inside WinRingsHost.exe).
# Purge any stale v3 artifacts so they can never be staged, hashed or deployed again.
Remove-Item -Force -ErrorAction SilentlyContinue `
    "$root\build\bin\WinRingsTools.exe", `
    "$root\build\stage\WinRings\WinRingsTools.exe"
if (Test-Path "$root\build\obj\tools") {
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue "$root\build\obj\tools"
}

function Invoke-VcBat([string]$ScriptBody, [string]$Tag) {
    $batPath = "$root\build\obj\run_$Tag.bat"
    try {
        [System.IO.File]::WriteAllText($batPath, $ScriptBody, [System.Text.Encoding]::ASCII)
        & cmd.exe /c $batPath
        if ($LASTEXITCODE -ne 0) {
            throw "Build step '$Tag' failed with exit code $LASTEXITCODE"
        }
    }
    finally {
        if (Test-Path $batPath) {
            Remove-Item -Force $batPath -ErrorAction SilentlyContinue
        }
    }
}

$cflags = '/nologo /std:c++17 /O2 /MT /EHsc /W4 /WX /guard:cf /Brepro /utf-8 /DUNICODE /D_UNICODE'
$lflags = '/CETCOMPAT /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /GUARD:CF /Brepro'

Write-Host '==> [1/4] Building WinRingsTests.exe'
$bat1 = @"
@echo off
call "$vcvars" >nul || exit /b 1
cl $cflags /Fo"$root\build\obj\tests\\" "$root\src\shared\WinRingsConfig.cpp" "$root\tests\WinRingsTests.cpp" /link /SUBSYSTEM:CONSOLE $lflags /OUT:"$root\build\tests\WinRingsTests.exe" user32.lib advapi32.lib shell32.lib ole32.lib cabinet.lib || exit /b 1
"@
Invoke-VcBat $bat1 'tests'

Write-Host '==> [2/4] Building WinRingsShell.dll'
$shellSources = @(
    'shared\WinRingsConfig.cpp',
    'shell\AcrylicBackdrop.cpp',
    'shell\AppIndex.cpp',
    'shell\WindowTracker.cpp',
    'shell\SlotModel.cpp',
    'shell\DwmThumbPool.cpp',
    'shell\InputEngine.cpp',
    'shell\FullWorkAreaCtrl.cpp',
    'shell\GestureEngine.cpp',
    'shell\MediaIsland.cpp',
    'shell\WindowSnapCtrl.cpp',
    'shell\DropTarget.cpp',
    'shell\ContextFlyout.cpp',
    'shell\RingOverlay.cpp',
    'shell\TopBarHook.cpp',
    'shell\XamlTaskbarCtrl.cpp',
    'shell\ShellController.cpp',
    'shell\DllMain.cpp'
) | ForEach-Object { "`"$root\src\$_`"" }
$shellSrcArgs = $shellSources -join ' '
$bat2 = @"
@echo off
call "$vcvars" >nul || exit /b 1
rc /nologo /fo "$root\build\obj\shell\WinRingsShell.res" "$root\src\shell\WinRingsShell.rc" || exit /b 1
cl $cflags /DWINRINGS_SHELL_EXPORTS /Fo"$root\build\obj\shell\\" $shellSrcArgs /link /DLL /DEF:"$root\src\shell\WinRingsShell.def" /SUBSYSTEM:WINDOWS $lflags /OUT:"$root\build\bin\WinRingsShell.dll" "$root\build\obj\shell\WinRingsShell.res" d3d11.lib d2d1.lib dwrite.lib dcomp.lib dxgi.lib dxguid.lib dwmapi.lib windowscodecs.lib winhttp.lib hid.lib ole32.lib oleaut32.lib shell32.lib shlwapi.lib uxtheme.lib propsys.lib version.lib comctl32.lib user32.lib gdi32.lib advapi32.lib windowsapp.lib runtimeobject.lib || exit /b 1
"@
Invoke-VcBat $bat2 'shell'

Write-Host '==> [3/4] Building WinRingsHost.exe'
$bat3 = @"
@echo off
call "$vcvars" >nul || exit /b 1
rc /nologo /fo "$root\build\obj\host\WinRingsHost.res" "$root\src\host\WinRingsHost.rc" || exit /b 1
cl $cflags /Fo"$root\build\obj\host\\" "$root\src\shared\WinRingsConfig.cpp" "$root\src\shell\InputEngine.cpp" "$root\src\shell\GestureEngine.cpp" "$root\src\host\SettingsWindow.cpp" "$root\src\host\WinRingsHost.cpp" /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTINPUT:"$root\src\host\WinRingsHost.manifest" $lflags /OUT:"$root\build\bin\WinRingsHost.exe" "$root\build\obj\host\WinRingsHost.res" d3d11.lib d2d1.lib dwrite.lib dxgi.lib dxguid.lib dwmapi.lib comctl32.lib comdlg32.lib uxtheme.lib user32.lib gdi32.lib shell32.lib advapi32.lib wtsapi32.lib bcrypt.lib shlwapi.lib ole32.lib oleaut32.lib windowscodecs.lib hid.lib taskschd.lib || exit /b 1
"@
Invoke-VcBat $bat3 'host'

Write-Host '==> [4/4] Compressing payloads (LZMS), generating SHA-256 manifest & building WinRingsSetup.exe'
if (-not ('WinRingsLzmsPacker' -as [type])) {
    Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class WinRingsLzmsPacker {
    private const uint COMPRESS_ALGORITHM_LZMS = 5;
    [DllImport("cabinet.dll", SetLastError = true)]
    private static extern bool CreateCompressor(uint alg, IntPtr alloc, out IntPtr handle);
    [DllImport("cabinet.dll", SetLastError = true)]
    private static extern bool Compress(IntPtr handle, byte[] src, UIntPtr srcLen, byte[] dst, UIntPtr dstCap, out UIntPtr outLen);
    [DllImport("cabinet.dll", SetLastError = true)]
    private static extern bool CloseCompressor(IntPtr handle);

    public static byte[] CompressFile(string inputPath, string outputPath) {
        byte[] raw = System.IO.File.ReadAllBytes(inputPath);
        IntPtr h;
        if (!CreateCompressor(COMPRESS_ALGORITHM_LZMS, IntPtr.Zero, out h))
            throw new InvalidOperationException("CreateCompressor(LZMS) failed: " + Marshal.GetLastWin32Error());
        try {
            UIntPtr needed;
            Compress(h, raw, (UIntPtr)raw.Length, null, UIntPtr.Zero, out needed);
            if (needed == UIntPtr.Zero)
                throw new InvalidOperationException("LZMS size query returned 0");
            byte[] dst = new byte[(int)needed];
            UIntPtr actual;
            if (!Compress(h, raw, (UIntPtr)raw.Length, dst, needed, out actual))
                throw new InvalidOperationException("Compress(LZMS) failed: " + Marshal.GetLastWin32Error());
            Array.Resize(ref dst, (int)actual);
            System.IO.File.WriteAllBytes(outputPath, dst);
            return dst;
        } finally {
            CloseCompressor(h);
        }
    }
}
"@
}

$hostBinPath  = "$root\build\bin\WinRingsHost.exe"
$shellBinPath = "$root\build\bin\WinRingsShell.dll"
$sizeHost  = (Get-Item $hostBinPath).Length
$sizeShell = (Get-Item $shellBinPath).Length
$hashHost  = (Get-FileHash -Algorithm SHA256 $hostBinPath).Hash.ToLowerInvariant()
$hashShell = (Get-FileHash -Algorithm SHA256 $shellBinPath).Hash.ToLowerInvariant()
$packedHost  = [WinRingsLzmsPacker]::CompressFile($hostBinPath,  "$root\build\gen\WinRingsHost.exe.lzms")
$packedShell = [WinRingsLzmsPacker]::CompressFile($shellBinPath, "$root\build\gen\WinRingsShell.dll.lzms")
Write-Host ("  LZMS Host:  {0:N0} -> {1:N0} bytes ({2:N1}%)" -f $sizeHost, $packedHost.Length, (100.0 * $packedHost.Length / $sizeHost))
Write-Host ("  LZMS Shell: {0:N0} -> {1:N0} bytes ({2:N1}%)" -f $sizeShell, $packedShell.Length, (100.0 * $packedShell.Length / $sizeShell))

$header = @"
#pragma once

#include <cstdint>

#define IDR_PAYLOAD_HOST  101
#define IDR_PAYLOAD_SHELL 102
#define IDR_SETUP_LOGO    201

inline constexpr wchar_t kHashWinRingsHost[]  = L"$hashHost";
inline constexpr wchar_t kHashWinRingsShell[] = L"$hashShell";
inline constexpr uint64_t kSizeWinRingsHost   = ${sizeHost}ull;
inline constexpr uint64_t kSizeWinRingsShell  = ${sizeShell}ull;
"@
[System.IO.File]::WriteAllText("$root\build\gen\payload_hashes.h", $header, [System.Text.Encoding]::UTF8)

$bat4 = @"
@echo off
call "$vcvars" >nul || exit /b 1
rc /nologo /fo "$root\build\obj\setup\WinRingsSetup.res" "$root\src\setup\WinRingsSetup.rc" || exit /b 1
cl $cflags /Fo"$root\build\obj\setup\\" "$root\src\setup\WinRingsSetup.cpp" /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTINPUT:"$root\src\setup\WinRingsSetup.manifest" $lflags /OUT:"$root\build\bin\WinRingsSetup.exe" "$root\build\obj\setup\WinRingsSetup.res" cabinet.lib bcrypt.lib d2d1.lib dwrite.lib windowscodecs.lib comctl32.lib shell32.lib shlwapi.lib ole32.lib dwmapi.lib uxtheme.lib user32.lib gdi32.lib advapi32.lib || exit /b 1
"@
Invoke-VcBat $bat4 'setup'

Write-Host '==> Staging deliverables'
Remove-Item -Force -ErrorAction SilentlyContinue `
    "$root\build\bin\WinRingsTools.exe", `
    "$root\build\stage\WinRings\WinRingsTools.exe"
Copy-Item -Force "$root\build\bin\WinRingsHost.exe"  "$root\build\stage\WinRings\WinRingsHost.exe"
Copy-Item -Force "$root\build\bin\WinRingsShell.dll" "$root\build\stage\WinRings\WinRingsShell.dll"
Copy-Item -Force "$root\build\bin\WinRingsSetup.exe" "$root\build\stage\WinRingsSetup\WinRingsSetup.exe"

Write-Host 'Build-WinRings: SUCCEEDED'
foreach ($stageDir in @("$root\build\stage\WinRings", "$root\build\stage\WinRingsSetup")) {
    Get-ChildItem -File $stageDir | ForEach-Object {
        "{0,-60} {1,10:N0} bytes" -f $_.FullName.Substring($root.Length + 1), $_.Length
    }
}