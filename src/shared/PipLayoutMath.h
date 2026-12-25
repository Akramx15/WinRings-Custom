#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

#include "RadialMath.h"

namespace winrings
{
    struct PipCardAnatomy
    {
        RectD headerRect{};
        RectD iconRect{};
        RectD titleRect{};
        RectD closeBtnRect{};
        RectD thumbViewportRect{};
    };

    struct PipPixelRect
    {
        int left = 0;
        int top = 0;
        int right = 0;
        int bottom = 0;
    };

    inline constexpr double kMinPipThumbnailScale = 0.70;
    inline constexpr double kMaxPipThumbnailScale = 1.50;
    inline constexpr double kMinPipHoverZoomScale = 1.05;
    inline constexpr double kMaxPipHoverZoomScale = 1.50;
    inline constexpr double kDefaultPipHoverZoomScale = 1.25;
    inline constexpr double kBasePipSingleWidthDip = 192.0;
    inline constexpr double kBasePipSingleHeightDip = 128.0;

    struct PipCardSizeDip
    {
        double width = kBasePipSingleWidthDip;
        double height = kBasePipSingleHeightDip;
    };

    // Single source of truth for the real 1:1 DIP dimensions of a single PIP preview window.
    // Used by both the live RingOverlay PIP layout and the Settings General tab 1:1 size preview.
    inline PipCardSizeDip ComputeSinglePipCardSizeDip(double thumbnailScale) noexcept
    {
        const double s = std::clamp(thumbnailScale, kMinPipThumbnailScale, kMaxPipThumbnailScale);
        return PipCardSizeDip{
            std::round(kBasePipSingleWidthDip * s),
            std::round(kBasePipSingleHeightDip * s)
        };
    }

    inline double ThumbnailScaleToSliderFraction(double thumbnailScale) noexcept
    {
        const double s = std::clamp(thumbnailScale, kMinPipThumbnailScale, kMaxPipThumbnailScale);
        return (s - kMinPipThumbnailScale) / (kMaxPipThumbnailScale - kMinPipThumbnailScale);
    }

    // Converts a [0..1] slider fraction to thumbnailScale snapped to crisp 5% (0.05) increments.
    inline double SliderFractionToThumbnailScale(double frac) noexcept
    {
        const double f = std::clamp(frac, 0.0, 1.0);
        const double raw = kMinPipThumbnailScale + f * (kMaxPipThumbnailScale - kMinPipThumbnailScale);
        const double snapped = std::round(raw * 20.0) / 20.0;
        return std::clamp(snapped, kMinPipThumbnailScale, kMaxPipThumbnailScale);
    }

    inline double PipHoverZoomScaleToSliderFraction(double zoomScale) noexcept
    {
        const double s = std::clamp(zoomScale, kMinPipHoverZoomScale, kMaxPipHoverZoomScale);
        return (s - kMinPipHoverZoomScale) / (kMaxPipHoverZoomScale - kMinPipHoverZoomScale);
    }

    // Converts a [0..1] slider fraction to hover zoom multiplier snapped to crisp 5% (0.05) increments.
    inline double SliderFractionToPipHoverZoomScale(double frac) noexcept
    {
        const double f = std::clamp(frac, 0.0, 1.0);
        const double raw = kMinPipHoverZoomScale + f * (kMaxPipHoverZoomScale - kMinPipHoverZoomScale);
        const double snapped = std::round(raw * 20.0) / 20.0;
        return std::clamp(snapped, kMinPipHoverZoomScale, kMaxPipHoverZoomScale);
    }

    inline double ResolveTargetPipHoverScale(bool hoverZoomEnabled, double hoverZoomScale) noexcept
    {
        if (!hoverZoomEnabled)
            return 1.0;
        return std::clamp(hoverZoomScale, kMinPipHoverZoomScale, kMaxPipHoverZoomScale);
    }

    inline constexpr bool IsUsableDwmThumbSourceSize(int srcW, int srcH) noexcept
    {
        return srcW >= 48 && srcH >= 36;
    }

    inline PipPixelRect ComputePipThumbFitRectPx(int viewW, int viewH, int srcW, int srcH) noexcept
    {
        const int safeW = (std::max)(1, viewW);
        const int safeH = (std::max)(1, viewH);
        if (srcW <= 0 || srcH <= 0)
            return PipPixelRect{ 0, 0, safeW, safeH };

        const double scale = (std::min)(
            static_cast<double>(safeW) / static_cast<double>(srcW),
            static_cast<double>(safeH) / static_cast<double>(srcH));
        const int fitW = (std::max)(1, (std::min)(safeW, static_cast<int>(std::llround(srcW * scale))));
        const int fitH = (std::max)(1, (std::min)(safeH, static_cast<int>(std::llround(srcH * scale))));
        const int left = (safeW - fitW) / 2;
        const int top = (safeH - fitH) / 2;
        return PipPixelRect{ left, top, left + fitW, top + fitH };
    }

    inline PipCardAnatomy ComputePipCardAnatomy(const RectD& cardRect, bool isTitleColumn) noexcept
    {
        PipCardAnatomy a{};
        if (isTitleColumn)
        {
            a.headerRect = cardRect;
            const double cy = cardRect.top + cardRect.height * 0.5;
            const double iconSz = 16.0;
            a.iconRect = RectD{ cardRect.left + 8.0, cy - iconSz * 0.5, iconSz, iconSz };
            constexpr double kCloseSz = 18.0;
            a.closeBtnRect = RectD{
                cardRect.Right() - kCloseSz - 6.0,
                cy - kCloseSz * 0.5,
                kCloseSz,
                kCloseSz
            };
            const double titleL = a.iconRect.Right() + 6.0;
            const double titleR = (std::max)(titleL + 8.0, a.closeBtnRect.left - 4.0);
            a.titleRect = RectD{ titleL, cardRect.top, titleR - titleL, cardRect.height };
            a.thumbViewportRect = RectD{};
            return a;
        }

        constexpr double kHeaderH = 26.0;
        constexpr double kPad = 6.0;
        constexpr double kCloseSz = 18.0;
        constexpr double kIconSz = 14.0;

        a.headerRect = RectD{ cardRect.left, cardRect.top, cardRect.width, kHeaderH };
        a.iconRect = RectD{ cardRect.left + 8.0, cardRect.top + (kHeaderH - kIconSz) * 0.5, kIconSz, kIconSz };
        a.closeBtnRect = RectD{
            cardRect.Right() - kCloseSz - 4.0,
            cardRect.top + (kHeaderH - kCloseSz) * 0.5,
            kCloseSz,
            kCloseSz
        };
        const double titleL = a.iconRect.Right() + 6.0;
        const double titleR = (std::max)(titleL + 8.0, a.closeBtnRect.left - 4.0);
        a.titleRect = RectD{ titleL, cardRect.top + 1.0, titleR - titleL, kHeaderH - 2.0 };

        const double vpL = cardRect.left + kPad;
        const double vpT = cardRect.top + kHeaderH + 1.0;
        const double vpW = (std::max)(16.0, cardRect.width - kPad * 2.0);
        const double vpH = (std::max)(16.0, cardRect.height - kHeaderH - kPad - 1.0);
        a.thumbViewportRect = RectD{ vpL, vpT, vpW, vpH };
        return a;
    }

    inline bool HitTestPipCloseButton(PointD ptDip, const RectD& cardRect, bool isTitleColumn, double hitPadDip = 2.0) noexcept
    {
        const PipCardAnatomy a = ComputePipCardAnatomy(cardRect, isTitleColumn);
        if (a.closeBtnRect.width <= 0.0 || a.closeBtnRect.height <= 0.0)
            return false;
        return ptDip.x >= a.closeBtnRect.left - hitPadDip &&
            ptDip.x <= a.closeBtnRect.Right() + hitPadDip &&
            ptDip.y >= a.closeBtnRect.top - hitPadDip &&
            ptDip.y <= a.closeBtnRect.Bottom() + hitPadDip;
    }

    // Computes crisp, non-overlapping Windows 11-style PIP preview card rects arranged along a single
    // concentric curve hugging the ring at an exact uniform clearance (14 DIP), centered symmetrically
    // on the radial line from Ring Center -> Hovered Icon.
    // - Odd counts (1, 3, 5...): middle card sits directly on the radial line; pairs curve outward.
    // - Even counts (2, 4, 6...): inner pair straddles the radial line symmetrically; pairs curve outward.
    // - Near a monitor work-area edge, shifts the curve cleanly along the ring into open space so cards
    //   never stack onto the ring or clip off-screen.
    inline std::vector<RectD> ComputePipPreviewCardRects(
        double centerX,
        double centerY,
        double overlaySizeDip,
        double baseAngleRad,
        double mainRingOuterR,
        double thumbnailScale,
        int itemCount,
        const RectD& workAreaLocalDip)
    {
        const int count = std::clamp(itemCount, 0, 9);
        std::vector<RectD> rects;
        if (count <= 0)
            return rects;

        const double s = std::clamp(thumbnailScale, 0.70, 1.50);
        constexpr double kGap = 10.0;
        constexpr double kRingClear = 14.0;
        constexpr double kEdgePad = 8.0;

        // Effective bounds = intersection of overlay canvas [8..overlaySize-8] and monitor work area.
        const double minX = (std::max)(kEdgePad, workAreaLocalDip.left + kEdgePad);
        const double minY = (std::max)(kEdgePad, workAreaLocalDip.top + kEdgePad);
        const double maxX = (std::min)(overlaySizeDip - kEdgePad, workAreaLocalDip.Right() - kEdgePad);
        const double maxY = (std::min)(overlaySizeDip - kEdgePad, workAreaLocalDip.Bottom() - kEdgePad);

        // Base card dimensions scale gently with window count so 1..9 windows curve cleanly around the ring.
        double baseW = 192.0;
        double baseH = 128.0;
        if (count >= 6)
        {
            baseW = 136.0;
            baseH = 90.0;
        }
        else if (count >= 4)
        {
            baseW = 150.0;
            baseH = 100.0;
        }
        else if (count >= 2)
        {
            baseW = 168.0;
            baseH = 112.0;
        }

        // True 1:1 scaled card dimensions; only compact in the fallback loop below if 1:1
        // genuinely cannot fit inside the overlay canvas or monitor work area at this angle.
        const double rawW = baseW * s;
        const double rawH = baseH * s;

        auto rectDistToCenter = [&](const RectD& rc) noexcept -> double {
            const double qx = std::clamp(centerX, rc.left, rc.Right());
            const double qy = std::clamp(centerY, rc.top, rc.Bottom());
            return std::hypot(qx - centerX, qy - centerY);
        };

        auto rectsOverlap = [&](const RectD& a, const RectD& b, double gap) noexcept -> bool {
            return !(a.Right() + gap <= b.left || b.Right() + gap <= a.left ||
                     a.Bottom() + gap <= b.top || b.Bottom() + gap <= a.top);
        };

        auto solveRayDistance = [&](double dirX, double dirY, double w, double h) noexcept -> double {
            const double targetClear = mainRingOuterR + kRingClear;
            double lo = targetClear;
            double hi = targetClear + std::hypot(w * 0.5, h * 0.5) + 4.0;
            for (int iter = 0; iter < 24; ++iter)
            {
                const double mid = (lo + hi) * 0.5;
                const RectD cand{
                    centerX + mid * dirX - w * 0.5,
                    centerY + mid * dirY - h * 0.5,
                    w, h
                };
                if (rectDistToCenter(cand) < targetClear)
                    lo = mid;
                else
                    hi = mid;
            }
            return hi;
        };

        struct PlacedCard
        {
            RectD rect{};
            double angleRad = 0.0;
        };

        auto cardAtAngle = [&](double rad, double w, double h) noexcept -> PlacedCard {
            const double cosR = std::cos(rad);
            const double sinR = std::sin(rad);
            const double d = solveRayDistance(cosR, sinR, w, h);
            return PlacedCard{
                RectD{
                    std::round(centerX + d * cosR - w * 0.5),
                    std::round(centerY + d * sinR - h * 0.5),
                    w,
                    h
                },
                rad
            };
        };

        auto fitsInBounds = [&](const std::vector<PlacedCard>& cards) noexcept -> bool {
            for (const auto& c : cards)
            {
                if (c.rect.left < minX - 0.5 || c.rect.Right() > maxX + 0.5 ||
                    c.rect.top < minY - 0.5 || c.rect.Bottom() > maxY + 0.5)
                {
                    return false;
                }
            }
            return true;
        };

        auto buildCurveAtAnchor = [&](double anchorRad, double w, double h, bool& outClean) -> std::vector<PlacedCard> {
            std::vector<PlacedCard> placed;
            placed.reserve(static_cast<size_t>(count));
            outClean = true;

            if (count == 1)
            {
                placed.push_back(cardAtAngle(anchorRad, w, h));
                return placed;
            }

            auto overlapsAny = [&](const RectD& cand, const std::vector<PlacedCard>& existing) noexcept -> bool {
                for (const auto& e : existing)
                {
                    if (rectsOverlap(cand, e.rect, kGap))
                        return true;
                }
                return false;
            };

            auto findNextOnCurve = [&](double fromRad, double dir, const std::vector<PlacedCard>& existing, bool& found) -> PlacedCard {
                found = false;
                double step = 0.04;
                while (step < kPi)
                {
                    const PlacedCard cand = cardAtAngle(fromRad + dir * step, w, h);
                    if (!overlapsAny(cand.rect, existing))
                    {
                        found = true;
                        break;
                    }
                    step += 0.04;
                }
                if (!found)
                    return cardAtAngle(fromRad + dir * kPi, w, h);

                double lo = (std::max)(0.01, step - 0.04);
                double hi = step;
                for (int iter = 0; iter < 16; ++iter)
                {
                    const double mid = (lo + hi) * 0.5;
                    const PlacedCard cand = cardAtAngle(fromRad + dir * mid, w, h);
                    if (overlapsAny(cand.rect, existing))
                        lo = mid;
                    else
                        hi = mid;
                }
                return cardAtAngle(fromRad + dir * hi, w, h);
            };

            double leftAnchor = anchorRad;
            double rightAnchor = anchorRad;

            if ((count % 2) == 1)
            {
                placed.push_back(cardAtAngle(anchorRad, w, h));
            }
            else
            {
                double half = 0.02;
                bool pairFound = false;
                while (half < kPi * 0.5)
                {
                    const PlacedCard cL = cardAtAngle(anchorRad - half, w, h);
                    const PlacedCard cR = cardAtAngle(anchorRad + half, w, h);
                    if (!rectsOverlap(cL.rect, cR.rect, kGap))
                    {
                        pairFound = true;
                        break;
                    }
                    half += 0.02;
                }
                if (!pairFound)
                {
                    outClean = false;
                }
                else
                {
                    double lo = (std::max)(0.005, half - 0.02);
                    double hi = half;
                    for (int iter = 0; iter < 16; ++iter)
                    {
                        const double mid = (lo + hi) * 0.5;
                        const PlacedCard cL = cardAtAngle(anchorRad - mid, w, h);
                        const PlacedCard cR = cardAtAngle(anchorRad + mid, w, h);
                        if (rectsOverlap(cL.rect, cR.rect, kGap))
                            lo = mid;
                        else
                            hi = mid;
                    }
                    half = hi;
                }
                placed.push_back(cardAtAngle(anchorRad - half, w, h));
                placed.push_back(cardAtAngle(anchorRad + half, w, h));
                leftAnchor = anchorRad - half;
                rightAnchor = anchorRad + half;
            }

            while (static_cast<int>(placed.size()) < count)
            {
                bool okL = false;
                const PlacedCard nextL = findNextOnCurve(leftAnchor, -1.0, placed, okL);
                if (!okL)
                    outClean = false;
                placed.push_back(nextL);
                leftAnchor = nextL.angleRad;

                if (static_cast<int>(placed.size()) < count)
                {
                    bool okR = false;
                    const PlacedCard nextR = findNextOnCurve(rightAnchor, +1.0, placed, okR);
                    if (!okR)
                        outClean = false;
                    placed.push_back(nextR);
                    rightAnchor = nextR.angleRad;
                }
            }

            std::sort(placed.begin(), placed.end(), [anchorRad](const PlacedCard& a, const PlacedCard& b) {
                return (a.angleRad - anchorRad) < (b.angleRad - anchorRad);
            });
            return placed;
        };

        // Try exact 1:1 scale first, then gently compact ONLY if needed for extreme counts / tight monitor edges.
        const double scaleTiers[] = { 1.0, 0.92, 0.84, 0.76, 0.68 };
        std::vector<PlacedCard> bestPlaced;

        for (double tier : scaleTiers)
        {
            const double w = std::round((std::max)(88.0, rawW * tier));
            const double h = std::round((std::max)(58.0, rawH * tier));

            // 1. Ideal placement: strictly centered on baseAngleRad (exact radial center line).
            bool clean = false;
            std::vector<PlacedCard> ideal = buildCurveAtAnchor(baseAngleRad, w, h, clean);
            if (bestPlaced.empty())
                bestPlaced = ideal;

            if (clean && fitsInBounds(ideal))
            {
                bestPlaced = std::move(ideal);
                break;
            }

            // 2. If near a monitor edge, find the smallest angular shift along the ring curve that fits cleanly.
            if (clean)
            {
                bool foundShifted = false;
                for (int deg = 10; deg <= 180 && !foundShifted; deg += 10)
                {
                    const double delta = static_cast<double>(deg) * (kPi / 180.0);
                    const double dirs[2] = { -1.0, 1.0 };
                    for (double dir : dirs)
                    {
                        bool shiftClean = false;
                        std::vector<PlacedCard> shifted = buildCurveAtAnchor(baseAngleRad + dir * delta, w, h, shiftClean);
                        if (shiftClean && fitsInBounds(shifted))
                        {
                            bestPlaced = std::move(shifted);
                            foundShifted = true;
                            break;
                        }
                    }
                }
                if (foundShifted)
                    break;
            }
        }

        // 3. Final safety clamp for severely constrained work areas (e.g. tiny synthetic viewport tests).
        rects.reserve(bestPlaced.size());
        for (const auto& c : bestPlaced)
        {
            RectD rc = c.rect;
            if (maxX - minX >= rc.width)
                rc.left = std::clamp(rc.left, minX, maxX - rc.width);
            else
                rc.left = (minX + maxX - rc.width) * 0.5;

            if (maxY - minY >= rc.height)
                rc.top = std::clamp(rc.top, minY, maxY - rc.height);
            else
                rc.top = (minY + maxY - rc.height) * 0.5;

            if (rectDistToCenter(rc) < mainRingOuterR + 4.0)
            {
                const double cosA = std::cos(baseAngleRad);
                const double rightCandidate = centerX + mainRingOuterR + kRingClear;
                const double leftCandidate = centerX - mainRingOuterR - kRingClear - rc.width;
                if (rightCandidate + rc.width <= maxX && (cosA >= 0.0 || leftCandidate < minX))
                    rc.left = rightCandidate;
                else if (leftCandidate >= minX)
                    rc.left = leftCandidate;
            }
            rc.left = std::round(rc.left);
            rc.top = std::round(rc.top);
            rects.push_back(rc);
        }
        return rects;
    }

    // Computes the live visual & hit-test rects for PIP cards when one card is smoothly scaling up
    // on hover (cardScales[i] in [1.0 .. 1.5]):
    // - Expands the hovered card radially OUTWARD from the ring so its inner edge never overlaps the ring.
    // - Clamps cleanly inside the overlay canvas & monitor work area so it never clips itself off.
    // - Gently glides adjacent non-hovered PIP cards aside along the tangent when needed so zero cards
    //   overlap each other or bleed live DWM thumbnails across a hovered card's glass header.
    inline std::vector<RectD> ComputeExpandedPipCardRects(
        const std::vector<RectD>& baseRects,
        const std::vector<double>& cardScales,
        int hoveredIndex,
        double centerX,
        double centerY,
        double overlaySizeDip,
        double mainRingOuterR,
        const RectD& workAreaLocalDip)
    {
        std::vector<RectD> out = baseRects;
        if (out.empty())
            return out;

        constexpr double kEdgePad = 8.0;
        constexpr double kMinHoverGap = 8.0;
        const double minX = (std::max)(kEdgePad, workAreaLocalDip.left + kEdgePad);
        const double minY = (std::max)(kEdgePad, workAreaLocalDip.top + kEdgePad);
        const double maxX = (std::min)(overlaySizeDip - kEdgePad, workAreaLocalDip.Right() - kEdgePad);
        const double maxY = (std::min)(overlaySizeDip - kEdgePad, workAreaLocalDip.Bottom() - kEdgePad);

        auto clampToBounds = [&](RectD rc) noexcept -> RectD {
            const double availW = (std::max)(16.0, maxX - minX);
            const double availH = (std::max)(16.0, maxY - minY);
            if (rc.width > availW || rc.height > availH)
            {
                const double fit = (std::min)(availW / rc.width, availH / rc.height);
                const double cx = rc.left + rc.width * 0.5;
                const double cy = rc.top + rc.height * 0.5;
                rc.width = std::round(rc.width * fit);
                rc.height = std::round(rc.height * fit);
                rc.left = cx - rc.width * 0.5;
                rc.top = cy - rc.height * 0.5;
            }
            if (maxX - minX >= rc.width)
                rc.left = std::clamp(rc.left, minX, maxX - rc.width);
            else
                rc.left = (minX + maxX - rc.width) * 0.5;

            if (maxY - minY >= rc.height)
                rc.top = std::clamp(rc.top, minY, maxY - rc.height);
            else
                rc.top = (minY + maxY - rc.height) * 0.5;

            rc.left = std::round(rc.left);
            rc.top = std::round(rc.top);
            rc.width = std::round(rc.width);
            rc.height = std::round(rc.height);
            return rc;
        };

        auto rectDistToCenter = [&](const RectD& rc) noexcept -> double {
            const double qx = std::clamp(centerX, rc.left, rc.Right());
            const double qy = std::clamp(centerY, rc.top, rc.Bottom());
            return std::hypot(qx - centerX, qy - centerY);
        };

        int primaryExpandedIdx = -1;
        double maxScaleSeen = 1.001;

        for (size_t i = 0; i < out.size(); ++i)
        {
            const double rawScale = (i < cardScales.size()) ? cardScales[i] : 1.0;
            const double s = std::clamp(rawScale, 1.0, kMaxPipHoverZoomScale);
            if (s <= 1.001)
                continue;

            if (static_cast<int>(i) == hoveredIndex || (primaryExpandedIdx < 0 && s > maxScaleSeen))
            {
                primaryExpandedIdx = static_cast<int>(i);
                maxScaleSeen = s;
            }

            const RectD& base = baseRects[i];
            const double baseCx = base.left + base.width * 0.5;
            const double baseCy = base.top + base.height * 0.5;
            const double vx = baseCx - centerX;
            const double vy = baseCy - centerY;
            const double vLen = std::hypot(vx, vy);
            const double dirX = (vLen > 1e-4) ? (vx / vLen) : 0.0;
            const double dirY = (vLen > 1e-4) ? (vy / vLen) : -1.0;

            const double newW = std::round(base.width * s);
            const double newH = std::round(base.height * s);
            // Push center radially outward by half the projected radial growth so the inner edge stays anchored
            // at the exact ring clearance curve instead of expanding backward into the ring.
            const double radialShift = 0.5 * (std::abs(dirX) * (newW - base.width) + std::abs(dirY) * (newH - base.height));
            const double newCx = baseCx + dirX * radialShift;
            const double newCy = baseCy + dirY * radialShift;

            out[i] = clampToBounds(RectD{ newCx - newW * 0.5, newCy - newH * 0.5, newW, newH });
        }

        // In multi-window PIP, gently nudge adjacent non-hovered cards aside so no two cards overlap.
        if (out.size() > 1 && primaryExpandedIdx >= 0 && primaryExpandedIdx < static_cast<int>(out.size()))
        {
            const size_t pIdx = static_cast<size_t>(primaryExpandedIdx);
            const RectD& hero = out[pIdx];
            const double heroCx = hero.left + hero.width * 0.5;
            const double heroCy = hero.top + hero.height * 0.5;

            for (size_t i = 0; i < out.size(); ++i)
            {
                if (i == pIdx)
                    continue;
                RectD& nb = out[i];
                const bool overlaps =
                    !(hero.Right() + kMinHoverGap <= nb.left || nb.Right() + kMinHoverGap <= hero.left ||
                      hero.Bottom() + kMinHoverGap <= nb.top || nb.Bottom() + kMinHoverGap <= hero.top);
                if (!overlaps)
                    continue;

                const double nbCx = nb.left + nb.width * 0.5;
                const double nbCy = nb.top + nb.height * 0.5;
                const double penX = (hero.width * 0.5 + nb.width * 0.5 + kMinHoverGap) - std::abs(nbCx - heroCx);
                const double penY = (hero.height * 0.5 + nb.height * 0.5 + kMinHoverGap) - std::abs(nbCy - heroCy);

                RectD shifted = nb;
                if (penX <= penY)
                    shifted.left += (nbCx >= heroCx ? penX : -penX);
                else
                    shifted.top += (nbCy >= heroCy ? penY : -penY);

                shifted = clampToBounds(shifted);
                // Ensure nudged neighbor stays clear of the main ring too
                if (rectDistToCenter(shifted) < mainRingOuterR + 8.0)
                {
                    const double sCx = shifted.left + shifted.width * 0.5;
                    const double sCy = shifted.top + shifted.height * 0.5;
                    const double rvx = sCx - centerX;
                    const double rvy = sCy - centerY;
                    const double rvLen = std::hypot(rvx, rvy);
                    if (rvLen > 1e-4)
                    {
                        const double push = (mainRingOuterR + 10.0) - rectDistToCenter(shifted);
                        shifted.left += (rvx / rvLen) * push;
                        shifted.top += (rvy / rvLen) * push;
                        shifted = clampToBounds(shifted);
                    }
                }
                nb = shifted;
            }
        }

        return out;
    }

    // Determines whether m_hwnd's SetWindowRgn must include the solid center/drag disk
    // (during active OLE file drag or drag-to-reorder) so floating icons are never clipped in half.
    inline constexpr bool ShouldOverlayHitRegionCoverDragDisk(
        bool isDragActive,
        bool isReorderActive) noexcept
    {
        return isDragActive || isReorderActive;
    }
} // namespace winrings
