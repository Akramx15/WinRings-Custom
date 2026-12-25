#pragma once

#include <algorithm>
#include <cmath>

#include "RadialMath.h"

namespace winrings
{
    inline constexpr double kOrbitalCenterDeadzoneDip = 10.0;
    inline constexpr double kOrbitalHoverOuterPadDip = 22.0;

    struct OrbitalMenuGeometry
    {
        PointD centerDip{};
        double orbitRadiusDip = 52.0;
        double buttonRadiusDip = 16.0;
        double haloInnerRadiusDip = 24.0;
        double haloOuterRadiusDip = 72.0;
        double startAngleRad = 0.0;
    };

    inline OrbitalMenuGeometry ComputeOrbitalMenuGeometry(
        PointD slotCenterDip,
        double slotAngleRad,
        double iconSizeDip,
        int actionCount) noexcept
    {
        OrbitalMenuGeometry g;
        g.centerDip = slotCenterDip;
        g.buttonRadiusDip = 15.5;
        g.haloInnerRadiusDip = (std::max)(26.0, iconSizeDip * 0.60);

        const double minCircumR = (actionCount > 1)
            ? (static_cast<double>(actionCount) * (g.buttonRadiusDip * 2.0 + 3.5) / kTwoPi)
            : 44.0;
        g.orbitRadiusDip = (std::max)(g.haloInnerRadiusDip + g.buttonRadiusDip + 3.5, minCircumR);
        g.haloOuterRadiusDip = g.orbitRadiusDip + g.buttonRadiusDip + 3.5;
        g.startAngleRad = slotAngleRad;
        return g;
    }

    inline PointD ComputeOrbitalButtonCenter(
        const OrbitalMenuGeometry& geom,
        int index,
        int actionCount) noexcept
    {
        const double a = geom.startAngleRad +
            ((actionCount > 0) ? (kTwoPi * static_cast<double>(index) / static_cast<double>(actionCount)) : 0.0);
        return PointD{
            geom.centerDip.x + geom.orbitRadiusDip * std::cos(a),
            geom.centerDip.y + geom.orbitRadiusDip * std::sin(a)
        };
    }

    inline bool IsPointInOrbitalMenuBounds(PointD localDip, const OrbitalMenuGeometry& geom) noexcept
    {
        return std::hypot(localDip.x - geom.centerDip.x, localDip.y - geom.centerDip.y) <=
            geom.haloOuterRadiusDip + kOrbitalHoverOuterPadDip;
    }

    // Returns:
    //   >= 0 : orbital action index (0..actionCount-1)
    //   -2   : center pivot icon (inside kOrbitalCenterDeadzoneDip)
    //   -1   : outside the orbital menu
    inline int HitTestOrbitalMenu(
        PointD localDip,
        const OrbitalMenuGeometry& geom,
        int actionCount) noexcept
    {
        if (actionCount <= 0)
            return -1;
        const double dx = localDip.x - geom.centerDip.x;
        const double dy = localDip.y - geom.centerDip.y;
        const double dist = std::hypot(dx, dy);
        if (dist > geom.haloOuterRadiusDip + kOrbitalHoverOuterPadDip)
            return -1;
        if (dist < kOrbitalCenterDeadzoneDip)
            return -2;

        // First check direct button circle hits (with 3 DIP forgiveness).
        const double hitR = geom.buttonRadiusDip + 3.0;
        for (int i = 0; i < actionCount; ++i)
        {
            const PointD bc = ComputeOrbitalButtonCenter(geom, i, actionCount);
            if (std::hypot(localDip.x - bc.x, localDip.y - bc.y) <= hitR)
                return i;
        }

        // Fall back to nearest angular slice inside the annulus so quick flicks always land cleanly.
        double rel = std::atan2(dy, dx) - geom.startAngleRad;
        while (rel < 0.0)
            rel += kTwoPi;
        while (rel >= kTwoPi)
            rel -= kTwoPi;
        const double slice = kTwoPi / static_cast<double>(actionCount);
        const int idx = static_cast<int>(std::floor((rel + slice * 0.5) / slice)) % actionCount;
        return std::clamp(idx, 0, actionCount - 1);
    }

    inline double ComputeOrbitalSlotAngleOffsetRad(
        int slotIndex,
        int targetSlotIndex,
        int slotCount,
        double progress) noexcept
    {
        const double p = std::clamp(progress, 0.0, 1.0);
        if (slotIndex == targetSlotIndex || slotCount <= 2 || targetSlotIndex < 0 || p <= 0.0)
            return 0.0;

        double diff = GetSlotAngle(slotIndex, slotCount) - GetSlotAngle(targetSlotIndex, slotCount);
        while (diff > kPi)
            diff -= kTwoPi;
        while (diff <= -kPi)
            diff += kTwoPi;

        const double absDiff = std::abs(diff);
        if (absDiff >= 1.55)
            return 0.0;

        const double dir = (diff >= 0.0) ? 1.0 : -1.0;
        return dir * 0.34 * (1.0 - absDiff / 1.55) * p;
    }

    inline double ComputeOrbitalTargetIconScale(double baseScale, double progress) noexcept
    {
        const double p = std::clamp(progress, 0.0, 1.0);
        return baseScale + (0.72 - baseScale) * p;
    }
} // namespace winrings
