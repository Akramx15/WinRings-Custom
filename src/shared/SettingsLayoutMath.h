#pragma once

#include <Windows.h>
#include <algorithm>
#include <cmath>

#include "RadialMath.h"

namespace winrings
{
    enum class SettingsTab : int
    {
        General = 0,
        Appearance = 1,
        Profiles = 2,
        TopBarIsland = 3,
        GesturesSnap = 4
    };

    inline constexpr int kSettingsTabCount = 5;

    inline constexpr bool TabUsesLiveRingStage(SettingsTab tab) noexcept
    {
        return tab == SettingsTab::Appearance || tab == SettingsTab::Profiles;
    }

    inline constexpr bool TabUsesLiveRingStage(int activeTab) noexcept
    {
        return activeTab == static_cast<int>(SettingsTab::Appearance) ||
               activeTab == static_cast<int>(SettingsTab::Profiles);
    }

    inline constexpr bool TabUsesFullWidthLayout(SettingsTab tab) noexcept
    {
        return !TabUsesLiveRingStage(tab);
    }

    inline constexpr bool TabUsesFullWidthLayout(int activeTab) noexcept
    {
        return !TabUsesLiveRingStage(activeTab);
    }

    inline bool ShouldShowLiveRingForTab(
        int activeTab,
        bool isMinimized,
        bool isWindowActive,
        bool isPaused) noexcept
    {
        return TabUsesLiveRingStage(activeTab) && !isMinimized && isWindowActive && !isPaused;
    }

    inline bool ShouldShowLiveRingForTab(
        SettingsTab activeTab,
        bool isMinimized,
        bool isWindowActive,
        bool isPaused) noexcept
    {
        return ShouldShowLiveRingForTab(static_cast<int>(activeTab), isMinimized, isWindowActive, isPaused);
    }

    inline POINT ComputeRingStageCenterPhysical(
        POINT clientOriginScreenPx,
        double dpiScale,
        float stageLeftDip,
        float stageTopDip,
        float stageRightDip,
        float stageBottomDip) noexcept
    {
        const double scale = (std::max)(0.5, dpiScale);
        const double centerDipX = (static_cast<double>(stageLeftDip) + static_cast<double>(stageRightDip)) * 0.5;
        const double centerDipY = (static_cast<double>(stageTopDip) + static_cast<double>(stageBottomDip)) * 0.5;
        return POINT{
            static_cast<LONG>(std::llround(static_cast<double>(clientOriginScreenPx.x) + centerDipX * scale)),
            static_cast<LONG>(std::llround(static_cast<double>(clientOriginScreenPx.y) + centerDipY * scale))
        };
    }

    inline PointD ComputePreviewRingClampedCenter(
        double targetDipX,
        double targetDipY,
        double outerRadiusDip,
        const RectD& workAreaDip) noexcept
    {
        const double pad = (std::min)(
            outerRadiusDip + 8.0,
            (std::min)(workAreaDip.width, workAreaDip.height) * 0.45);
        return ClampRingCenter(targetDipX, targetDipY, pad, workAreaDip);
    }

    inline double ComputePreviewOverlayHitRadiusDip(
        double outerRadiusDip,
        double maxCenterDip) noexcept
    {
        return std::clamp(outerRadiusDip + 2.0, 24.0, (std::max)(24.0, maxCenterDip));
    }

    inline bool ShouldClipOverlayToActiveRegion(
        bool isOpen,
        bool /*isDragOrReorderActive*/) noexcept
    {
        // Always keep the overlay tightly clipped to active ring geometry whenever open;
        // never unclip the full 760x760 TOPMOST bounding box over other processes.
        return isOpen;
    }

    inline bool IsRingSlotPressWithinOuterRadius(
        double distDip,
        double deadzoneDip,
        double outerRadiusDip) noexcept
    {
        return distDip > deadzoneDip && distDip <= outerRadiusDip + 2.0;
    }

    inline float ResolveSidebarIconHoverAlpha(
        bool isIconHovered,
        bool isRowHovered) noexcept
    {
        if (isIconHovered)
            return 1.0f;
        if (isRowHovered)
            return 0.45f;
        return 0.0f;
    }

    inline bool ShouldFooterStatusClickTogglePause(
        bool isActive,
        bool isPaused) noexcept
    {
        return isActive || isPaused;
    }

    inline float ComputeUnifiedProfilesCardBottomDip(
        float headerBottomDip,
        size_t visibleProfileCount,
        float rowPitchDip,
        float bottomPadDip,
        float maxBottomDip) noexcept
    {
        if (visibleProfileCount == 0)
            return headerBottomDip;
        const float bottom = headerBottomDip + 4.0f +
            static_cast<float>(visibleProfileCount) * rowPitchDip + bottomPadDip;
        return (std::min)(maxBottomDip, bottom);
    }

    inline bool ShouldShowProfileDeleteAction(
        bool isDefault,
        bool isSMenu) noexcept
    {
        return !isDefault && !isSMenu;
    }

    inline bool ShouldForwardDuplicateHostLaunchToSettings(
        bool isDefaultHostCommand,
        bool isNoTrayFlag) noexcept
    {
        return isDefaultHostCommand && !isNoTrayFlag;
    }

    inline bool ShouldSendLivePreviewUpdate(
        bool livePreviewSent,
        bool forceSendLook,
        POINT prevAnchor,
        POINT nextAnchor,
        const wchar_t* prevProfileId,
        const wchar_t* nextProfileId) noexcept
    {
        if (!livePreviewSent || forceSendLook)
            return true;
        if (prevAnchor.x != nextAnchor.x || prevAnchor.y != nextAnchor.y)
            return true;
        const wchar_t* a = prevProfileId ? prevProfileId : L"";
        const wchar_t* b = nextProfileId ? nextProfileId : L"";
        return _wcsicmp(a, b) != 0;
    }
} // namespace winrings
