#pragma once

#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <string>

namespace winrings
{
    enum class ShellRuntimeMode
    {
        ExplorerInject = 0,
        Standalone = 1
    };

    inline bool EqualsIgnoreCaseW(const wchar_t* a, const wchar_t* b) noexcept
    {
        if (!a || !b)
            return false;
        while (*a && *b)
        {
            if (std::towlower(*a) != std::towlower(*b))
                return false;
            ++a;
            ++b;
        }
        return *a == L'\0' && *b == L'\0';
    }

    inline bool EndsWithIgnoreCaseW(const std::wstring& str, const wchar_t* suffix) noexcept
    {
        if (!suffix)
            return false;
        const size_t suffixLen = std::wcslen(suffix);
        if (str.size() < suffixLen)
            return false;
        return EqualsIgnoreCaseW(str.c_str() + (str.size() - suffixLen), suffix);
    }

    inline bool IsExternalShellProcessName(const wchar_t* exeName) noexcept
    {
        if (!exeName || !*exeName)
            return false;
        return EqualsIgnoreCaseW(exeName, L"topbar.exe") ||
            EqualsIgnoreCaseW(exeName, L"rs-shell.exe");
    }

    inline bool IsWinRustProtectedProcessName(const wchar_t* exeName) noexcept
    {
        if (!exeName || !*exeName)
            return false;
        return EqualsIgnoreCaseW(exeName, L"topbar.exe") ||
            EqualsIgnoreCaseW(exeName, L"rs-shell.exe") ||
            EqualsIgnoreCaseW(exeName, L"reshell.exe") ||
            EqualsIgnoreCaseW(exeName, L"rust-explorer.exe");
    }

    inline bool IsCustomWinlogonShellValue(const wchar_t* shellValue) noexcept
    {
        if (!shellValue)
            return false;
        std::wstring s(shellValue);
        auto isTrimChar = [](wchar_t ch) noexcept {
            return std::iswspace(ch) != 0 || ch == L'"' || ch == L'\'';
        };
        while (!s.empty() && isTrimChar(s.front()))
            s.erase(s.begin());
        while (!s.empty() && isTrimChar(s.back()))
            s.pop_back();
        if (s.empty())
            return false;
        if (EqualsIgnoreCaseW(s.c_str(), L"explorer.exe") ||
            EndsWithIgnoreCaseW(s, L"\\explorer.exe") ||
            EndsWithIgnoreCaseW(s, L"/explorer.exe"))
        {
            return false;
        }
        return true;
    }

    inline ShellRuntimeMode DecideShellRuntimeMode(
        bool forceStandalone,
        bool externalShellRunning,
        bool customWinlogonShell,
        bool explorerValidated,
        size_t explorerRetryCount,
        size_t fallbackAfterRetries = 3) noexcept
    {
        if (forceStandalone || externalShellRunning || customWinlogonShell)
            return ShellRuntimeMode::Standalone;
        if (explorerValidated)
            return ShellRuntimeMode::ExplorerInject;
        if (explorerRetryCount >= fallbackAfterRetries)
            return ShellRuntimeMode::Standalone;
        return ShellRuntimeMode::ExplorerInject;
    }

    inline bool ShouldSwitchShellModeLive(
        bool currentlyStandalone,
        bool forceStandalone,
        bool externalShellOrCustom,
        bool explorerValidated) noexcept
    {
        if (!currentlyStandalone && externalShellOrCustom)
            return true;
        if (currentlyStandalone && !forceStandalone && !externalShellOrCustom && explorerValidated)
            return true;
        return false;
    }

    inline bool ShouldExternalMaskKeyChordSoloModifier(
        unsigned long vkCode,
        std::uintptr_t extraInfo,
        std::uintptr_t selfTag1,
        std::uintptr_t selfTag2,
        bool isKeyDown,
        bool soloModCandidate,
        unsigned long maskVk = 0xE8ul) noexcept
    {
        if (vkCode != maskVk)
            return false;
        if (extraInfo == selfTag1 || extraInfo == selfTag2)
            return false;
        return isKeyDown && soloModCandidate;
    }

    inline bool ShouldMediaIslandHideForFullscreenHelper(
        bool tbValidOnScreen,
        bool fgCoversPrimaryMonitor,
        bool fgAboveTaskbar,
        bool fgHasCaptionStyle,
        bool fgIsZoomed,
        bool fgIsTopmost) noexcept
    {
        if (!fgCoversPrimaryMonitor)
            return false;
        if (tbValidOnScreen)
            return fgAboveTaskbar;
        return (!fgHasCaptionStyle && !fgIsZoomed) || fgIsTopmost;
    }

    inline bool ShouldAttemptDeElevatedLaunch(
        bool isProcessElevated,
        bool runAsAdmin) noexcept
    {
        return isProcessElevated && !runAsAdmin;
    }

    inline bool IsDirectExecutablePath(const std::wstring& path) noexcept
    {
        std::wstring s = path;
        auto isTrimChar = [](wchar_t ch) noexcept {
            return std::iswspace(ch) != 0 || ch == L'"' || ch == L'\'';
        };
        while (!s.empty() && isTrimChar(s.front()))
            s.erase(s.begin());
        while (!s.empty() && isTrimChar(s.back()))
            s.pop_back();
        if (s.empty())
            return false;
        return EndsWithIgnoreCaseW(s, L".exe") ||
            EndsWithIgnoreCaseW(s, L".com") ||
            EndsWithIgnoreCaseW(s, L".scr");
    }

    inline std::wstring BuildDeElevatedCommandLine(
        const std::wstring& exePath,
        const std::wstring& arguments)
    {
        std::wstring cmd;
        if (exePath.size() >= 2 && exePath.front() == L'"' && exePath.back() == L'"')
            cmd = exePath;
        else
            cmd = L"\"" + exePath + L"\"";
        if (!arguments.empty())
        {
            cmd.push_back(L' ');
            cmd += arguments;
        }
        return cmd;
    }
} // namespace winrings
