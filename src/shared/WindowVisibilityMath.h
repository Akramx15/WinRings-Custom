#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace winrings
{
    struct PixelRect
    {
        long left = 0;
        long top = 0;
        long right = 0;
        long bottom = 0;

        constexpr long Width() const noexcept { return (right > left) ? (right - left) : 0; }
        constexpr long Height() const noexcept { return (bottom > top) ? (bottom - top) : 0; }
        constexpr bool IsEmpty() const noexcept { return Width() <= 0 || Height() <= 0; }
    };

    inline bool IsWindowUnobstructedOnTopLayer(
        const PixelRect& targetRect,
        const std::vector<PixelRect>& higherWindowRects,
        double maxAllowedOverlapFraction = 0.02) noexcept
    {
        if (targetRect.IsEmpty())
            return false;

        const double targetArea =
            static_cast<double>(targetRect.Width()) * static_cast<double>(targetRect.Height());
        const double maxOverlapArea = targetArea * (std::max)(0.0, maxAllowedOverlapFraction);

        for (const PixelRect& occ : higherWindowRects)
        {
            const long ix0 = (std::max)(targetRect.left, occ.left);
            const long iy0 = (std::max)(targetRect.top, occ.top);
            const long ix1 = (std::min)(targetRect.right, occ.right);
            const long iy1 = (std::min)(targetRect.bottom, occ.bottom);
            if (ix1 > ix0 && iy1 > iy0)
            {
                const double overlapArea =
                    static_cast<double>(ix1 - ix0) * static_cast<double>(iy1 - iy0);
                if (overlapArea > maxOverlapArea)
                    return false;
            }
        }
        return true;
    }

    enum class SlotClickAction : uint8_t
    {
        Activate = 0,
        Minimize = 1
    };

    inline constexpr SlotClickAction ResolveRunningWindowClickAction(
        bool clickActiveAppToMinimizeEnabled,
        bool shiftHeld,
        bool isMinimized,
        bool isVisible,
        bool isUnobstructedOnTopLayer) noexcept
    {
        if (clickActiveAppToMinimizeEnabled &&
            !shiftHeld &&
            !isMinimized &&
            isVisible &&
            isUnobstructedOnTopLayer)
        {
            return SlotClickAction::Minimize;
        }
        return SlotClickAction::Activate;
    }

    inline constexpr bool ShouldPromoteNewlyCreatedWindowToForeground(
        uint64_t nowTickMs,
        uint64_t launchExpireTickMs,
        bool isEligibleTopLevelWindow) noexcept
    {
        return isEligibleTopLevelWindow &&
            launchExpireTickMs > 0 &&
            nowTickMs <= launchExpireTickMs;
    }

    struct FlyoutOriginPx
    {
        int x = 0;
        int y = 0;
    };

    inline FlyoutOriginPx ComputeContextFlyoutOriginPx(
        bool avoidRingCircle,
        int anchorX,
        int anchorY,
        int ringCenterX,
        int ringCenterY,
        int ringOuterRadiusPx,
        double outwardAngleRad,
        int menuW,
        int menuH,
        const PixelRect& safeRect,
        int padPx,
        int gapPx) noexcept
    {
        const int minX = static_cast<int>(safeRect.left) + padPx;
        const int maxX = (std::max)(minX, static_cast<int>(safeRect.right) - menuW - padPx);
        const int minY = static_cast<int>(safeRect.top) + padPx;
        const int maxY = (std::max)(minY, static_cast<int>(safeRect.bottom) - menuH - padPx);

        if (!avoidRingCircle || ringOuterRadiusPx <= 0)
        {
            int x = anchorX;
            if (x + menuW > static_cast<int>(safeRect.right) - padPx)
                x = anchorX - menuW;
            x = std::clamp(x, minX, maxX);

            int y = anchorY;
            if (y + menuH > static_cast<int>(safeRect.bottom) - padPx)
                y = anchorY - menuH;
            y = std::clamp(y, minY, maxY);
            return FlyoutOriginPx{ x, y };
        }

        const double ux = std::cos(outwardAngleRad);
        const double uy = std::sin(outwardAngleRad);
        const int anchorRimX = ringCenterX + static_cast<int>(std::lround(ringOuterRadiusPx * ux));
        const int anchorRimY = ringCenterY + static_cast<int>(std::lround(ringOuterRadiusPx * uy));

        const int rightX = ringCenterX + ringOuterRadiusPx + gapPx;
        const bool fitsRight = (rightX + menuW <= static_cast<int>(safeRect.right) - padPx);
        const int leftX = ringCenterX - ringOuterRadiusPx - gapPx - menuW;
        const bool fitsLeft = (leftX >= static_cast<int>(safeRect.left) + padPx);
        const int topY = ringCenterY - ringOuterRadiusPx - gapPx - menuH;
        const bool fitsTop = (topY >= static_cast<int>(safeRect.top) + padPx);
        const int bottomY = ringCenterY + ringOuterRadiusPx + gapPx;
        const bool fitsBottom = (bottomY + menuH <= static_cast<int>(safeRect.bottom) - padPx);

        if (std::abs(ux) >= 0.35)
        {
            int chosenX = rightX;
            if (ux >= 0.0)
                chosenX = fitsRight ? rightX : (fitsLeft ? leftX : rightX);
            else
                chosenX = fitsLeft ? leftX : (fitsRight ? rightX : leftX);
            return FlyoutOriginPx{
                std::clamp(chosenX, minX, maxX),
                std::clamp(anchorRimY - menuH / 2, minY, maxY)
            };
        }

        if (uy < 0.0 && fitsTop)
        {
            return FlyoutOriginPx{
                std::clamp(anchorRimX - menuW / 2, minX, maxX),
                topY
            };
        }
        if (uy >= 0.0 && fitsBottom)
        {
            return FlyoutOriginPx{
                std::clamp(anchorRimX - menuW / 2, minX, maxX),
                bottomY
            };
        }

        const int sideX = fitsRight ? rightX : leftX;
        const int sideY = (uy < 0.0)
            ? (ringCenterY - ringOuterRadiusPx)
            : (ringCenterY + ringOuterRadiusPx - menuH);
        return FlyoutOriginPx{
            std::clamp(sideX, minX, maxX),
            std::clamp(sideY, minY, maxY)
        };
    }
} // namespace winrings
