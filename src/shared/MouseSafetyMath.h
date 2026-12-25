#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

#include "RadialMath.h"

namespace winrings
{
    // Exact distance test for a concentric capsule-arc submenu track (Downloads, Folders, Search).
    inline bool IsPointInCapsuleArcDip(
        double dxDip,
        double dyDip,
        double centerDipX,
        double centerDipY,
        const IconArcLayout& arc,
        double padDip = 2.0) noexcept
    {
        if (arc.rects.empty() || arc.trackWidthDip <= 0.0)
            return false;

        const double maxDist = arc.trackWidthDip * 0.5 + (std::max)(0.0, padDip);
        if (arc.rects.size() == 1 || (arc.endAngleRad - arc.startAngleRad) <= 0.001)
        {
            const double cx = (arc.rects[0].left + arc.rects[0].width * 0.5) - centerDipX;
            const double cy = (arc.rects[0].top + arc.rects[0].height * 0.5) - centerDipY;
            return std::hypot(dxDip - cx, dyDip - cy) <= maxDist;
        }

        const double span = arc.endAngleRad - arc.startAngleRad;
        const double midAngle = arc.startAngleRad + span * 0.5;
        const double halfSpan = span * 0.5;

        double rel = std::atan2(dyDip, dxDip) - midAngle;
        while (rel > kPi)
            rel -= kTwoPi;
        while (rel < -kPi)
            rel += kTwoPi;

        const double clamped = midAngle + (std::clamp)(rel, -halfSpan, halfSpan);
        const double ax = arc.arcRadius * std::cos(clamped);
        const double ay = arc.arcRadius * std::sin(clamped);
        return std::hypot(dxDip - ax, dyDip - ay) <= maxDist;
    }

    // Strict geometric hit-test: returns true when the pointer lies inside the ring disk
    // (center deadzone, highlighted inner sector wedges, and icon annulus up to outerRadius + 2 DIP),
    // active drop zone during OLE drag, visible center/search pills, visible arc track, or visible
    // submenu window cards. Empty space outside outerRadius (and in the gap before the arc) always returns false.
    inline bool IsPointStrictlyOnRingSurface(
        double dxDip,
        double dyDip,
        double centerDipX,
        double centerDipY,
        double outerRadiusDip,
        double holeRadiusDip,
        bool isDragActive,
        bool hasCenterPill,
        const RectD& centerPillDip,
        bool hasSearchPill,
        const RectD& searchPillDip,
        bool hasArcTrack,
        const IconArcLayout& arcLayout,
        const std::vector<RectD>& submenuWindowCardsDip,
        double centerDeadzoneDip = 0.0) noexcept
    {
        const double dist = std::hypot(dxDip, dyDip);

        // During an active OLE file drag from Explorer, allow dropping into the center hole to pin.
        if (isDragActive && dist <= outerRadiusDip + 4.0)
            return true;

        (void)holeRadiusDip;
        (void)centerDeadzoneDip;

        // Full ring disk: center deadzone, highlighted inner sector wedges, and icon annulus.
        // Everything outside outerRadius + 2 DIP remains strictly click-through (unless on an arc/PIP/pill).
        if (dist <= outerRadiusDip + 2.0)
            return true;

        const PointD local{ centerDipX + dxDip, centerDipY + dyDip };
        auto rectContainsPad = [&](const RectD& rc, double pad) noexcept {
            if (rc.width <= 0.0 || rc.height <= 0.0)
                return false;
            return local.x >= rc.left - pad && local.x <= rc.Right() + pad &&
                local.y >= rc.top - pad && local.y <= rc.Bottom() + pad;
        };

        if (hasCenterPill && rectContainsPad(centerPillDip, 1.5))
            return true;
        if (hasSearchPill && rectContainsPad(searchPillDip, 1.5))
            return true;

        if (hasArcTrack && IsPointInCapsuleArcDip(dxDip, dyDip, centerDipX, centerDipY, arcLayout, 2.0))
            return true;

        if (!hasArcTrack)
        {
            for (const RectD& card : submenuWindowCardsDip)
            {
                if (rectContainsPad(card, 2.0))
                    return true;
            }
        }

        return false;
    }

    // Determines whether WinRings.Overlay.v1 MUST have WS_EX_TRANSPARENT set.
    // Returns true (100% OS-level click-through across all processes and Windows builds) whenever
    // the ring is closed, in hold-trigger mode, or the pointer is not directly on the ring.
    inline constexpr bool ShouldOverlayBeClickThrough(
        bool isOpen,
        bool isLockedOpen,
        bool isPointOnRing,
        bool isDragOrReorderActive,
        bool isContextMenuOpen) noexcept
    {
        if (!isOpen)
            return true;
        if (isDragOrReorderActive || isContextMenuOpen)
            return false;
        if (!isLockedOpen)
            return true;
        return !isPointOnRing;
    }

    // Determines whether an overlay holding Win32 mouse capture must immediately release it.
    // Never cancels capture if a matching WM_LBUTTONUP is already queued for the overlay window.
    inline constexpr bool ShouldAutoReleaseOverlayCapture(
        bool hasCapture,
        bool leftButtonDown,
        bool isOpen,
        bool isLockedOpen,
        bool hasQueuedLeftUp = false) noexcept
    {
        if (!hasCapture)
            return false;
        if (!isOpen || !isLockedOpen)
            return true;
        return !leftButtonDown && !hasQueuedLeftUp;
    }

    // Pure model of Win32 WM_LBUTTONUP + synchronous ReleaseCapture() -> WM_CAPTURECHANGED ordering:
    // Because ReleaseCapture() synchronously invokes WM_CAPTURECHANGED inside WndProc, callers MUST
    // snapshot and clear pending press/reorder state BEFORE releasing capture, otherwise WM_CAPTURECHANGED
    // treats the release as an external cancel and drops every click and reorder.
    struct OverlayPressReleaseResult
    {
        bool commitReorder = false;
        bool commitPress = false;
        bool cancelledByCaptureChanged = false;
    };

    inline constexpr OverlayPressReleaseResult SimulateOverlayLeftButtonUpOrder(
        bool hadPendingPress,
        bool hadPendingReorder,
        bool clearedStateBeforeReleaseCapture) noexcept
    {
        bool activePress = hadPendingPress;
        bool activeReorder = hadPendingReorder;
        bool cancelled = false;

        if (!clearedStateBeforeReleaseCapture)
        {
            // Synchronous WM_CAPTURECHANGED sees active press/reorder and wipes both.
            if (activeReorder || activePress)
            {
                activeReorder = false;
                activePress = false;
                cancelled = true;
            }
        }

        return OverlayPressReleaseResult{
            activeReorder,
            !activeReorder && activePress,
            cancelled
        };
    }

    enum class DismissedPressSource : uint8_t
    {
        None = 0,
        Keyboard = 1,
        MouseButton = 2,
        RightLeftChord = 3
    };

    // Guard for Right+Left chord trigger in WH_MOUSE_LL:
    // Left-click down may ONLY be swallowed when a Right+Left chord binding is matched AND both
    // the hook state and OS hardware state (GetAsyncKeyState(VK_RBUTTON)) confirm Right is held.
    inline constexpr bool CanSwallowLeftDownForRightLeftChord(
        bool hasMatchingChordTrigger,
        bool hookRightDown,
        bool asyncRightDown,
        bool triggerAlreadyHeld) noexcept
    {
        return hasMatchingChordTrigger && hookRightDown && asyncRightDown && !triggerAlreadyHeld;
    }

    // Guard for WM_LBUTTONUP in WH_MOUSE_LL:
    // Only swallow WM_LBUTTONUP if WinRings explicitly swallowed the matching WM_LBUTTONDOWN.
    inline constexpr bool CanSwallowLeftUpForRightLeftChord(
        bool swallowedLeftDownForChord) noexcept
    {
        return swallowedLeftDownForChord;
    }
} // namespace winrings
