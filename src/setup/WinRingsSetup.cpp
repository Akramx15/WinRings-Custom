#include <Windows.h>
#include <CommCtrl.h>
#include <bcrypt.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <uxtheme.h>
#include <wincodec.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../build/gen/payload_hashes.h"
#include "../shared/SetupPlanMath.h"
#include "../shared/WinRingsIdentity.h"

namespace
{
    using Microsoft::WRL::ComPtr;
    using namespace winrings;

    constexpr wchar_t kSetupWndClass[] = L"WinRings.Setup.v2";
    constexpr wchar_t kUninstallRegSubkey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\WinRings";
    constexpr wchar_t kAppPathsRegSubkey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\WinRingsHost.exe";
    constexpr wchar_t kRunRegSubkey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    constexpr wchar_t kStartupApprovedSubkey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
    constexpr wchar_t kLegacyToolsFilename[] = L"WinRingsTools.exe";

    constexpr UINT WM_APP_SETUP_PROGRESS = WM_APP + 201;
    constexpr UINT WM_APP_SETUP_DONE = WM_APP + 202;

    constexpr float kWinDipW = 540.0f;
    constexpr float kWinDipH = 420.0f;

    struct HitRect
    {
        float l = 0, t = 0, r = 0, b = 0;
        bool Contains(float x, float y) const noexcept
        {
            return x >= l && x <= r && y >= t && y <= b;
        }
        D2D1_RECT_F ToD2D() const noexcept
        {
            return D2D1::RectF(l, t, r, b);
        }
    };

    D2D1_COLOR_F RgbF(int r, int g, int b, float a = 1.0f) noexcept
    {
        return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
    }

    std::wstring GetKnownFolderPath(REFKNOWNFOLDERID rfid)
    {
        PWSTR p = nullptr;
        std::wstring out;
        if (SUCCEEDED(SHGetKnownFolderPath(rfid, 0, nullptr, &p)) && p)
        {
            out = p;
            CoTaskMemFree(p);
        }
        return NormalizeDirPath(out);
    }

    std::wstring GetSelfExePath()
    {
        std::wstring path(MAX_PATH, L'\0');
        DWORD len = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        while (len >= path.size() && path.size() < 32768)
        {
            path.resize(path.size() * 2);
            len = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        }
        path.resize(len);
        return NormalizeDirPath(path);
    }

    bool FileExists(const std::wstring& path) noexcept
    {
        if (path.empty())
            return false;
        const DWORD attrs = GetFileAttributesW(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
    }

    bool DirExists(const std::wstring& path) noexcept
    {
        if (path.empty())
            return false;
        const DWORD attrs = GetFileAttributesW(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }

    std::wstring ReadRegString(HKEY root, const wchar_t* subkey, const wchar_t* valueName)
    {
        DWORD type = 0;
        DWORD cb = 0;
        if (RegGetValueW(root, subkey, valueName, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
            &type, nullptr, &cb) != ERROR_SUCCESS || cb < sizeof(wchar_t))
        {
            return {};
        }
        std::wstring out(cb / sizeof(wchar_t), L'\0');
        if (RegGetValueW(root, subkey, valueName, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
            &type, out.data(), &cb) != ERROR_SUCCESS)
        {
            return {};
        }
        while (!out.empty() && out.back() == L'\0')
            out.pop_back();
        return out;
    }

    struct ExistingInstallInfo
    {
        bool found = false;
        std::wstring installDir;
        std::wstring version;
        std::wstring legacyRootDir;
        bool hasLegacyInstall = false;
        bool shellDllInExplorer = false;
    };

    bool IsWinRingsShellLoadedInExplorer() noexcept
    {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE)
            return false;

        bool loaded = false;
        PROCESSENTRY32W pe{ sizeof(pe) };
        for (BOOL more = Process32FirstW(snap, &pe); more && !loaded; more = Process32NextW(snap, &pe))
        {
            if (_wcsicmp(pe.szExeFile, L"explorer.exe") != 0)
                continue;
            HANDLE msnap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pe.th32ProcessID);
            if (msnap == INVALID_HANDLE_VALUE)
                continue;
            MODULEENTRY32W me{ sizeof(me) };
            for (BOOL mmore = Module32FirstW(msnap, &me); mmore; mmore = Module32NextW(msnap, &me))
            {
                if (_wcsicmp(me.szModule, WINRINGS_SHELL_FILENAME_W) == 0)
                {
                    loaded = true;
                    break;
                }
            }
            CloseHandle(msnap);
        }
        CloseHandle(snap);
        return loaded;
    }

    ExistingInstallInfo DetectExistingInstall()
    {
        ExistingInstallInfo info{};
        const std::wstring localApp = GetKnownFolderPath(FOLDERID_LocalAppData);
        const std::wstring defaultDir = ResolveDefaultInstallDir(localApp);
        info.legacyRootDir = ResolveLegacyInstallRoot(localApp);
        info.shellDllInExplorer = IsWinRingsShellLoadedInExplorer();

        const std::wstring regLoc = NormalizeDirPath(ReadRegString(HKEY_CURRENT_USER, kUninstallRegSubkey, L"InstallLocation"));
        const std::wstring regVer = ReadRegString(HKEY_CURRENT_USER, kUninstallRegSubkey, L"DisplayVersion");

        if (!regLoc.empty() && DirExists(regLoc) &&
            (FileExists(regLoc + L"\\" + WINRINGS_HOST_FILENAME_W) || FileExists(regLoc + L"\\" + WINRINGS_SHELL_FILENAME_W)))
        {
            info.found = true;
            info.installDir = regLoc;
            info.version = regVer;
        }
        else if (FileExists(defaultDir + L"\\" + WINRINGS_HOST_FILENAME_W))
        {
            info.found = true;
            info.installDir = defaultDir;
            info.version = regVer;
        }

        // Detect legacy v1.0.0.0 directory under %LOCALAPPDATA%\WinRings
        if (DirExists(info.legacyRootDir))
        {
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((info.legacyRootDir + L"\\v*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE)
            {
                do
                {
                    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                        wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0)
                    {
                        info.hasLegacyInstall = true;
                        if (!info.found)
                        {
                            const std::wstring legDir = info.legacyRootDir + L"\\" + fd.cFileName;
                            if (FileExists(legDir + L"\\" + WINRINGS_HOST_FILENAME_W))
                            {
                                info.found = true;
                                info.installDir = defaultDir; // Migrate into standard path on upgrade
                                info.version = regVer.empty() ? L"1.0.0.0" : regVer;
                            }
                        }
                        break;
                    }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }

        if (info.installDir.empty() || IsPathInsideDirectory(info.installDir, info.legacyRootDir))
            info.installDir = defaultDir;
        return info;
    }

    std::wstring ComputeSha256Hex(const BYTE* data, size_t size)
    {
        BCRYPT_ALG_HANDLE hAlg = nullptr;
        BCRYPT_HASH_HANDLE hHash = nullptr;
        if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
            return {};

        DWORD objLen = 0, cbData = 0;
        BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0);
        std::vector<BYTE> hashObj(objLen);
        BYTE digest[32]{};
        std::wstring hex;

        if (BCryptCreateHash(hAlg, &hHash, hashObj.data(), objLen, nullptr, 0, 0) == 0 &&
            BCryptHashData(hHash, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0) == 0 &&
            BCryptFinishHash(hHash, digest, sizeof(digest), 0) == 0)
        {
            static constexpr wchar_t kHex[] = L"0123456789abcdef";
            hex.reserve(64);
            for (BYTE b : digest)
            {
                hex.push_back(kHex[(b >> 4) & 0x0F]);
                hex.push_back(kHex[b & 0x0F]);
            }
        }

        if (hHash) BCryptDestroyHash(hHash);
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return hex;
    }

    bool ExtractVerifiedLzmsPayload(
        HINSTANCE inst,
        UINT resId,
        const wchar_t* expectedSha256,
        const std::wstring& destPath,
        std::wstring& outError)
    {
        HRSRC hr = FindResourceW(inst, MAKEINTRESOURCEW(resId), RT_RCDATA);
        if (!hr)
        {
            outError = L"Embedded payload resource missing (ID " + std::to_wstring(resId) + L").";
            return false;
        }
        HGLOBAL hg = LoadResource(inst, hr);
        const DWORD compSize = SizeofResource(inst, hr);
        const auto* compPtr = hg ? static_cast<const BYTE*>(LockResource(hg)) : nullptr;
        if (!compPtr || compSize == 0)
        {
            outError = L"Failed reading embedded payload resource (ID " + std::to_wstring(resId) + L").";
            return false;
        }

        std::vector<BYTE> raw;
        if (!DecompressLzmsBuffer(compPtr, compSize, raw) || raw.empty())
        {
            outError = L"Failed decompressing LZMS payload -> " + destPath;
            return false;
        }

        const std::wstring actualHash = ComputeSha256Hex(raw.data(), raw.size());
        if (_wcsicmp(actualHash.c_str(), expectedSha256) != 0)
        {
            outError = L"SHA-256 verification failed for extracted payload -> " + destPath;
            return false;
        }

        // Clean any leftover .old files from earlier hot-upgrades
        const size_t slash = destPath.find_last_of(L"\\/");
        const std::wstring destDir = (slash != std::wstring::npos) ? destPath.substr(0, slash + 1) : L"";
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((destPath + L".old*").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE)
        {
            do
            {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
                    DeleteFileW((destDir + fd.cFileName).c_str());
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }

        const std::wstring tmpPath = destPath + L".tmp";
        HANDLE f = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE)
        {
            outError = L"Cannot write file (check folder permissions): " + destPath;
            return false;
        }

        DWORD written = 0;
        const BOOL writeOk = WriteFile(f, raw.data(), static_cast<DWORD>(raw.size()), &written, nullptr) &&
            written == static_cast<DWORD>(raw.size());
        FlushFileBuffers(f);
        CloseHandle(f);

        bool replaced = writeOk && MoveFileExW(tmpPath.c_str(), destPath.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (!replaced && writeOk && FileExists(destPath))
        {
            const std::wstring oldPath = destPath + L".old." + std::to_wstring(GetTickCount64());
            if (MoveFileExW(destPath.c_str(), oldPath.c_str(), MOVEFILE_REPLACE_EXISTING))
            {
                if (!DeleteFileW(oldPath.c_str()))
                    MoveFileExW(oldPath.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
                replaced = MoveFileExW(tmpPath.c_str(), destPath.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
            }
        }
        if (!replaced)
        {
            DeleteFileW(tmpPath.c_str());
            outError = L"File is locked and could not be replaced: " + destPath;
            return false;
        }
        return true;
    }

    void StopRunningWinRingsHost(const std::wstring& installDir)
    {
        (void)installDir;
        if (const UINT wakeMsg = RegisterWindowMessageW(L"WinRings.Tray.Wake.v1"))
        {
            if (HWND trayHwnd = FindWindowW(L"WinRings.Tray.Window.v1", nullptr))
                PostMessageW(trayHwnd, wakeMsg, 2, 0);
        }

        if (const UINT ctrlMsg = RegisterWindowMessageW(WINRINGS_HOST_CONTROL_MESSAGE_W))
        {
            if (HWND hostHwnd = FindWindowW(WINRINGS_HOST_WINDOW_CLASS_W, WINRINGS_HOST_WINDOW_TITLE_W))
                PostMessageW(hostHwnd, ctrlMsg, 2 /* WINRINGS_HOST_CTRL_EXIT */, 0);
        }

        bool anyRemaining = false;
        for (int attempt = 0; attempt < 15; ++attempt)
        {
            anyRemaining = false;
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap != INVALID_HANDLE_VALUE)
            {
                PROCESSENTRY32W pe{ sizeof(pe) };
                for (BOOL more = Process32FirstW(snap, &pe); more; more = Process32NextW(snap, &pe))
                {
                    if (_wcsicmp(pe.szExeFile, WINRINGS_HOST_FILENAME_W) == 0 ||
                        _wcsicmp(pe.szExeFile, kLegacyToolsFilename) == 0)
                    {
                        anyRemaining = true;
                        break;
                    }
                }
                CloseHandle(snap);
            }
            if (!anyRemaining)
                break;
            Sleep(40);
        }

        if (anyRemaining)
        {
            const DWORD selfPid = GetCurrentProcessId();
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap != INVALID_HANDLE_VALUE)
            {
                PROCESSENTRY32W pe{ sizeof(pe) };
                for (BOOL more = Process32FirstW(snap, &pe); more; more = Process32NextW(snap, &pe))
                {
                    if (pe.th32ProcessID == selfPid)
                        continue;
                    if (_wcsicmp(pe.szExeFile, WINRINGS_HOST_FILENAME_W) == 0 ||
                        _wcsicmp(pe.szExeFile, kLegacyToolsFilename) == 0)
                    {
                        if (HANDLE proc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID))
                        {
                            TerminateProcess(proc, 0);
                            WaitForSingleObject(proc, 500);
                            CloseHandle(proc);
                        }
                    }
                }
                CloseHandle(snap);
            }
        }
    }

    void RestartExplorerCleanly()
    {
        std::vector<DWORD> pids;
        if (HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); snap != INVALID_HANDLE_VALUE)
        {
            PROCESSENTRY32W pe{ sizeof(pe) };
            for (BOOL more = Process32FirstW(snap, &pe); more; more = Process32NextW(snap, &pe))
            {
                if (_wcsicmp(pe.szExeFile, L"explorer.exe") == 0)
                    pids.push_back(pe.th32ProcessID);
            }
            CloseHandle(snap);
        }

        for (DWORD pid : pids)
        {
            if (HANDLE p = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid))
            {
                TerminateProcess(p, 0);
                WaitForSingleObject(p, 1000);
                CloseHandle(p);
            }
        }

        // Briefly check whether Windows Shell auto-restarted; otherwise launch immediately.
        bool explorerRunning = false;
        for (int i = 0; i < 5; ++i)
        {
            if (FindWindowW(L"Shell_TrayWnd", nullptr) != nullptr)
            {
                explorerRunning = true;
                break;
            }
            Sleep(50);
        }
        if (!explorerRunning)
        {
            wchar_t winDir[MAX_PATH]{};
            GetWindowsDirectoryW(winDir, _countof(winDir));
            const std::wstring expPath = std::wstring(winDir) + L"\\explorer.exe";
            STARTUPINFOW si{ sizeof(si) };
            PROCESS_INFORMATION pi{};
            std::vector<wchar_t> cmd(expPath.begin(), expPath.end());
            cmd.push_back(L'\0');
            if (CreateProcessW(expPath.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                0, nullptr, nullptr, &si, &pi))
            {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
            for (int i = 0; i < 15; ++i)
            {
                if (FindWindowW(L"Shell_TrayWnd", nullptr) != nullptr)
                    break;
                Sleep(100);
            }
        }
    }

    bool DeleteDirectoryTreeSafe(const std::wstring& dirPath, bool& outScheduledReboot)
    {
        if (!IsSafeInstallDirPath(dirPath) || !DirExists(dirPath))
            return true;

        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((dirPath + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                    continue;
                const std::wstring child = dirPath + L"\\" + fd.cFileName;
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
                {
                    DeleteDirectoryTreeSafe(child, outScheduledReboot);
                }
                else
                {
                    SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
                    if (!DeleteFileW(child.c_str()))
                    {
                        MoveFileExW(child.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
                        outScheduledReboot = true;
                    }
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }

        if (!RemoveDirectoryW(dirPath.c_str()))
        {
            MoveFileExW(dirPath.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            outScheduledReboot = true;
            return false;
        }
        return true;
    }

    void CleanLegacyV1Installs(const std::wstring& currentInstallDir, bool& outScheduledReboot)
    {
        const std::wstring legacyRoot = ResolveLegacyInstallRoot(GetKnownFolderPath(FOLDERID_LocalAppData));
        if (!DirExists(legacyRoot) || PathsEqualCaseInsensitive(legacyRoot, currentInstallDir))
            return;

        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((legacyRoot + L"\\v*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                    wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0)
                {
                    const std::wstring legDir = legacyRoot + L"\\" + fd.cFileName;
                    if (!PathsEqualCaseInsensitive(legDir, currentInstallDir))
                        DeleteDirectoryTreeSafe(legDir, outScheduledReboot);
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        RemoveDirectoryW(legacyRoot.c_str()); // Removes only if empty
    }

    bool CreateShortcutLink(const std::wstring& lnkPath, const std::wstring& targetExe, const std::wstring& args)
    {
        ComPtr<IShellLinkW> link;
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(link.ReleaseAndGetAddressOf()))))
            return false;

        link->SetPath(targetExe.c_str());
        if (!args.empty())
            link->SetArguments(args.c_str());
        const size_t slash = targetExe.find_last_of(L"\\/");
        if (slash != std::wstring::npos)
            link->SetWorkingDirectory(targetExe.substr(0, slash).c_str());
        link->SetDescription(L"WinRings Radial Switcher");
        link->SetIconLocation(targetExe.c_str(), 0);

        ComPtr<IPersistFile> pf;
        if (FAILED(link.As(&pf)))
            return false;
        return SUCCEEDED(pf->Save(lnkPath.c_str(), TRUE));
    }

    std::wstring GetStartMenuShortcutPath()
    {
        const std::wstring programs = GetKnownFolderPath(FOLDERID_Programs);
        return programs.empty() ? L"" : (programs + L"\\WinRings.lnk");
    }

    std::wstring GetDesktopShortcutPath()
    {
        const std::wstring desktop = GetKnownFolderPath(FOLDERID_Desktop);
        return desktop.empty() ? L"" : (desktop + L"\\WinRings.lnk");
    }

    void ConfigureStartupRegistry(const std::wstring& hostExe, bool enable)
    {
        if (enable)
        {
            HKEY runKey = nullptr;
            if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunRegSubkey, 0, nullptr, 0,
                KEY_SET_VALUE, nullptr, &runKey, nullptr) == ERROR_SUCCESS)
            {
                const std::wstring cmd = L"\"" + hostExe + L"\"";
                RegSetValueExW(runKey, WINRINGS_PRODUCT_NAME_W, 0, REG_SZ,
                    reinterpret_cast<const BYTE*>(cmd.c_str()),
                    static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
                RegDeleteValueW(runKey, L"WinRingsTray");
                RegCloseKey(runKey);
            }
            // Clear any disabled Task Manager StartupApproved override so Windows honors auto-start
            HKEY appKey = nullptr;
            if (RegCreateKeyExW(HKEY_CURRENT_USER, kStartupApprovedSubkey, 0, nullptr, 0,
                KEY_SET_VALUE, nullptr, &appKey, nullptr) == ERROR_SUCCESS)
            {
                const BYTE enabledBlob[12] = { 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
                RegSetValueExW(appKey, WINRINGS_PRODUCT_NAME_W, 0, REG_BINARY, enabledBlob, sizeof(enabledBlob));
                RegDeleteValueW(appKey, L"WinRingsTray");
                RegCloseKey(appKey);
            }
        }
        else
        {
            HKEY runKey = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegSubkey, 0, KEY_SET_VALUE, &runKey) == ERROR_SUCCESS)
            {
                RegDeleteValueW(runKey, WINRINGS_PRODUCT_NAME_W);
                RegDeleteValueW(runKey, L"WinRingsTray");
                RegCloseKey(runKey);
            }
            HKEY appKey = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, kStartupApprovedSubkey, 0, KEY_SET_VALUE, &appKey) == ERROR_SUCCESS)
            {
                RegDeleteValueW(appKey, WINRINGS_PRODUCT_NAME_W);
                RegDeleteValueW(appKey, L"WinRingsTray");
                RegCloseKey(appKey);
            }
        }
    }

    bool WriteWindowsRegistration(const std::wstring& installDir, bool addStartup, uint64_t installedBytes)
    {
        const std::wstring hostExe = installDir + L"\\" + WINRINGS_HOST_FILENAME_W;
        const std::wstring setupExe = installDir + L"\\" + WINRINGS_SETUP_FILENAME_W;

        ConfigureStartupRegistry(hostExe, addStartup);

        // App Paths registration so "WinRingsHost" resolves cleanly from Run/Shell
        {
            HKEY apKey = nullptr;
            if (RegCreateKeyExW(HKEY_CURRENT_USER, kAppPathsRegSubkey, 0, nullptr, 0,
                KEY_SET_VALUE, nullptr, &apKey, nullptr) == ERROR_SUCCESS)
            {
                RegSetValueExW(apKey, nullptr, 0, REG_SZ,
                    reinterpret_cast<const BYTE*>(hostExe.c_str()),
                    static_cast<DWORD>((hostExe.size() + 1) * sizeof(wchar_t)));
                RegSetValueExW(apKey, L"Path", 0, REG_SZ,
                    reinterpret_cast<const BYTE*>(installDir.c_str()),
                    static_cast<DWORD>((installDir.size() + 1) * sizeof(wchar_t)));
                RegCloseKey(apKey);
            }
        }

        // Windows Settings -> Apps -> Installed apps registration
        HKEY uninstKey = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kUninstallRegSubkey, 0, nullptr, 0,
            KEY_SET_VALUE, nullptr, &uninstKey, nullptr) != ERROR_SUCCESS)
        {
            return false;
        }

        auto setStr = [&](const wchar_t* name, const std::wstring& val) {
            RegSetValueExW(uninstKey, name, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(val.c_str()),
                static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
        };
        auto setDword = [&](const wchar_t* name, DWORD val) {
            RegSetValueExW(uninstKey, name, 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&val), sizeof(val));
        };

        SYSTEMTIME st{};
        GetLocalTime(&st);

        setStr(L"DisplayName", L"WinRings");
        setStr(L"DisplayVersion", WINRINGS_PRODUCT_VERSION_SHORT_W);
        setStr(L"Publisher", L"WinRings");
        setStr(L"InstallLocation", installDir);
        setStr(L"InstallDate", FormatInstallDateYyyymmdd(st.wYear, st.wMonth, st.wDay));
        setStr(L"DisplayIcon", hostExe + L",0");
        setStr(L"UninstallString", L"\"" + setupExe + L"\" --uninstall");
        setStr(L"QuietUninstallString", L"\"" + setupExe + L"\" --uninstall --silent");
        setDword(L"EstimatedSize", ComputeEstimatedSizeKb(installedBytes));
        setDword(L"NoModify", 1);
        setDword(L"NoRepair", 0);
        RegCloseKey(uninstKey);
        return true;
    }

    void SpawnWinRingsHost(const std::wstring& installDir, const std::wstring& args)
    {
        const std::wstring exePath = installDir + L"\\" + WINRINGS_HOST_FILENAME_W;
        if (!FileExists(exePath))
            return;
        STARTUPINFOW si{ sizeof(si) };
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + exePath + L"\"" + (args.empty() ? L"" : (L" " + args));
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(L'\0');
        if (CreateProcessW(exePath.c_str(), buf.data(), nullptr, nullptr, FALSE,
            0, nullptr, installDir.c_str(), &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }

    using ProgressCb = std::function<void(int pct, const std::wstring& stepText)>;

    struct InstallRequest
    {
        HINSTANCE instance = nullptr;
        std::wstring installDir;
        bool addStartup = true;
        bool createDesktopShortcut = false;
        bool launchAfter = true;
        bool restartExplorerIfLoaded = false;
    };

    bool PerformInstall(const InstallRequest& req, const ProgressCb& progress, std::wstring& outMessage)
    {
        auto emit = [&](int pct, const wchar_t* text) {
            if (progress)
                progress(pct, text);
        };

        const std::wstring installDir = NormalizeDirPath(req.installDir);
        if (!IsSafeInstallDirPath(installDir))
        {
            outMessage = L"Invalid installation folder selected:\n" + installDir;
            return false;
        }

        emit(10, L"Stopping running WinRings processes\u2026");
        StopRunningWinRingsHost(installDir);

        const bool dllLoaded = IsWinRingsShellLoadedInExplorer();

        emit(24, L"Preparing installation folder\u2026");
        const int dirRes = SHCreateDirectoryExW(nullptr, installDir.c_str(), nullptr);
        if (dirRes != ERROR_SUCCESS && dirRes != ERROR_ALREADY_EXISTS && dirRes != ERROR_FILE_EXISTS && !DirExists(installDir))
        {
            outMessage = L"Could not create installation directory:\n" + installDir;
            return false;
        }

        // Rename any in-use WinRingsShell.dll aside while Explorer is still running so extraction,
        // registry updates, and COM shortcut creation never stall against a dead shell.
        const std::wstring shellDllPath = installDir + L"\\" + WINRINGS_SHELL_FILENAME_W;
        std::wstring movedOldDllPath;
        if (FileExists(shellDllPath))
        {
            const std::wstring candidateOld = shellDllPath + L".old";
            if (MoveFileExW(shellDllPath.c_str(), candidateOld.c_str(), MOVEFILE_REPLACE_EXISTING))
            {
                movedOldDllPath = candidateOld;
            }
            else if (dllLoaded)
            {
                const std::wstring uniqueOld = shellDllPath + L".old." + std::to_wstring(GetTickCount64());
                if (MoveFileExW(shellDllPath.c_str(), uniqueOld.c_str(), MOVEFILE_REPLACE_EXISTING))
                    movedOldDllPath = uniqueOld;
            }
        }

        std::wstring err;
        emit(42, L"Decompressing & verifying WinRingsHost.exe\u2026");
        if (!ExtractVerifiedLzmsPayload(req.instance, IDR_PAYLOAD_HOST, kHashWinRingsHost,
                installDir + L"\\" + WINRINGS_HOST_FILENAME_W, err))
        {
            if (!movedOldDllPath.empty() && !FileExists(shellDllPath))
                MoveFileExW(movedOldDllPath.c_str(), shellDllPath.c_str(), MOVEFILE_REPLACE_EXISTING);
            outMessage = err;
            return false;
        }

        emit(58, L"Decompressing & verifying WinRingsShell.dll\u2026");
        if (!ExtractVerifiedLzmsPayload(req.instance, IDR_PAYLOAD_SHELL, kHashWinRingsShell,
                shellDllPath, err))
        {
            if (!movedOldDllPath.empty() && !FileExists(shellDllPath))
                MoveFileExW(movedOldDllPath.c_str(), shellDllPath.c_str(), MOVEFILE_REPLACE_EXISTING);
            outMessage = err;
            return false;
        }

        DeleteFileW((installDir + L"\\" + kLegacyToolsFilename).c_str());

        emit(72, L"Installing uninstaller & cleaning old v1 folders\u2026");
        uint64_t totalBytes = kSizeWinRingsHost + kSizeWinRingsShell;
        const std::wstring selfPath = GetSelfExePath();
        const std::wstring installedSetup = installDir + L"\\" + WINRINGS_SETUP_FILENAME_W;
        if (!selfPath.empty() && !PathsEqualCaseInsensitive(selfPath, installedSetup))
        {
            CopyFileW(selfPath.c_str(), installedSetup.c_str(), FALSE);
        }
        WIN32_FILE_ATTRIBUTE_DATA setupAttr{};
        if (GetFileAttributesExW(installedSetup.c_str(), GetFileExInfoStandard, &setupAttr))
            totalBytes += (static_cast<uint64_t>(setupAttr.nFileSizeHigh) << 32) | setupAttr.nFileSizeLow;

        bool legacyReboot = false;
        CleanLegacyV1Installs(installDir, legacyReboot);

        emit(84, L"Registering WinRings with Windows & creating shortcuts\u2026");
        WriteWindowsRegistration(installDir, req.addStartup, totalBytes);
        RegDeleteTreeW(HKEY_CURRENT_USER, WINRINGS_HOST_SAFETY_REGISTRY_W);

        const std::wstring hostExe = installDir + L"\\" + WINRINGS_HOST_FILENAME_W;
        const std::wstring smLink = GetStartMenuShortcutPath();
        if (!smLink.empty())
            CreateShortcutLink(smLink, hostExe, L"--open");

        const std::wstring dtLink = GetDesktopShortcutPath();
        if (!dtLink.empty())
        {
            if (req.createDesktopShortcut)
                CreateShortcutLink(dtLink, hostExe, L"--open");
            else
                DeleteFileW(dtLink.c_str());
        }

        if (dllLoaded && req.restartExplorerIfLoaded)
        {
            emit(92, L"Refreshing Windows Explorer to activate updated shell DLL\u2026");
            RestartExplorerCleanly();
        }
        if (!movedOldDllPath.empty() && !DeleteFileW(movedOldDllPath.c_str()))
            MoveFileExW(movedOldDllPath.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);

        if (req.launchAfter)
        {
            emit(96, L"Launching WinRings\u2026");
            SpawnWinRingsHost(installDir, L"");
        }

        emit(100, L"Installation complete!");
        outMessage = L"WinRings v" WINRINGS_PRODUCT_VERSION_SHORT_W L" is installed in:\n" + installDir;
        if (dllLoaded && !req.restartExplorerIfLoaded)
            outMessage += L"\nSign out and back in (or restart Explorer) to activate the updated shell DLL.";
        return true;
    }

    struct UninstallRequest
    {
        std::wstring installDir;
        bool removeUserData = false;
        bool restartExplorerIfLoaded = false;
    };

    bool PerformUninstall(const UninstallRequest& req, const ProgressCb& progress, std::wstring& outMessage)
    {
        auto emit = [&](int pct, const wchar_t* text) {
            if (progress)
                progress(pct, text);
        };

        const std::wstring installDir = NormalizeDirPath(req.installDir);

        emit(15, L"Stopping WinRings\u2026");
        StopRunningWinRingsHost(installDir);

        const bool dllLoaded = IsWinRingsShellLoadedInExplorer();
        if (dllLoaded && req.restartExplorerIfLoaded)
        {
            emit(35, L"Refreshing Windows Explorer to release WinRingsShell.dll\u2026");
            RestartExplorerCleanly();
        }

        emit(55, L"Removing Windows registration & shortcuts\u2026");
        ConfigureStartupRegistry(L"", false);
        RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallRegSubkey);
        RegDeleteTreeW(HKEY_CURRENT_USER, kAppPathsRegSubkey);
        RegDeleteTreeW(HKEY_CURRENT_USER, WINRINGS_HOST_SAFETY_REGISTRY_W);

        const std::wstring smLink = GetStartMenuShortcutPath();
        if (!smLink.empty())
            DeleteFileW(smLink.c_str());
        const std::wstring dtLink = GetDesktopShortcutPath();
        if (!dtLink.empty())
            DeleteFileW(dtLink.c_str());

        bool scheduledReboot = false;
        emit(75, L"Removing application files\u2026");
        if (IsSafeInstallDirPath(installDir) && DirExists(installDir))
            DeleteDirectoryTreeSafe(installDir, scheduledReboot);
        CleanLegacyV1Installs(L"", scheduledReboot);

        if (req.removeUserData)
        {
            emit(88, L"Removing saved settings & profiles\u2026");
            const std::wstring roaming = GetKnownFolderPath(FOLDERID_RoamingAppData);
            if (!roaming.empty())
            {
                const std::wstring dataDir = roaming + L"\\" + WINRINGS_PRODUCT_NAME_W;
                if (IsSafeInstallDirPath(dataDir) && DirExists(dataDir))
                    DeleteDirectoryTreeSafe(dataDir, scheduledReboot);
            }
        }

        emit(100, L"WinRings has been uninstalled.");
        outMessage = L"WinRings was cleanly removed from this PC.";
        if (!req.removeUserData)
            outMessage += L"\nYour settings and profiles in %APPDATA%\\WinRings were preserved.";
        if (scheduledReboot)
            outMessage += L"\nNote: A locked file is scheduled for automatic removal on next sign-in.";
        return true;
    }

    // Stages a copy of WinRingsSetup.exe into %TEMP% and relaunches with --uninstall-worker
    // when invoked from inside the install directory so the install folder can be completely deleted.
    bool RelaunchFromTempForUninstall(const std::wstring& targetInstallDir, const SetupCliOptions& cli)
    {
        wchar_t tempDir[MAX_PATH]{};
        if (GetTempPathW(_countof(tempDir), tempDir) == 0)
            return false;

        const std::wstring selfPath = GetSelfExePath();
        const std::wstring tempExe = NormalizeDirPath(tempDir) + L"\\WinRingsUninst_" +
            std::to_wstring(GetCurrentProcessId()) + L".exe";
        if (!CopyFileW(selfPath.c_str(), tempExe.c_str(), FALSE))
            return false;

        std::wstring cmd = L"\"" + tempExe + L"\" --uninstall-worker --target=\"" + targetInstallDir + L"\"";
        if (cli.silent) cmd += L" --silent";
        if (cli.removeData) cmd += L" --remove-data";
        if (cli.restartExplorer) cmd += L" --restart-explorer";

        STARTUPINFOW si{ sizeof(si) };
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(L'\0');
        if (!CreateProcessW(tempExe.c_str(), buf.data(), nullptr, nullptr, FALSE,
            0, nullptr, tempDir, &si, &pi))
        {
            DeleteFileW(tempExe.c_str());
            return false;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }

    void ScheduleTempSelfDelete()
    {
        const std::wstring self = GetSelfExePath();
        if (self.empty())
            return;
        MoveFileExW(self.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        wchar_t sysDir[MAX_PATH]{};
        GetSystemDirectoryW(sysDir, _countof(sysDir));
        const std::wstring cmdExe = std::wstring(sysDir) + L"\\cmd.exe";
        std::wstring args = L"\"" + cmdExe + L"\" /c ping 127.0.0.1 -n 2 >nul & del /f /q \"" + self + L"\"";
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> buf(args.begin(), args.end());
        buf.push_back(L'\0');
        if (CreateProcessW(cmdExe.c_str(), buf.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }

    bool BrowseForInstallFolder(HWND owner, const std::wstring& currentDir, std::wstring& outDir)
    {
        ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(dlg.ReleaseAndGetAddressOf()))))
            return false;

        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        dlg->SetTitle(L"Choose WinRings Installation Folder");

        if (!currentDir.empty())
        {
            ComPtr<IShellItem> initFolder;
            if (SUCCEEDED(SHCreateItemFromParsingName(currentDir.c_str(), nullptr,
                IID_PPV_ARGS(initFolder.ReleaseAndGetAddressOf()))))
            {
                dlg->SetFolder(initFolder.Get());
            }
        }

        if (FAILED(dlg->Show(owner)))
            return false;

        ComPtr<IShellItem> item;
        if (FAILED(dlg->GetResult(item.ReleaseAndGetAddressOf())) || !item)
            return false;

        PWSTR raw = nullptr;
        if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw)
            return false;

        std::wstring chosen = NormalizeDirPath(raw);
        CoTaskMemFree(raw);

        // Append \WinRings if user picked a generic parent folder like D:\Apps
        const size_t slash = chosen.find_last_of(L'\\');
        const std::wstring leaf = (slash != std::wstring::npos) ? chosen.substr(slash + 1) : chosen;
        if (_wcsicmp(leaf.c_str(), L"WinRings") != 0)
            chosen += L"\\WinRings";

        if (!IsSafeInstallDirPath(chosen))
            return false;
        outDir = std::move(chosen);
        return true;
    }

    // -------------------------------------------------------------------------
    // Modern Direct2D Dark Fluent Installer Window
    // -------------------------------------------------------------------------
    enum class UiPhase
    {
        Ready,
        Working,
        Finished
    };

    struct SetupLayout
    {
        HitRect browseBtn{ 434.0f, 114.0f, 504.0f, 140.0f };
        HitRect optRow[4]{};
        int optCount = 0;
        HitRect primaryBtn{ 364.0f, 366.0f, 514.0f, 400.0f };
        HitRect secondaryBtn{ 238.0f, 366.0f, 354.0f, 400.0f };
        HitRect cancelBtn{ 26.0f, 366.0f, 126.0f, 400.0f };
    };

    struct SetupApp
    {
        HINSTANCE instance = nullptr;
        HWND hwnd = nullptr;
        float dpiScale = 1.0f;

        ExistingInstallInfo existing{};
        SetupMode mode = SetupMode::Install;
        UiPhase phase = UiPhase::Ready;
        bool isTempWorker = false;
        bool opSucceeded = false;

        std::wstring installDir;
        bool optStartup = true;
        bool optDesktop = false;
        bool optLaunch = true;
        bool optRestartExplorer = false;
        bool optRemoveData = false;

        int progressPct = 0;
        std::wstring statusText;
        std::wstring resultMessage;
        std::mutex stateMutex;
        std::thread workerThread;

        int hoverBtn = -1; // 0=browse, 1=primary, 2=secondary, 3=cancel

        ComPtr<ID2D1Factory> d2dFactory;
        ComPtr<ID2D1HwndRenderTarget> rt;
        ComPtr<IDWriteFactory> dwFactory;
        ComPtr<IDWriteTextFormat> fmtTitle;
        ComPtr<IDWriteTextFormat> fmtSub;
        ComPtr<IDWriteTextFormat> fmtCaption;
        ComPtr<IDWriteTextFormat> fmtBody;
        ComPtr<IDWriteTextFormat> fmtBtn;
        ComPtr<IDWriteTextFormat> fmtSmallCenter;
        ComPtr<IWICImagingFactory> wicFactory;
        ComPtr<ID2D1Bitmap> logoBitmap;

        ~SetupApp()
        {
            if (workerThread.joinable())
                workerThread.join();
        }

        bool CreateResources()
        {
            if (!d2dFactory && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory.ReleaseAndGetAddressOf())))
                return false;
            if (!dwFactory && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dwFactory.ReleaseAndGetAddressOf()))))
                return false;

            auto mkFmt = [&](float sz, DWRITE_FONT_WEIGHT wt, DWRITE_TEXT_ALIGNMENT ha, ComPtr<IDWriteTextFormat>& dst) {
                if (dst) return;
                dwFactory->CreateTextFormat(L"Segoe UI Variable Text", nullptr, wt,
                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, sz, L"en-us", dst.ReleaseAndGetAddressOf());
                if (dst)
                {
                    dst->SetTextAlignment(ha);
                    dst->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                }
            };
            mkFmt(18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, fmtTitle);
            mkFmt(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, fmtSub);
            mkFmt(10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, fmtCaption);
            mkFmt(13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, fmtBody);
            mkFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, fmtBtn);
            mkFmt(11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, fmtSmallCenter);

            if (!rt && hwnd)
            {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                const D2D1_SIZE_U sz = D2D1::SizeU(
                    static_cast<UINT32>((std::max)(1L, rc.right - rc.left)),
                    static_cast<UINT32>((std::max)(1L, rc.bottom - rc.top)));
                D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties();
                rtp.dpiX = 96.0f * dpiScale;
                rtp.dpiY = 96.0f * dpiScale;
                if (FAILED(d2dFactory->CreateHwndRenderTarget(rtp,
                    D2D1::HwndRenderTargetProperties(hwnd, sz), rt.ReleaseAndGetAddressOf())))
                    return false;
            }

            if (rt && !logoBitmap)
                LoadLogoBitmap();
            return rt != nullptr;
        }

        void LoadLogoBitmap()
        {
            HRSRC hr = FindResourceW(instance, MAKEINTRESOURCEW(IDR_SETUP_LOGO), RT_RCDATA);
            if (!hr) return;
            HGLOBAL hg = LoadResource(instance, hr);
            const DWORD sz = SizeofResource(instance, hr);
            const void* ptr = hg ? LockResource(hg) : nullptr;
            if (!ptr || sz == 0) return;

            if (!wicFactory)
            {
                CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                    IID_PPV_ARGS(wicFactory.ReleaseAndGetAddressOf()));
            }
            if (!wicFactory) return;

            ComPtr<IWICStream> stream;
            if (FAILED(wicFactory->CreateStream(stream.ReleaseAndGetAddressOf())) ||
                FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<void*>(ptr)), sz)))
                return;

            ComPtr<IWICBitmapDecoder> dec;
            ComPtr<IWICBitmapFrameDecode> frame;
            ComPtr<IWICFormatConverter> conv;
            if (SUCCEEDED(wicFactory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, dec.ReleaseAndGetAddressOf())) &&
                SUCCEEDED(dec->GetFrame(0, frame.ReleaseAndGetAddressOf())) &&
                SUCCEEDED(wicFactory->CreateFormatConverter(conv.ReleaseAndGetAddressOf())) &&
                SUCCEEDED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                    nullptr, 0.0f, WICBitmapPaletteTypeCustom)))
            {
                rt->CreateBitmapFromWicBitmap(conv.Get(), nullptr, logoBitmap.ReleaseAndGetAddressOf());
            }
        }

        SetupLayout ComputeLayout() const noexcept
        {
            SetupLayout lo{};
            if (mode == SetupMode::Uninstall)
            {
                lo.optCount = existing.shellDllInExplorer ? 2 : 1;
                for (int i = 0; i < lo.optCount; ++i)
                {
                    const float y = 186.0f + static_cast<float>(i) * 44.0f;
                    lo.optRow[i] = HitRect{ 26.0f, y, 514.0f, y + 44.0f };
                }
            }
            else
            {
                lo.optCount = existing.shellDllInExplorer ? 4 : 3;
                const float rowH = (lo.optCount == 4) ? 38.0f : 44.0f;
                for (int i = 0; i < lo.optCount; ++i)
                {
                    const float y = 182.0f + static_cast<float>(i) * rowH;
                    lo.optRow[i] = HitRect{ 26.0f, y, 514.0f, y + rowH };
                }
            }
            return lo;
        }

        void DrawToggle(float x, float y, bool on, D2D1_COLOR_F accent)
        {
            ComPtr<ID2D1SolidColorBrush> br;
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x, y, x + 36.0f, y + 19.0f), 9.5f, 9.5f);
            rt->CreateSolidColorBrush(on ? accent : RgbF(54, 54, 64), br.ReleaseAndGetAddressOf());
            if (br) rt->FillRoundedRectangle(rr, br.Get());
            if (!on)
            {
                rt->CreateSolidColorBrush(RgbF(82, 84, 96), br.ReleaseAndGetAddressOf());
                if (br) rt->DrawRoundedRectangle(rr, br.Get(), 1.0f);
            }
            rt->CreateSolidColorBrush(RgbF(250, 250, 252), br.ReleaseAndGetAddressOf());
            const float kx = on ? (x + 26.5f) : (x + 9.5f);
            if (br) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, y + 9.5f), 6.2f, 6.2f), br.Get());
        }

        void DrawButton(const HitRect& rc, const wchar_t* label, bool primary, bool danger, bool hovered)
        {
            ComPtr<ID2D1SolidColorBrush> br;
            D2D1_COLOR_F fill = primary
                ? (danger ? (hovered ? RgbF(220, 58, 70) : RgbF(196, 46, 58))
                          : (hovered ? RgbF(24, 146, 242) : RgbF(12, 132, 228)))
                : (hovered ? RgbF(52, 53, 64) : RgbF(38, 39, 48));
            D2D1_COLOR_F border = primary
                ? (danger ? RgbF(236, 92, 102) : RgbF(68, 166, 246))
                : (hovered ? RgbF(84, 86, 102) : RgbF(58, 60, 72));
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc.ToD2D(), 7.0f, 7.0f);
            rt->CreateSolidColorBrush(fill, br.ReleaseAndGetAddressOf());
            if (br) rt->FillRoundedRectangle(rr, br.Get());
            rt->CreateSolidColorBrush(border, br.ReleaseAndGetAddressOf());
            if (br) rt->DrawRoundedRectangle(rr, br.Get(), 1.0f);
            if (fmtBtn)
            {
                rt->CreateSolidColorBrush(primary ? RgbF(252, 252, 255) : RgbF(224, 226, 234), br.ReleaseAndGetAddressOf());
                if (br) rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fmtBtn.Get(), rc.ToD2D(), br.Get());
            }
        }

        void Render()
        {
            if (!CreateResources())
                return;

            auto mk = [&](D2D1_COLOR_F c) {
                ComPtr<ID2D1SolidColorBrush> b;
                rt->CreateSolidColorBrush(c, b.GetAddressOf());
                return b;
            };

            const D2D1_COLOR_F accent = RgbF(12, 132, 228);
            const SetupLayout lo = ComputeLayout();

            rt->BeginDraw();
            rt->Clear(RgbF(22, 22, 26));

            // Header bar with WinRings logo + version pill
            if (auto b = mk(RgbF(27, 27, 32)))
                rt->FillRectangle(D2D1::RectF(0.0f, 0.0f, kWinDipW, 74.0f), b.Get());
            if (auto b = mk(RgbF(44, 44, 54)))
                rt->DrawLine(D2D1::Point2F(0.0f, 74.0f), D2D1::Point2F(kWinDipW, 74.0f), b.Get(), 1.0f);

            if (logoBitmap)
            {
                const D2D1_SIZE_F bmpSz = logoBitmap->GetSize();
                const float drawH = 44.0f;
                const float drawW = (bmpSz.height > 1.0f) ? (drawH * (bmpSz.width / bmpSz.height)) : 120.0f;
                rt->DrawBitmap(logoBitmap.Get(), D2D1::RectF(24.0f, 15.0f, 24.0f + drawW, 15.0f + drawH),
                    1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
            else if (fmtTitle)
            {
                if (auto b = mk(RgbF(240, 242, 250)))
                    rt->DrawTextW(L"WinRings", 8, fmtTitle.Get(), D2D1::RectF(24.0f, 18.0f, 200.0f, 54.0f), b.Get());
            }

            // Version & Mode pill on top-right
            const wchar_t* modeBadge = (mode == SetupMode::Uninstall)
                ? L"Uninstall"
                : (existing.found ? L"Update  \u00B7  v" WINRINGS_PRODUCT_VERSION_SHORT_W
                                  : L"Installer  \u00B7  v" WINRINGS_PRODUCT_VERSION_SHORT_W);
            const D2D1_RECT_F pillRc = D2D1::RectF(366.0f, 24.0f, 514.0f, 50.0f);
            const D2D1_ROUNDED_RECT pillRr = D2D1::RoundedRect(pillRc, 6.0f, 6.0f);
            if (auto b = mk(RgbF(35, 37, 46))) rt->FillRoundedRectangle(pillRr, b.Get());
            if (auto b = mk(RgbF(56, 60, 74))) rt->DrawRoundedRectangle(pillRr, b.Get(), 1.0f);
            if (fmtSmallCenter)
            {
                if (auto b = mk(RgbF(212, 218, 232)))
                    rt->DrawTextW(modeBadge, static_cast<UINT32>(wcslen(modeBadge)), fmtSmallCenter.Get(), pillRc, b.Get());
            }

            if (phase == UiPhase::Ready)
            {
                if (mode != SetupMode::Uninstall)
                {
                    if (fmtCaption)
                    {
                        if (auto b = mk(RgbF(146, 148, 162)))
                            rt->DrawTextW(L"INSTALL LOCATION", 16, fmtCaption.Get(), D2D1::RectF(28.0f, 88.0f, 300.0f, 104.0f), b.Get());
                    }
                    const D2D1_ROUNDED_RECT locCard = D2D1::RoundedRect(D2D1::RectF(26.0f, 106.0f, 514.0f, 148.0f), 9.0f, 9.0f);
                    if (auto b = mk(RgbF(29, 29, 35))) rt->FillRoundedRectangle(locCard, b.Get());
                    if (auto b = mk(RgbF(46, 47, 56))) rt->DrawRoundedRectangle(locCard, b.Get(), 1.0f);

                    if (fmtBody)
                    {
                        if (auto b = mk(RgbF(228, 230, 238)))
                            rt->DrawTextW(installDir.c_str(), static_cast<UINT32>(installDir.size()), fmtBody.Get(),
                                D2D1::RectF(38.0f, 110.0f, 426.0f, 144.0f), b.Get());
                    }
                    DrawButton(lo.browseBtn, L"Browse", false, false, hoverBtn == 0);

                    if (fmtCaption)
                    {
                        if (auto b = mk(RgbF(146, 148, 162)))
                            rt->DrawTextW(L"OPTIONS", 7, fmtCaption.Get(), D2D1::RectF(28.0f, 162.0f, 300.0f, 178.0f), b.Get());
                    }
                    const float cardBot = lo.optRow[lo.optCount - 1].b;
                    const D2D1_ROUNDED_RECT optCard = D2D1::RoundedRect(D2D1::RectF(26.0f, 182.0f, 514.0f, cardBot), 9.0f, 9.0f);
                    if (auto b = mk(RgbF(29, 29, 35))) rt->FillRoundedRectangle(optCard, b.Get());
                    if (auto b = mk(RgbF(46, 47, 56))) rt->DrawRoundedRectangle(optCard, b.Get(), 1.0f);

                    const wchar_t* labels[4] = {
                        L"Start WinRings automatically at sign-in",
                        L"Create Desktop shortcut",
                        L"Launch WinRings after installation",
                        L"Refresh Windows Explorer now to activate update"
                    };
                    const bool vals[4] = { optStartup, optDesktop, optLaunch, optRestartExplorer };
                    for (int i = 0; i < lo.optCount; ++i)
                    {
                        const HitRect& rr = lo.optRow[i];
                        if (i > 0)
                        {
                            if (auto b = mk(RgbF(42, 43, 52)))
                                rt->DrawLine(D2D1::Point2F(rr.l + 12.0f, rr.t), D2D1::Point2F(rr.r - 12.0f, rr.t), b.Get(), 1.0f);
                        }
                        if (fmtBody)
                        {
                            if (auto b = mk(RgbF(234, 236, 244)))
                                rt->DrawTextW(labels[i], static_cast<UINT32>(wcslen(labels[i])), fmtBody.Get(),
                                    D2D1::RectF(rr.l + 14.0f, rr.t, rr.r - 60.0f, rr.b), b.Get());
                        }
                        DrawToggle(rr.r - 50.0f, (rr.t + rr.b) * 0.5f - 9.5f, vals[i], accent);
                    }
                }
                else
                {
                    // Uninstall screen
                    if (fmtCaption)
                    {
                        if (auto b = mk(RgbF(146, 148, 162)))
                            rt->DrawTextW(L"UNINSTALL WINRINGS", 18, fmtCaption.Get(), D2D1::RectF(28.0f, 88.0f, 360.0f, 104.0f), b.Get());
                    }
                    const D2D1_ROUNDED_RECT sumCard = D2D1::RoundedRect(D2D1::RectF(26.0f, 106.0f, 514.0f, 168.0f), 9.0f, 9.0f);
                    if (auto b = mk(RgbF(29, 29, 35))) rt->FillRoundedRectangle(sumCard, b.Get());
                    if (auto b = mk(RgbF(46, 47, 56))) rt->DrawRoundedRectangle(sumCard, b.Get(), 1.0f);

                    const std::wstring desc = L"Removes WinRings application files, shortcuts, startup entry, and Windows registration from:\n" + installDir;
                    if (fmtSub)
                    {
                        if (auto b = mk(RgbF(204, 208, 222)))
                            rt->DrawTextW(desc.c_str(), static_cast<UINT32>(desc.size()), fmtSub.Get(),
                                D2D1::RectF(38.0f, 114.0f, 502.0f, 162.0f), b.Get());
                    }

                    const float cardBot = lo.optRow[lo.optCount - 1].b;
                    const D2D1_ROUNDED_RECT optCard = D2D1::RoundedRect(D2D1::RectF(26.0f, 186.0f, 514.0f, cardBot), 9.0f, 9.0f);
                    if (auto b = mk(RgbF(29, 29, 35))) rt->FillRoundedRectangle(optCard, b.Get());
                    if (auto b = mk(RgbF(46, 47, 56))) rt->DrawRoundedRectangle(optCard, b.Get(), 1.0f);

                    const wchar_t* labels[2] = {
                        L"Also delete saved settings & profiles (%APPDATA%\\WinRings)",
                        L"Refresh Windows Explorer now to unload DLL cleanly"
                    };
                    const bool vals[2] = { optRemoveData, optRestartExplorer };
                    for (int i = 0; i < lo.optCount; ++i)
                    {
                        const HitRect& rr = lo.optRow[i];
                        if (i > 0)
                        {
                            if (auto b = mk(RgbF(42, 43, 52)))
                                rt->DrawLine(D2D1::Point2F(rr.l + 12.0f, rr.t), D2D1::Point2F(rr.r - 12.0f, rr.t), b.Get(), 1.0f);
                        }
                        if (fmtBody)
                        {
                            if (auto b = mk(RgbF(234, 236, 244)))
                                rt->DrawTextW(labels[i], static_cast<UINT32>(wcslen(labels[i])), fmtBody.Get(),
                                    D2D1::RectF(rr.l + 14.0f, rr.t, rr.r - 60.0f, rr.b), b.Get());
                        }
                        DrawToggle(rr.r - 50.0f, (rr.t + rr.b) * 0.5f - 9.5f, vals[i], i == 0 ? RgbF(208, 60, 72) : accent);
                    }
                }

                // Bottom action footer divider + buttons
                if (auto b = mk(RgbF(42, 43, 52)))
                    rt->DrawLine(D2D1::Point2F(0.0f, 352.0f), D2D1::Point2F(kWinDipW, 352.0f), b.Get(), 1.0f);

                if (mode == SetupMode::Uninstall)
                {
                    DrawButton(lo.cancelBtn, L"Cancel", false, false, hoverBtn == 3);
                    if (!isTempWorker)
                        DrawButton(lo.secondaryBtn, L"Back", false, false, hoverBtn == 2);
                    DrawButton(lo.primaryBtn, L"Uninstall", true, true, hoverBtn == 1);
                }
                else
                {
                    DrawButton(lo.cancelBtn, L"Close", false, false, hoverBtn == 3);
                    if (existing.found)
                        DrawButton(lo.secondaryBtn, L"Uninstall", false, false, hoverBtn == 2);
                    DrawButton(lo.primaryBtn, existing.found ? L"Update / Repair" : L"Install WinRings",
                        true, false, hoverBtn == 1);
                }
            }
            else if (phase == UiPhase::Working)
            {
                int pct = 0;
                std::wstring step;
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    pct = progressPct;
                    step = statusText;
                }

                const D2D1_ROUNDED_RECT box = D2D1::RoundedRect(D2D1::RectF(26.0f, 118.0f, 514.0f, 280.0f), 10.0f, 10.0f);
                if (auto b = mk(RgbF(29, 29, 35))) rt->FillRoundedRectangle(box, b.Get());
                if (auto b = mk(RgbF(46, 47, 56))) rt->DrawRoundedRectangle(box, b.Get(), 1.0f);

                const wchar_t* heading = (mode == SetupMode::Uninstall) ? L"Uninstalling WinRings\u2026" : L"Installing WinRings\u2026";
                if (fmtTitle)
                {
                    if (auto b = mk(RgbF(242, 244, 250)))
                        rt->DrawTextW(heading, static_cast<UINT32>(wcslen(heading)), fmtTitle.Get(), D2D1::RectF(46.0f, 140.0f, 494.0f, 174.0f), b.Get());
                }
                if (fmtSub)
                {
                    if (auto b = mk(RgbF(168, 172, 188)))
                        rt->DrawTextW(step.c_str(), static_cast<UINT32>(step.size()), fmtSub.Get(), D2D1::RectF(46.0f, 178.0f, 494.0f, 204.0f), b.Get());
                }

                // Progress bar
                const D2D1_RECT_F tr = D2D1::RectF(46.0f, 224.0f, 494.0f, 234.0f);
                if (auto b = mk(RgbF(44, 46, 56))) rt->FillRoundedRectangle(D2D1::RoundedRect(tr, 5.0f, 5.0f), b.Get());
                const float fillW = (tr.right - tr.left) * std::clamp(static_cast<float>(pct) / 100.0f, 0.04f, 1.0f);
                if (auto b = mk(mode == SetupMode::Uninstall ? RgbF(208, 60, 72) : accent))
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tr.left, tr.top, tr.left + fillW, tr.bottom), 5.0f, 5.0f), b.Get());
            }
            else
            {
                // Finished screen
                std::wstring msg;
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    msg = resultMessage;
                }

                const D2D1_ROUNDED_RECT box = D2D1::RoundedRect(D2D1::RectF(26.0f, 102.0f, 514.0f, 326.0f), 10.0f, 10.0f);
                if (auto b = mk(RgbF(29, 29, 35))) rt->FillRoundedRectangle(box, b.Get());
                if (auto b = mk(RgbF(46, 47, 56))) rt->DrawRoundedRectangle(box, b.Get(), 1.0f);

                const D2D1_COLOR_F badgeCol = opSucceeded ? RgbF(36, 201, 122) : RgbF(224, 72, 84);
                if (auto b = mk(D2D1::ColorF(badgeCol.r, badgeCol.g, badgeCol.b, 0.18f)))
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(62.0f, 146.0f), 18.0f, 18.0f), b.Get());
                if (auto b = mk(badgeCol))
                {
                    if (opSucceeded)
                    {
                        rt->DrawLine(D2D1::Point2F(54.0f, 146.0f), D2D1::Point2F(60.0f, 152.0f), b.Get(), 2.4f);
                        rt->DrawLine(D2D1::Point2F(60.0f, 152.0f), D2D1::Point2F(71.0f, 140.0f), b.Get(), 2.4f);
                    }
                    else
                    {
                        rt->DrawLine(D2D1::Point2F(55.0f, 139.0f), D2D1::Point2F(69.0f, 153.0f), b.Get(), 2.4f);
                        rt->DrawLine(D2D1::Point2F(69.0f, 139.0f), D2D1::Point2F(55.0f, 153.0f), b.Get(), 2.4f);
                    }
                }

                const wchar_t* heading = opSucceeded
                    ? (mode == SetupMode::Uninstall ? L"WinRings Uninstalled" : L"WinRings is Ready")
                    : L"Setup Encountered an Error";
                if (fmtTitle)
                {
                    if (auto b = mk(RgbF(244, 246, 252)))
                        rt->DrawTextW(heading, static_cast<UINT32>(wcslen(heading)), fmtTitle.Get(), D2D1::RectF(92.0f, 128.0f, 496.0f, 164.0f), b.Get());
                }
                if (fmtSub)
                {
                    if (auto b = mk(RgbF(196, 200, 214)))
                        rt->DrawTextW(msg.c_str(), static_cast<UINT32>(msg.size()), fmtSub.Get(), D2D1::RectF(46.0f, 182.0f, 496.0f, 308.0f), b.Get());
                }

                if (auto b = mk(RgbF(42, 43, 52)))
                    rt->DrawLine(D2D1::Point2F(0.0f, 352.0f), D2D1::Point2F(kWinDipW, 352.0f), b.Get(), 1.0f);

                if (opSucceeded && mode != SetupMode::Uninstall)
                    DrawButton(lo.secondaryBtn, L"Open Settings", false, false, hoverBtn == 2);
                DrawButton(lo.primaryBtn, L"Finish", true, false, hoverBtn == 1);
            }

            if (rt->EndDraw() == D2DERR_RECREATE_TARGET)
            {
                logoBitmap.Reset();
                rt.Reset();
            }
        }

        void StartWorker()
        {
            if (phase == UiPhase::Working)
                return;

            // If uninstalling from inside the install folder, re-launch from %TEMP% so folder deletes cleanly
            if (mode == SetupMode::Uninstall && !isTempWorker &&
                IsPathInsideDirectory(GetSelfExePath(), installDir))
            {
                SetupCliOptions fwd{};
                fwd.uninstall = true;
                fwd.removeData = optRemoveData;
                fwd.restartExplorer = optRestartExplorer;
                if (RelaunchFromTempForUninstall(installDir, fwd))
                {
                    DestroyWindow(hwnd);
                    return;
                }
            }

            phase = UiPhase::Working;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                progressPct = 5;
                statusText = L"Starting\u2026";
                resultMessage.clear();
            }
            InvalidateRect(hwnd, nullptr, FALSE);

            if (workerThread.joinable())
                workerThread.join();

            const SetupMode runMode = mode;
            const InstallRequest iReq{ instance, installDir, optStartup, optDesktop, optLaunch, optRestartExplorer };
            const UninstallRequest uReq{ installDir, optRemoveData, optRestartExplorer };

            workerThread = std::thread([this, runMode, iReq, uReq]() {
                const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                auto cb = [this](int pct, const std::wstring& txt) {
                    {
                        std::lock_guard<std::mutex> lock(stateMutex);
                        progressPct = pct;
                        statusText = txt;
                    }
                    PostMessageW(hwnd, WM_APP_SETUP_PROGRESS, 0, 0);
                };

                std::wstring msg;
                const bool ok = (runMode == SetupMode::Uninstall)
                    ? PerformUninstall(uReq, cb, msg)
                    : PerformInstall(iReq, cb, msg);
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    resultMessage = std::move(msg);
                    opSucceeded = ok;
                }
                if (SUCCEEDED(hr))
                    CoUninitialize();
                PostMessageW(hwnd, WM_APP_SETUP_DONE, ok ? 1 : 0, 0);
            });
        }

        void HandleClick(float x, float y)
        {
            const SetupLayout lo = ComputeLayout();
            if (phase == UiPhase::Working)
                return;

            if (phase == UiPhase::Finished)
            {
                if (opSucceeded && mode != SetupMode::Uninstall && lo.secondaryBtn.Contains(x, y))
                {
                    SpawnWinRingsHost(installDir, L"--open");
                    DestroyWindow(hwnd);
                    return;
                }
                if (lo.primaryBtn.Contains(x, y))
                    DestroyWindow(hwnd);
                return;
            }

            if (lo.cancelBtn.Contains(x, y))
            {
                DestroyWindow(hwnd);
                return;
            }

            if (mode == SetupMode::Uninstall)
            {
                if (!isTempWorker && lo.secondaryBtn.Contains(x, y))
                {
                    mode = existing.found ? SetupMode::UpdateRepair : SetupMode::Install;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return;
                }
                if (lo.primaryBtn.Contains(x, y))
                {
                    StartWorker();
                    return;
                }
                for (int i = 0; i < lo.optCount; ++i)
                {
                    if (lo.optRow[i].Contains(x, y))
                    {
                        if (i == 0) optRemoveData = !optRemoveData;
                        else optRestartExplorer = !optRestartExplorer;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return;
                    }
                }
                return;
            }

            // Install / Update mode
            if (lo.browseBtn.Contains(x, y))
            {
                std::wstring picked;
                if (BrowseForInstallFolder(hwnd, installDir, picked))
                {
                    installDir = std::move(picked);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return;
            }
            if (existing.found && lo.secondaryBtn.Contains(x, y))
            {
                mode = SetupMode::Uninstall;
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
            }
            if (lo.primaryBtn.Contains(x, y))
            {
                StartWorker();
                return;
            }
            for (int i = 0; i < lo.optCount; ++i)
            {
                if (lo.optRow[i].Contains(x, y))
                {
                    if (i == 0) optStartup = !optStartup;
                    else if (i == 1) optDesktop = !optDesktop;
                    else if (i == 2) optLaunch = !optLaunch;
                    else optRestartExplorer = !optRestartExplorer;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return;
                }
            }
        }

        void UpdateHover(float x, float y)
        {
            const SetupLayout lo = ComputeLayout();
            int next = -1;
            if (phase == UiPhase::Ready)
            {
                if (mode != SetupMode::Uninstall && lo.browseBtn.Contains(x, y)) next = 0;
                else if (lo.primaryBtn.Contains(x, y)) next = 1;
                else if (((mode == SetupMode::Uninstall && !isTempWorker) || (mode != SetupMode::Uninstall && existing.found)) &&
                         lo.secondaryBtn.Contains(x, y)) next = 2;
                else if (lo.cancelBtn.Contains(x, y)) next = 3;
            }
            else if (phase == UiPhase::Finished)
            {
                if (lo.primaryBtn.Contains(x, y)) next = 1;
                else if (opSucceeded && mode != SetupMode::Uninstall && lo.secondaryBtn.Contains(x, y)) next = 2;
            }

            if (next != hoverBtn)
            {
                hoverBtn = next;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
    };

    LRESULT CALLBACK SetupWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        auto* app = reinterpret_cast<SetupApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg)
        {
        case WM_NCCREATE:
            app = static_cast<SetupApp*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            app->hwnd = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
            break;

        case WM_CREATE:
        {
            const BOOL dark = TRUE;
            DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
            if (app && app->isTempWorker)
                PostMessageW(hwnd, WM_APP + 205, 0, 0);
            return 0;
        }

        case WM_APP + 205:
            if (app && app->isTempWorker && app->phase == UiPhase::Ready)
            {
                Sleep(300); // Give parent setup process a brief beat to exit before deleting install dir
                app->StartWorker();
            }
            return 0;

        case WM_PAINT:
        {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            if (app)
                app->Render();
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_LBUTTONDOWN:
            if (app)
            {
                const float x = static_cast<float>(GET_X_LPARAM(lp)) / app->dpiScale;
                const float y = static_cast<float>(GET_Y_LPARAM(lp)) / app->dpiScale;
                app->HandleClick(x, y);
            }
            return 0;

        case WM_MOUSEMOVE:
            if (app)
            {
                const float x = static_cast<float>(GET_X_LPARAM(lp)) / app->dpiScale;
                const float y = static_cast<float>(GET_Y_LPARAM(lp)) / app->dpiScale;
                app->UpdateHover(x, y);
            }
            return 0;

        case WM_APP_SETUP_PROGRESS:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case WM_APP_SETUP_DONE:
            if (app)
            {
                app->phase = UiPhase::Finished;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;

        case WM_CLOSE:
            if (app && app->phase == UiPhase::Working)
                return 0; // Do not abort mid-extraction
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    const SetupCliOptions cli = ParseSetupCli(argc, argv);
    if (argv)
        LocalFree(argv);

    if (cli.version)
        return 0;

    HANDLE mutex = nullptr;
    if (!cli.uninstallWorker)
    {
        mutex = CreateMutexW(nullptr, TRUE, WINRINGS_SETUP_MUTEX_W);
        if (mutex && GetLastError() == ERROR_ALREADY_EXISTS)
        {
            CloseHandle(mutex);
            if (!cli.silent)
                MessageBoxW(nullptr, L"Another WinRings Installer window is already open.", L"WinRings Setup", MB_ICONINFORMATION | MB_OK);
            return 1;
        }
    }

    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const ExistingInstallInfo existing = DetectExistingInstall();
    const std::wstring targetDir = !cli.workerTargetDir.empty()
        ? cli.workerTargetDir
        : (!cli.customDir.empty() ? cli.customDir : existing.installDir);

    int exitCode = 0;

    // Headless / silent CLI execution path
    if (cli.install || cli.repair)
    {
        InstallRequest req{};
        req.instance = instance;
        req.installDir = targetDir;
        req.addStartup = !cli.noStartup;
        req.createDesktopShortcut = cli.desktopShortcut;
        req.launchAfter = !cli.noLaunch;
        req.restartExplorerIfLoaded = cli.restartExplorer;
        std::wstring msg;
        const bool ok = PerformInstall(req, nullptr, msg);
        if (!cli.silent)
            MessageBoxW(nullptr, msg.c_str(), L"WinRings Setup", ok ? (MB_ICONINFORMATION | MB_OK) : (MB_ICONERROR | MB_OK));
        exitCode = ok ? 0 : 1;
    }
    else if (cli.uninstall && cli.silent)
    {
        if (IsPathInsideDirectory(GetSelfExePath(), targetDir))
        {
            exitCode = RelaunchFromTempForUninstall(targetDir, cli) ? 0 : 1;
        }
        else
        {
            UninstallRequest req{ targetDir, cli.removeData, cli.restartExplorer };
            std::wstring msg;
            exitCode = PerformUninstall(req, nullptr, msg) ? 0 : 1;
        }
    }
    else if (cli.uninstallWorker && cli.silent)
    {
        Sleep(350);
        UninstallRequest req{ targetDir, cli.removeData, cli.restartExplorer };
        std::wstring msg;
        exitCode = PerformUninstall(req, nullptr, msg) ? 0 : 1;
        ScheduleTempSelfDelete();
    }
    else
    {
        // Interactive Direct2D Fluent Setup UI
        SetupApp app{};
        app.instance = instance;
        app.existing = existing;
        app.installDir = targetDir;
        app.isTempWorker = cli.uninstallWorker;
        app.mode = cli.uninstallWorker
            ? SetupMode::Uninstall
            : ResolveInitialSetupMode(cli.uninstall, existing.found);
        app.optStartup = !cli.noStartup;
        app.optDesktop = cli.desktopShortcut;
        app.optLaunch = !cli.noLaunch;
        app.optRemoveData = cli.removeData;
        app.optRestartExplorer = existing.shellDllInExplorer || cli.restartExplorer;

        const UINT dpi = GetDpiForSystem();
        app.dpiScale = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;

        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = SetupWndProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kSetupWndClass;
        RegisterClassExW(&wc);

        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        RECT rc{ 0, 0,
            static_cast<LONG>(std::lround(kWinDipW * app.dpiScale)),
            static_cast<LONG>(std::lround(kWinDipH * app.dpiScale)) };
        AdjustWindowRectEx(&rc, style, FALSE, 0);
        const int winW = rc.right - rc.left;
        const int winH = rc.bottom - rc.top;

        RECT wa{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        HWND hwnd = CreateWindowExW(0, kSetupWndClass, L"WinRings Setup", style,
            wa.left + (wa.right - wa.left - winW) / 2,
            wa.top + (wa.bottom - wa.top - winH) / 2,
            winW, winH, nullptr, nullptr, instance, &app);

        if (hwnd)
        {
            ShowWindow(hwnd, SW_SHOWNORMAL);
            UpdateWindow(hwnd);
            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0)
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (app.isTempWorker)
                ScheduleTempSelfDelete();
        }
        else
        {
            exitCode = 1;
        }
    }

    if (SUCCEEDED(hrCo))
        CoUninitialize();
    if (mutex)
        CloseHandle(mutex);
    return exitCode;
}
