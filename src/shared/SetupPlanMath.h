#pragma once

#include <Windows.h>
#include <compressapi.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <string>
#include <vector>

namespace winrings
{
    enum class SetupMode : uint8_t
    {
        Install = 0,
        UpdateRepair = 1,
        Uninstall = 2
    };

    struct SetupCliOptions
    {
        bool version = false;
        bool install = false;
        bool repair = false;
        bool uninstall = false;
        bool uninstallWorker = false;
        bool silent = false;
        bool noLaunch = false;
        bool noStartup = false;
        bool desktopShortcut = false;
        bool removeData = false;
        bool restartExplorer = false;
        std::wstring customDir;
        std::wstring workerTargetDir;
    };

    inline std::wstring NormalizeDirPath(std::wstring path)
    {
        for (wchar_t& ch : path)
        {
            if (ch == L'/')
                ch = L'\\';
        }
        while (path.size() > 3 && path.back() == L'\\')
            path.pop_back();
        return path;
    }

    inline bool PathsEqualCaseInsensitive(const std::wstring& a, const std::wstring& b) noexcept
    {
        const std::wstring na = NormalizeDirPath(a);
        const std::wstring nb = NormalizeDirPath(b);
        return _wcsicmp(na.c_str(), nb.c_str()) == 0;
    }

    inline bool IsPathInsideDirectory(const std::wstring& filePath, const std::wstring& dirPath) noexcept
    {
        const std::wstring nf = NormalizeDirPath(filePath);
        const std::wstring nd = NormalizeDirPath(dirPath);
        if (nd.empty() || nf.size() <= nd.size())
            return false;
        if (_wcsnicmp(nf.c_str(), nd.c_str(), nd.size()) != 0)
            return false;
        return nf[nd.size()] == L'\\' || nd.back() == L'\\';
    }

    inline std::wstring ResolveDefaultInstallDir(const std::wstring& localAppData)
    {
        const std::wstring base = NormalizeDirPath(localAppData);
        if (base.empty())
            return {};
        return base + L"\\Programs\\WinRings";
    }

    inline std::wstring ResolveLegacyInstallRoot(const std::wstring& localAppData)
    {
        const std::wstring base = NormalizeDirPath(localAppData);
        if (base.empty())
            return {};
        return base + L"\\WinRings";
    }

    // Guards against empty, relative, drive-root, or system-root paths so install/uninstall
    // can never target or remove an unsafe directory.
    inline bool IsSafeInstallDirPath(const std::wstring& rawPath) noexcept
    {
        const std::wstring p = NormalizeDirPath(rawPath);
        if (p.size() < 6)
            return false;
        // Must be an absolute drive path: "X:\..."
        if (!std::iswalpha(p[0]) || p[1] != L':' || p[2] != L'\\')
            return false;
        // Reject parent traversal segments or wildcard characters
        if (p.find(L"..") != std::wstring::npos ||
            p.find_first_of(L"*?\"<>|") != std::wstring::npos)
            return false;

        // Require at least one non-empty directory component after drive root
        const size_t firstSep = p.find(L'\\', 3);
        const std::wstring tail = p.substr(3);
        if (tail.empty())
            return false;

        // Reject bare top-level protected roots (e.g. C:\Windows, C:\Users, C:\Program Files)
        if (firstSep == std::wstring::npos)
        {
            if (_wcsicmp(tail.c_str(), L"Windows") == 0 ||
                _wcsicmp(tail.c_str(), L"Users") == 0 ||
                _wcsicmp(tail.c_str(), L"Program Files") == 0 ||
                _wcsicmp(tail.c_str(), L"Program Files (x86)") == 0 ||
                _wcsicmp(tail.c_str(), L"ProgramData") == 0)
            {
                return false;
            }
        }
        return true;
    }

    inline SetupCliOptions ParseSetupCli(int argc, const wchar_t* const* argv)
    {
        SetupCliOptions opt{};
        if (!argv || argc <= 1)
            return opt;

        for (int i = 1; i < argc; ++i)
        {
            const wchar_t* arg = argv[i];
            if (!arg || arg[0] == L'\0')
                continue;

            if (_wcsicmp(arg, L"--version") == 0 || _wcsicmp(arg, L"-v") == 0)
                opt.version = true;
            else if (_wcsicmp(arg, L"--install") == 0)
                opt.install = true;
            else if (_wcsicmp(arg, L"--repair") == 0)
                opt.repair = true;
            else if (_wcsicmp(arg, L"--uninstall") == 0)
                opt.uninstall = true;
            else if (_wcsicmp(arg, L"--uninstall-worker") == 0)
                opt.uninstallWorker = true;
            else if (_wcsicmp(arg, L"--silent") == 0 || _wcsicmp(arg, L"/S") == 0 ||
                     _wcsicmp(arg, L"/quiet") == 0 || _wcsicmp(arg, L"/qn") == 0)
                opt.silent = true;
            else if (_wcsicmp(arg, L"--no-launch") == 0)
                opt.noLaunch = true;
            else if (_wcsicmp(arg, L"--no-startup") == 0)
                opt.noStartup = true;
            else if (_wcsicmp(arg, L"--desktop-shortcut") == 0)
                opt.desktopShortcut = true;
            else if (_wcsicmp(arg, L"--remove-data") == 0)
                opt.removeData = true;
            else if (_wcsicmp(arg, L"--restart-explorer") == 0)
                opt.restartExplorer = true;
            else if (_wcsnicmp(arg, L"--dir=", 6) == 0)
                opt.customDir = NormalizeDirPath(arg + 6);
            else if (_wcsicmp(arg, L"--dir") == 0 && i + 1 < argc && argv[i + 1])
                opt.customDir = NormalizeDirPath(argv[++i]);
            else if (_wcsnicmp(arg, L"--target=", 9) == 0)
                opt.workerTargetDir = NormalizeDirPath(arg + 9);
            else if (_wcsicmp(arg, L"--target") == 0 && i + 1 < argc && argv[i + 1])
                opt.workerTargetDir = NormalizeDirPath(argv[++i]);
        }
        return opt;
    }

    inline constexpr SetupMode ResolveInitialSetupMode(
        bool requestedUninstall,
        bool existingInstalled) noexcept
    {
        if (requestedUninstall)
            return SetupMode::Uninstall;
        return existingInstalled ? SetupMode::UpdateRepair : SetupMode::Install;
    }

    inline std::wstring FormatInstallDateYyyymmdd(uint16_t year, uint16_t month, uint16_t day)
    {
        wchar_t buf[16]{};
        swprintf_s(buf, L"%04u%02u%02u",
            static_cast<unsigned>(year),
            static_cast<unsigned>(std::clamp<uint16_t>(month, 1, 12)),
            static_cast<unsigned>(std::clamp<uint16_t>(day, 1, 31)));
        return buf;
    }

    inline DWORD ComputeEstimatedSizeKb(uint64_t totalBytes) noexcept
    {
        const uint64_t kb = (totalBytes + 1023ull) / 1024ull;
        return static_cast<DWORD>((std::max)(1ull, (std::min)(kb, static_cast<uint64_t>(0x7FFFFFFFull))));
    }

    inline bool CompressLzmsBuffer(const BYTE* src, size_t srcSize, std::vector<BYTE>& outCompressed)
    {
        outCompressed.clear();
        if (!src || srcSize == 0)
            return false;

        COMPRESSOR_HANDLE hComp = nullptr;
        if (!CreateCompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &hComp) || !hComp)
            return false;

        SIZE_T needed = 0;
        Compress(hComp, src, srcSize, nullptr, 0, &needed);
        if (needed == 0)
        {
            CloseCompressor(hComp);
            return false;
        }

        outCompressed.resize(needed);
        SIZE_T actual = 0;
        const BOOL ok = Compress(hComp, src, srcSize, outCompressed.data(), outCompressed.size(), &actual);
        CloseCompressor(hComp);
        if (!ok || actual == 0)
        {
            outCompressed.clear();
            return false;
        }
        outCompressed.resize(actual);
        return true;
    }

    inline bool DecompressLzmsBuffer(const BYTE* compressed, size_t compSize, std::vector<BYTE>& outRaw)
    {
        outRaw.clear();
        if (!compressed || compSize == 0)
            return false;

        DECOMPRESSOR_HANDLE hDecomp = nullptr;
        if (!CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &hDecomp) || !hDecomp)
            return false;

        SIZE_T needed = 0;
        Decompress(hDecomp, compressed, compSize, nullptr, 0, &needed);
        if (needed == 0 || needed > 128u * 1024u * 1024u)
        {
            CloseDecompressor(hDecomp);
            return false;
        }

        outRaw.resize(needed);
        SIZE_T actual = 0;
        const BOOL ok = Decompress(hDecomp, compressed, compSize, outRaw.data(), outRaw.size(), &actual);
        CloseDecompressor(hDecomp);
        if (!ok || actual == 0)
        {
            outRaw.clear();
            return false;
        }
        outRaw.resize(actual);
        return true;
    }
} // namespace winrings
