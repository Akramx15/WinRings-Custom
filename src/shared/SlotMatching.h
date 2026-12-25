#pragma once

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>

#include "RadialMath.h"
#include "SearchMatch.h"
#include "WinRingsConfig.h"

namespace winrings
{
    inline bool IsExplorerExecutablePath(const std::wstring& path) noexcept
    {
        if (path.empty())
            return false;
        const size_t slash = path.find_last_of(L"\\/");
        const wchar_t* name = (slash != std::wstring::npos) ? (path.c_str() + slash + 1) : path.c_str();
        return _wcsicmp(name, L"explorer.exe") == 0;
    }

    inline bool IsWinRingsHostExecutablePath(std::wstring_view path) noexcept
    {
        if (path.empty())
            return false;
        size_t end = path.size();
        while (end > 0 && (path[end - 1] == L' ' || path[end - 1] == L'\t' || path[end - 1] == L'"'))
            --end;
        size_t start = 0;
        while (start < end && (path[start] == L' ' || path[start] == L'\t' || path[start] == L'"'))
            ++start;
        if (start >= end)
            return false;
        const std::wstring_view trimmed = path.substr(start, end - start);
        const size_t slash = trimmed.find_last_of(L"\\/");
        const std::wstring_view leaf = (slash != std::wstring_view::npos) ? trimmed.substr(slash + 1) : trimmed;
        if (leaf.size() != 16) // "WinRingsHost.exe"
            return false;
        return _wcsnicmp(leaf.data(), L"WinRingsHost.exe", 16) == 0;
    }

    inline bool IsSystemSettingsExePath(const std::wstring& exePath) noexcept
    {
        if (exePath.empty())
            return false;
        const size_t slash = exePath.find_last_of(L"\\/");
        const wchar_t* name = (slash != std::wstring::npos) ? (exePath.c_str() + slash + 1) : exePath.c_str();
        return _wcsicmp(name, L"SystemSettings.exe") == 0;
    }

    inline bool ShouldShowSlotWindowPreview(SlotKind kind, size_t windowCount, bool fanOutSingleWindow) noexcept
    {
        if (kind != SlotKind::App)
            return false;
        const size_t minWin = fanOutSingleWindow ? 1 : 2;
        return windowCount >= minWin;
    }

    inline std::wstring StripExplorerTitleSuffix(const std::wstring& title)
    {
        std::wstring s = TrimCopyW(title);
        constexpr wchar_t kSuffix[] = L" - File Explorer";
        constexpr size_t kSuffixLen = _countof(kSuffix) - 1;
        if (s.size() > kSuffixLen &&
            _wcsicmp(s.c_str() + (s.size() - kSuffixLen), kSuffix) == 0)
        {
            s.resize(s.size() - kSuffixLen);
            s = TrimCopyW(s);
        }
        return s;
    }

    inline std::wstring NormalizeWindowsSlashes(std::wstring path)
    {
        for (auto& ch : path)
        {
            if (ch == L'/')
                ch = L'\\';
        }
        path = TrimCopyW(path);
        while (path.size() > 3 && path.back() == L'\\')
            path.pop_back();
        if (path.size() > 1 && path.back() == L'\\' && !(path.size() == 3 && path[1] == L':'))
            path.pop_back();
        return path;
    }

    inline bool ExplorerWindowMatchesFolder(const std::wstring& windowTitle, const std::wstring& expandedFolderPath)
    {
        const std::wstring stripped = StripExplorerTitleSuffix(windowTitle);
        if (stripped.empty() || expandedFolderPath.empty())
            return false;

        const std::wstring normPath = NormalizeWindowsSlashes(expandedFolderPath);
        if (normPath.empty())
            return false;

        const std::wstring normTitle = NormalizeWindowsSlashes(stripped);
        if (_wcsicmp(normTitle.c_str(), normPath.c_str()) == 0)
            return true;

        std::wstring trimmed = normPath;
        while (!trimmed.empty() && trimmed.back() == L'\\')
            trimmed.pop_back();
        if (trimmed.empty() || (trimmed.size() == 2 && trimmed[1] == L':'))
            return false;

        const size_t slash = trimmed.find_last_of(L'\\');
        const std::wstring leaf = (slash != std::wstring::npos) ? trimmed.substr(slash + 1) : trimmed;
        return !leaf.empty() && _wcsicmp(stripped.c_str(), leaf.c_str()) == 0;
    }

    inline bool ExplorerWindowMatchesRecycleBin(
        const std::wstring& windowTitle,
        const std::wstring& localizedRecycleBinName = L"Recycle Bin")
    {
        const std::wstring stripped = StripExplorerTitleSuffix(windowTitle);
        if (stripped.empty())
            return false;
        if (_wcsicmp(stripped.c_str(), L"Recycle Bin") == 0)
            return true;
        return !localizedRecycleBinName.empty() &&
            _wcsicmp(stripped.c_str(), localizedRecycleBinName.c_str()) == 0;
    }

    inline bool ExplorerWindowMatchesControlPanel(const std::wstring& windowTitle)
    {
        const std::wstring stripped = StripExplorerTitleSuffix(windowTitle);
        if (stripped.empty())
            return false;
        return _wcsicmp(stripped.c_str(), L"Control Panel") == 0 ||
            _wcsicmp(stripped.c_str(), L"All Control Panel Items") == 0;
    }

    struct SpringHoverEval
    {
        double scaleMultiplier = 1.0;
        bool pulsing = false;
        bool shouldActivate = false;
    };

    inline SpringHoverEval EvaluateSpringHover(
        double elapsedMs,
        double dwellMs = 500.0,
        double pulseDurationMs = 420.0) noexcept
    {
        if (elapsedMs < dwellMs)
            return {};

        const double dur = (pulseDurationMs > 1.0) ? pulseDurationMs : 1.0;
        const double t = (elapsedMs - dwellMs) / dur;
        if (t >= 1.0)
            return { 1.0, false, true };

        const double beatPos = t * 2.0;
        const double u = beatPos - std::floor(beatPos);
        double scaleMultiplier = 1.0;
        if (u < 0.5)
            scaleMultiplier = 1.0 + 0.24 * std::sin(u * 2.0 * kPi);
        else
            scaleMultiplier = 1.0 - 0.14 * std::sin((u - 0.5) * 2.0 * kPi);
        return { scaleMultiplier, true, false };
    }

    inline int ComputeReorderTargetSlotIndex(double dx, double dy, int pinnedCount, int totalSlotCount) noexcept
    {
        if (pinnedCount <= 1 || totalSlotCount <= 0)
            return 0;
        const int idx = CalculateSectorIndex(dx, dy, totalSlotCount, 0.0);
        if (idx < 0)
            return 0;
        return (std::clamp)(idx, 0, pinnedCount - 1);
    }

    /// Computes insertion/target index when dragging an unpinned open-app slot around the Ring
    /// so it promotes into the pinned list at the dropped sector (up to the end of pinned slots).
    inline int ComputeUnpinnedDragTargetIndex(double dx, double dy, int pinnedCount, int totalSlotCount) noexcept
    {
        if (totalSlotCount <= 0)
            return 0;
        const int idx = CalculateSectorIndex(dx, dy, totalSlotCount, 0.0);
        if (idx < 0)
            return 0;
        const int maxTarget = (std::min)(pinnedCount, totalSlotCount - 1);
        return (std::clamp)(idx, 0, (std::max)(0, maxTarget));
    }

    template <typename T>
    inline void ReorderVectorElement(std::vector<T>& items, size_t fromIdx, size_t toIdx)
    {
        if (fromIdx >= items.size() || toIdx >= items.size() || fromIdx == toIdx)
            return;
        if (fromIdx < toIdx)
        {
            std::rotate(
                items.begin() + static_cast<std::ptrdiff_t>(fromIdx),
                items.begin() + static_cast<std::ptrdiff_t>(fromIdx + 1),
                items.begin() + static_cast<std::ptrdiff_t>(toIdx + 1));
        }
        else
        {
            std::rotate(
                items.begin() + static_cast<std::ptrdiff_t>(toIdx),
                items.begin() + static_cast<std::ptrdiff_t>(fromIdx),
                items.begin() + static_cast<std::ptrdiff_t>(fromIdx + 1));
        }
    }

    inline bool CanSlotToggleRunAsAdmin(SlotKind kind, std::wstring_view pathOrUrl) noexcept
    {
        if (kind != SlotKind::App && kind != SlotKind::Script && kind != SlotKind::File)
            return false;
        const std::wstring low = ToLowerFold(TrimCopyW(pathOrUrl));
        if (low.rfind(L"winrings://", 0) == 0 ||
            low.rfind(L"ms-settings:", 0) == 0 ||
            low.rfind(L"shell:", 0) == 0)
            return false;
        return true;
    }

    inline std::wstring ExtractShellAppsFolderAumid(std::wstring_view pathOrUrl)
    {
        const std::wstring trimmed = TrimCopyW(pathOrUrl);
        constexpr wchar_t kPrefix[] = L"shell:appsfolder\\";
        constexpr size_t kPrefixLen = _countof(kPrefix) - 1;
        if (trimmed.size() <= kPrefixLen)
            return {};
        const std::wstring head = ToLowerFold(std::wstring_view(trimmed.data(), kPrefixLen));
        if (head != kPrefix)
            return {};
        return TrimCopyW(std::wstring_view(trimmed).substr(kPrefixLen));
    }

    inline bool IsShellAppsFolderPath(std::wstring_view pathOrUrl)
    {
        return !ExtractShellAppsFolderAumid(pathOrUrl).empty();
    }

    inline std::wstring MakeShellAppsFolderTarget(std::wstring_view aumid)
    {
        const std::wstring trimmed = TrimCopyW(aumid);
        if (trimmed.empty())
            return {};
        return L"shell:AppsFolder\\" + trimmed;
    }

    inline std::wstring ExtractPackageFamilyFromAumid(std::wstring_view aumid)
    {
        const std::wstring trimmed = TrimCopyW(aumid);
        const size_t bang = trimmed.find(L'!');
        if (bang == std::wstring::npos || bang == 0 || bang + 1 >= trimmed.size())
            return {};
        return trimmed.substr(0, bang);
    }

    inline std::wstring ExtractWindowsAppsPackageFamilyFromPath(std::wstring_view path)
    {
        std::wstring norm = NormalizeWindowsSlashes(std::wstring(path));
        if (norm.empty())
            return {};
        const std::wstring low = ToLowerFold(norm);
        constexpr wchar_t kMarker[] = L"\\windowsapps\\";
        constexpr size_t kMarkerLen = _countof(kMarker) - 1;
        const size_t pos = low.find(kMarker);
        if (pos == std::wstring::npos)
            return {};
        const size_t segStart = pos + kMarkerLen;
        if (segStart >= norm.size())
            return {};
        const size_t segEnd = norm.find(L'\\', segStart);
        const std::wstring pkgFullName = (segEnd != std::wstring::npos)
            ? norm.substr(segStart, segEnd - segStart)
            : norm.substr(segStart);
        if (pkgFullName.empty())
            return {};

        // MSIX PackageFullName format: <Name>_<Version>_<Arch>_<ResourceId>_<PublisherId> (exact 4 underscores)
        size_t underscores[4]{};
        size_t uCount = 0;
        for (size_t i = 0; i < pkgFullName.size(); ++i)
        {
            if (pkgFullName[i] == L'_')
            {
                if (uCount >= 4)
                    return {};
                underscores[uCount++] = i;
            }
        }
        if (uCount != 4)
            return {};

        const std::wstring name = pkgFullName.substr(0, underscores[0]);
        const std::wstring version = pkgFullName.substr(underscores[0] + 1, underscores[1] - underscores[0] - 1);
        const std::wstring arch = pkgFullName.substr(underscores[1] + 1, underscores[2] - underscores[1] - 1);
        const std::wstring pubId = pkgFullName.substr(underscores[3] + 1);
        if (name.empty() || version.empty() || arch.empty() || pubId.size() < 5 || pubId.size() > 32)
            return {};

        bool hasDot = false;
        for (wchar_t ch : version)
        {
            if (ch == L'.')
                hasDot = true;
            else if (ch < L'0' || ch > L'9')
                return {};
        }
        if (!hasDot)
            return {};

        for (wchar_t ch : pubId)
        {
            const bool isAlnum = (ch >= L'0' && ch <= L'9') ||
                (ch >= L'a' && ch <= L'z') ||
                (ch >= L'A' && ch <= L'Z');
            if (!isAlnum)
                return {};
        }

        return name + L"_" + pubId;
    }

    inline std::wstring PreferredPinTargetForRunningApp(const std::wstring& exePath, const std::wstring& aumid)
    {
        if (!ExtractPackageFamilyFromAumid(aumid).empty())
            return MakeShellAppsFolderTarget(aumid);
        return exePath;
    }

    inline bool DoesPinnedMsixMatchRunningAumid(
        std::wstring_view pinTarget,
        std::wstring_view resolvedPinAumid,
        std::wstring_view runningAumid)
    {
        const std::wstring runAumid = TrimCopyW(runningAumid);
        if (runAumid.empty())
            return false;

        const std::wstring explicitPinAumid = ExtractShellAppsFolderAumid(pinTarget);
        if (!explicitPinAumid.empty())
            return _wcsicmp(explicitPinAumid.c_str(), runAumid.c_str()) == 0;

        const std::wstring resAumid = TrimCopyW(resolvedPinAumid);
        if (!resAumid.empty() && _wcsicmp(resAumid.c_str(), runAumid.c_str()) == 0)
            return true;

        const std::wstring legacyPkgFam = ExtractWindowsAppsPackageFamilyFromPath(pinTarget);
        if (legacyPkgFam.empty())
            return false;
        const std::wstring runPkgFam = ExtractPackageFamilyFromAumid(runAumid);
        return !runPkgFam.empty() && _wcsicmp(legacyPkgFam.c_str(), runPkgFam.c_str()) == 0;
    }

    inline std::wstring FormatCustomIconDisplayName(std::wstring_view iconCacheFile)
    {
        const std::wstring trimmed = TrimCopyW(iconCacheFile);
        if (trimmed.empty())
            return L"Default icon";
        if (ToLowerFold(trimmed).rfind(L"builtin:", 0) == 0)
            return L"Built-in icon";
        const size_t slash = trimmed.find_last_of(L"\\/");
        return (slash != std::wstring::npos && slash + 1 < trimmed.size())
            ? trimmed.substr(slash + 1)
            : trimmed;
    }

    inline size_t MapVisiblePinnedIndexToConfigIndex(
        const std::vector<bool>& hiddenFlags,
        size_t visibleIndex) noexcept
    {
        size_t vis = 0;
        for (size_t i = 0; i < hiddenFlags.size(); ++i)
        {
            if (hiddenFlags[i])
                continue;
            if (vis == visibleIndex)
                return i;
            ++vis;
        }
        return static_cast<size_t>(-1);
    }

    inline size_t MapVisiblePinnedInsertPosToConfigIndex(
        const std::vector<bool>& hiddenFlags,
        size_t visibleInsertPos) noexcept
    {
        size_t vis = 0;
        for (size_t i = 0; i < hiddenFlags.size(); ++i)
        {
            if (hiddenFlags[i])
                continue;
            if (vis == visibleInsertPos)
                return i;
            ++vis;
        }
        return hiddenFlags.size();
    }

    inline constexpr bool ShouldKeepSearchSelectionOnPointer(int nextRingIdx, int nextSubIdx) noexcept
    {
        return nextRingIdx < 0 && nextSubIdx < 0;
    }

    inline bool HasSuffixInsensitiveW(const std::wstring& s, const wchar_t* suffix) noexcept
    {
        if (!suffix)
            return false;
        const size_t slen = wcslen(suffix);
        if (s.size() < slen)
            return false;
        return _wcsicmp(s.c_str() + (s.size() - slen), suffix) == 0;
    }

    inline std::wstring ChooseSearchPinPath(
        const std::wstring& rawPath,
        const std::wstring& resolvedTarget,
        const std::wstring& resolvedArgs)
    {
        if (HasSuffixInsensitiveW(rawPath, L".lnk") &&
            !resolvedTarget.empty() &&
            resolvedArgs.empty() &&
            HasSuffixInsensitiveW(resolvedTarget, L".exe"))
        {
            return resolvedTarget;
        }
        return rawPath;
    }

    inline int FindPinnedSlotIndexByPath(
        const std::vector<PinnedSlotConfig>& pinnedSlots,
        const std::wstring& primaryPath,
        const std::wstring& altPath = L"")
    {
        const std::wstring normPrimary = NormalizeWindowsSlashes(primaryPath);
        const std::wstring normAlt = NormalizeWindowsSlashes(altPath);
        if (normPrimary.empty() && normAlt.empty())
            return -1;

        for (size_t i = 0; i < pinnedSlots.size(); ++i)
        {
            const auto& slot = pinnedSlots[i];
            if (slot.kind != SlotKind::App || slot.pathOrUrl.empty())
                continue;
            const std::wstring normSlot = NormalizeWindowsSlashes(slot.pathOrUrl);
            if ((!normPrimary.empty() && _wcsicmp(normSlot.c_str(), normPrimary.c_str()) == 0) ||
                (!normAlt.empty() && _wcsicmp(normSlot.c_str(), normAlt.c_str()) == 0))
            {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    struct TopBarPosClampResult
    {
        bool modifiedMove = false;
        bool modifiedSize = false;
        int y = 0;
        int cy = 0;
    };

    inline TopBarPosClampResult ClampTopDockedTaskbarWindowPos(
        bool lockTop,
        int monTop,
        int monBottom,
        int targetHeightPx,
        int maxClampHeightPx,
        bool hasMove,
        bool hasSize,
        int reqY,
        int reqCy,
        int curTop,
        int curCy) noexcept
    {
        TopBarPosClampResult res{};
        res.y = reqY;
        res.cy = reqCy;
        if (!lockTop)
            return res;

        const int effectiveY = hasMove ? reqY : curTop;
        const int effectiveCy = hasSize ? reqCy : curCy;

        // Clamp bottom-edge drops back to monTop while leaving top auto-hide (y < monTop) untouched.
        if (effectiveY > monTop + 4 && effectiveY < monBottom)
        {
            res.y = monTop;
            res.modifiedMove = true;
        }

        // Clamp transient full-height resets (e.g. 48 DIP on wake) without disturbing auto-hide slivers (<= 4 px).
        if (targetHeightPx >= 24 && effectiveCy > targetHeightPx + 2 && effectiveCy <= maxClampHeightPx)
        {
            res.cy = targetHeightPx;
            res.modifiedSize = true;
        }

        return res;
    }

    struct MaximizedRefitResult
    {
        bool shouldRefit = false;
        int left = 0;
        int top = 0;
        int width = 0;
        int height = 0;
    };

    inline MaximizedRefitResult ComputeMaximizedRefitRect(
        int monLeft, int monTop, int monRight, int monBottom,
        int extLeft, int extTop, int extRight, int extBottom,
        int winLeft, int winTop, int winRight, int winBottom,
        int minGapPx = 4,
        int maxTaskbarBandPx = 128) noexcept
    {
        const int monW = monRight - monLeft;
        const int monH = monBottom - monTop;
        const int extW = extRight - extLeft;
        const int extH = extBottom - extTop;
        if (monW <= 0 || monH <= 0 || extW < monW / 2 || extH < monH / 2)
            return {};

        const int gapL = extLeft - monLeft;
        const int gapT = extTop - monTop;
        const int gapR = monRight - extRight;
        const int gapB = monBottom - extBottom;
        if (gapL > maxTaskbarBandPx || gapT > maxTaskbarBandPx ||
            gapR > maxTaskbarBandPx || gapB > maxTaskbarBandPx)
        {
            return {};
        }

        const bool anyGap = (gapL > minGapPx) || (gapT > minGapPx) ||
            (gapR > minGapPx) || (gapB > minGapPx);
        if (!anyGap)
            return {};

        const int padL = (std::clamp)(extLeft - winLeft, 0, 32);
        const int padT = (std::clamp)(extTop - winTop, 0, 32);
        const int padR = (std::clamp)(winRight - extRight, 0, 32);
        const int padB = (std::clamp)(winBottom - extBottom, 0, 32);

        return MaximizedRefitResult{
            true,
            monLeft - padL,
            monTop - padT,
            monW + padL + padR,
            monH + padT + padB
        };
    }

    /// Computes the next debounce timer delay (in ms) for coalescing maximized-window
    /// refits across a wake / SPI_SETWORKAREA storm without starving indefinitely.
    /// Returns 0 when maxWaitMs from pendingSinceTick has been reached (flush immediately),
    /// otherwise returns a clamped delay in [1, quietDelayMs].
    inline constexpr unsigned int ComputeDebouncedRefitDelayMs(
        unsigned long long nowTick,
        unsigned long long pendingSinceTick,
        unsigned int quietDelayMs,
        unsigned int maxWaitMs) noexcept
    {
        if (quietDelayMs == 0u)
            return 0u;
        if (pendingSinceTick == 0ull || nowTick <= pendingSinceTick || maxWaitMs == 0u)
            return quietDelayMs;
        const unsigned long long elapsed = nowTick - pendingSinceTick;
        if (elapsed >= static_cast<unsigned long long>(maxWaitMs))
            return 0u;
        const unsigned long long remaining = static_cast<unsigned long long>(maxWaitMs) - elapsed;
        return (remaining < static_cast<unsigned long long>(quietDelayMs))
            ? static_cast<unsigned int>(remaining)
            : quietDelayMs;
    }

    /// Returns true when a fullscreen/borderless/topmost window covers the monitor and must not
    /// be refitted into a restored/maximized work-area band.
    inline constexpr bool ShouldSkipRefitForFullscreenWindow(
        bool hasCaptionStyle,
        bool coversMonitor,
        bool isAboveTaskbar) noexcept
    {
        return coversMonitor && (!hasCaptionStyle || isAboveTaskbar);
    }

    /// Returns true when game/fullscreen suppression is enabled and any fullscreen or cursor-capture
    /// signal indicates an active game or presentation session.
    inline constexpr bool ShouldSuppressGameMouseGesture(
        bool suppressEnabled,
        bool isD3dOrPresentation,
        bool cursorHiddenOrNull,
        bool cursorClippedToSubMonitor,
        bool fgBorderlessFullscreen) noexcept
    {
        return suppressEnabled &&
            (isD3dOrPresentation || cursorHiddenOrNull || cursorClippedToSubMonitor || fgBorderlessFullscreen);
    }

    inline constexpr int kDefaultCenteredPillShiftPct = 12;

    /// Computes the horizontal pixel shift for centering/offsetting the System Tray pill
    /// inside Shell_TrayWnd cleanly away from the top-right window caption buttons.
    inline constexpr int ComputeCenteredPillShiftPx(
        int monW,
        int shiftPct = kDefaultCenteredPillShiftPct) noexcept
    {
        if (monW <= 0)
            return 0;
        const int clampedPct = (shiftPct < 0) ? 0 : (shiftPct > 30 ? 30 : shiftPct);
        return (monW * clampedPct) / 100;
    }

    /// Computes the rightmost safe pixel X coordinate for Media Island on the primary monitor,
    /// accounting for both SystemTrayFrame width and the left-shifted tray pill offset.
    inline constexpr int ComputeMediaIslandSafeRightPx(
        int monRight,
        int monW,
        int trayWPx,
        int bufPx,
        int pillShiftPx) noexcept
    {
        const int clampedShift = (pillShiftPx > 0) ? pillShiftPx : 0;
        if (trayWPx > 0)
            return monRight - clampedShift - trayWPx - bufPx;
        return monRight - clampedShift - (monW * 44) / 100;
    }

    /// Returns true iff a window positioned above Shell_TrayWnd covering the monitor
    /// is a genuine fullscreen window (e.g., borderless/exclusive fullscreen or unmaximized
    /// foreground fullscreen app), never a normal WS_CAPTION IsZoomed app or tool/noactivate overlay.
    inline constexpr bool ShouldSuppressCenteredPillForWindowAboveTray(
        bool isForegroundOrOwnedByForeground,
        bool isToolOrNoActivate,
        bool hasCaptionStyle,
        bool isZoomed,
        bool coversMonitor) noexcept
    {
        if (!coversMonitor || !isForegroundOrOwnedByForeground || isToolOrNoActivate)
            return false;
        if (hasCaptionStyle && isZoomed)
            return false;
        return true;
    }

    namespace detail
    {
        template <typename PointAccessor>
        inline bool CheckCursorWarpOscillation(
            size_t count,
            PointAccessor&& getPoint,
            double totalPathPx,
            double warpRadiusPx,
            double minMotionPx) noexcept
        {
            if (count < 3 || warpRadiusPx <= 0.0 || totalPathPx < minMotionPx)
                return false;

            const size_t requiredSnaps = (count <= 3)
                ? count
                : (std::max)(static_cast<size_t>(3), (count * 3 + 3) / 4);

            double sumX = 0.0;
            double sumY = 0.0;
            for (size_t i = 0; i < count; ++i)
            {
                const PointD pt = getPoint(i);
                sumX += pt.x;
                sumY += pt.y;
            }
            const double invCount = 1.0 / static_cast<double>(count);
            const PointD centroid{ sumX * invCount, sumY * invCount };

            auto countWithinRadius = [&](PointD anchor) noexcept -> size_t {
                size_t hits = 0;
                for (size_t i = 0; i < count; ++i)
                {
                    const PointD pt = getPoint(i);
                    if (std::hypot(pt.x - anchor.x, pt.y - anchor.y) <= warpRadiusPx)
                        ++hits;
                }
                return hits;
            };

            if (countWithinRadius(centroid) >= requiredSnaps)
                return true;

            for (size_t i = 0; i < count; ++i)
            {
                if (countWithinRadius(getPoint(i)) >= requiredSnaps)
                    return true;
            }
            return false;
        }
    } // namespace detail

    /// Detects SetCursorPos-style anchor recentering in 3D games (e.g. Minecraft/LWJGL) where
    /// continuous mouse motion (totalPathPx >= minMotionPx) produces >= 3 reversal endpoints that
    /// repeatedly snap back within <= warpRadiusPx of a single anchor/center point.
    inline bool IsLikelyCursorWarpOscillation(
        const std::vector<PointD>& reversalEndpoints,
        double totalPathPx,
        double warpRadiusPx = 12.0,
        double minMotionPx = 32.0) noexcept
    {
        return detail::CheckCursorWarpOscillation(
            reversalEndpoints.size(),
            [&](size_t i) noexcept { return reversalEndpoints[i]; },
            totalPathPx,
            warpRadiusPx,
            minMotionPx);
    }

    /// Zero-allocation POINT-array overload for WH_MOUSE_LL shake tracking.
    inline bool IsLikelyCursorWarpOscillation(
        const POINT* reversalEndpoints,
        size_t count,
        double totalPathPx,
        double warpRadiusPx = 12.0,
        double minMotionPx = 32.0) noexcept
    {
        if (!reversalEndpoints)
            return false;
        return detail::CheckCursorWarpOscillation(
            count,
            [&](size_t i) noexcept {
                return PointD{
                    static_cast<double>(reversalEndpoints[i].x),
                    static_cast<double>(reversalEndpoints[i].y)
                };
            },
            totalPathPx,
            warpRadiusPx,
            minMotionPx);
    }
} // namespace winrings
