#include <Windows.h>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "../src/shared/ClockFormat.h"
#include "../src/shared/CrashGuard.h"
#include "../src/shared/ElevationUtil.h"
#include "../src/shared/IconScaleMath.h"
#include "../src/shared/MouseSafetyMath.h"
#include "../src/shared/OrbitalMenuMath.h"
#include "../src/shared/PipLayoutMath.h"
#include "../src/shared/RadialMath.h"
#include "../src/shared/SetupPlanMath.h"
#include "../src/shared/RingThemeEngine.h"
#include "../src/shared/SearchMatch.h"
#include "../src/shared/SettingsLayoutMath.h"
#include "../src/shared/SlotMatching.h"
#include "../src/shared/StandaloneCompat.h"
#include "../src/shared/TriggerModel.h"
#include "../src/shared/WinRingsApi.h"
#include "../src/shared/WindowVisibilityMath.h"
#include "../src/shared/WinRingsConfig.h"
#include "../src/shared/WinRingsDeltaIpc.h"

using namespace winrings;

static int g_failures = 0;

static void CheckImpl(bool cond, const char* expr, const char* file, int line)
{
    if (!cond)
    {
        std::printf("FAIL [%s:%d]: %s\n", file, line, expr);
        ++g_failures;
    }
}

#define CHECK(cond) CheckImpl(static_cast<bool>(cond), #cond, __FILE__, __LINE__)

static void TestRadialMath()
{
    CHECK(CalculateSectorIndex(10.0, -10.0, 6, 18.0) == -1);
    CHECK(CalculateSectorIndex(0.0, -24.0, 8, 18.0) == 0);
    CHECK(CalculateSectorIndex(0.0, -80.0, 4, 18.0) == 0);
    CHECK(CalculateSectorIndex(80.0, 0.0, 4, 18.0) == 1);
    CHECK(CalculateSectorIndex(0.0, 80.0, 4, 18.0) == 2);
    CHECK(CalculateSectorIndex(-80.0, 0.0, 4, 18.0) == 3);
    CHECK(CalculateSectorIndex(100.0, 0.0, 0, 18.0) == -1);

    CHECK(StepIndex(-1, 6, -120) == 0);
    CHECK(StepIndex(-1, 6, 120) == 5);
    CHECK(StepIndex(5, 6, -120) == 0);
    CHECK(StepIndex(0, 6, 120) == 5);

    CHECK(StepScrollWindowOffset(0, 25, 8, -120) == 1);
    CHECK(StepScrollWindowOffset(0, 25, 8, 120) == 0);
    CHECK(StepScrollWindowOffset(17, 25, 8, -120) == 17);
    CHECK(StepScrollWindowOffset(5, 25, 8, 120) == 4);

    // startAtBaseAngle anchors item 0 directly at baseAngleRad and flows sequentially clockwise.
    const double baseAng = -kPi / 3.0;
    const IconArcLayout anchored = ComputeIconArcLayout(540.0, 540.0, baseAng, 149.6, 6, 44.0, 12.0, 4.01426, false, true);
    CHECK(anchored.angles.size() == 6);
    CHECK(std::abs(anchored.angles[0] - baseAng) < 1e-9);
    CHECK(std::abs(anchored.startAngleRad - baseAng) < 1e-9);
    for (size_t i = 1; i < anchored.angles.size(); ++i)
        CHECK(anchored.angles[i] > anchored.angles[i - 1]);

    const auto arc = GetOuterArcCenters(340.0, 340.0, -kPi / 2.0, 200.0, 14);
    CHECK(arc.size() == 9);
    CHECK(std::abs(arc[0].x - 340.0) < 0.1);
    CHECK(std::abs(arc[0].y - 140.0) < 0.1);

    const PointD origin{ 340.0, 260.0 };
    const RectD submenu{ 280.0, 80.0, 120.0, 80.0 };
    CHECK(IsPointInHoverCorridor({ 340.0, 200.0 }, origin, submenu));
    CHECK(IsPointInHoverCorridor({ 320.0, 110.0 }, origin, submenu));
    CHECK(!IsPointInHoverCorridor({ 340.0, 360.0 }, origin, submenu));
    // Must not overshoot far past the submenu target rect.
    CHECK(!IsPointInHoverCorridor({ 340.0, 10.0 }, origin, submenu));
    // When origin is inside the expanded rect, must not project a 360-degree wraparound cone outside it.
    CHECK(!IsPointInHoverCorridor({ 340.0, 220.0 }, { 340.0, 120.0 }, submenu));
    CHECK(!IsPointInHoverCorridor({ 100.0, 120.0 }, { 340.0, 120.0 }, submenu));

    const RectD workArea{ 0.0, 30.0, 1920.0, 1050.0 };
    const auto clamped = ClampRingCenter(20.0, 10.0, 160.0, workArea);
    CHECK(std::abs(clamped.x - 160.0) < 0.01);
    CHECK(std::abs(clamped.y - 190.0) < 0.01);

    CHECK(std::abs(EaseOutCubic(0.0) - 0.0) < 1e-6);
    CHECK(std::abs(EaseOutCubic(1.0) - 1.0) < 1e-6);
    CHECK(EaseOutCubic(0.5) > 0.5);
}

static bool RectIntersectsCircle(RectD r, PointD c, double radius) noexcept
{
    const double closestX = std::clamp(c.x, r.left, r.Right());
    const double closestY = std::clamp(c.y, r.top, r.Bottom());
    return std::hypot(closestX - c.x, closestY - c.y) < radius;
}

static void TestDownloadsAndSubmenuHoverTransitions()
{
    constexpr double kOverlay = 680.0;
    constexpr PointD kCenter{ 340.0, 340.0 };
    constexpr double kDeadzone = 18.0;
    constexpr double kRingR = 112.0;
    constexpr double kIconSize = 42.0;
    const double mainRingOuterR = MainRingOuterRadius(kRingR, kIconSize);
    CHECK(std::abs(mainRingOuterR - 145.0) < 0.01);

    const RingGeometry defaultGeo = ComputeRingGeometry(8, 115.0, 44.0, 18.0);
    CHECK(std::abs(defaultGeo.ringRadius - 115.0) < 0.01);
    CHECK(std::abs(defaultGeo.outerRadius - 149.0) < 0.01);
    CHECK(defaultGeo.holeRadius > 18.0 && defaultGeo.holeRadius < defaultGeo.bandRadius);

    const IconArcLayout topSearchArc = ComputeIconArcLayout(kCenter.x, kCenter.y, -kPi * 0.5, defaultGeo.outerRadius, 6);
    CHECK(topSearchArc.rects.size() == 6);
    CHECK(std::abs(topSearchArc.trackWidthDip - 56.0) < 0.01);
    CHECK(std::abs((topSearchArc.startAngleRad + topSearchArc.endAngleRad) * 0.5 - (-kPi * 0.5)) < 0.01);

    // 1. Exact Bug 1 reproduction: Downloads (Folder, slot 1) with 8 items in 3-, 6-, 8-, and 14-slot rings.
    const int ringSizes[] = { 3, 6, 8, 14 };
    for (int slotCount : ringSizes)
    {
        const int downloadsSlot = 1;
        const double dlAngle = GetSlotAngle(downloadsSlot, slotCount);
        const auto cards = ComputeFolderSubmenuRects(kCenter.x, kCenter.y, dlAngle, kRingR, kIconSize, 8);
        CHECK(cards.size() == 8);
        const RectD bounds = ComputeUnionBounds(cards);

        for (const auto& card : cards)
            CHECK(!RectIntersectsCircle(card, kCenter, mainRingOuterR));

        const PointD origins[2] = {
            { kCenter.x + 22.0 * std::cos(dlAngle), kCenter.y + 22.0 * std::sin(dlAngle) },
            GetSlotCenter(kCenter.x, kCenter.y, kRingR, downloadsSlot, slotCount)
        };

        for (const PointD& origin : origins)
        {
            for (int other = 0; other < slotCount; ++other)
            {
                if (other == downloadsSlot)
                    continue;
                const double otherAngle = GetSlotAngle(other, slotCount);
                const PointD testPts[3] = {
                    GetSlotCenter(kCenter.x, kCenter.y, kRingR, other, slotCount),
                    { kCenter.x + 55.0 * std::cos(otherAngle), kCenter.y + 55.0 * std::sin(otherAngle) },
                    { kCenter.x + (mainRingOuterR - 2.0) * std::cos(otherAngle), kCenter.y + (mainRingOuterR - 2.0) * std::sin(otherAngle) }
                };
                for (const PointD& pt : testPts)
                {
                    const auto res = ResolveRingHover(
                        pt, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
                        downloadsSlot, downloadsSlot, origin, cards, bounds, false);
                    CHECK(res.selectedSlot == other);
                    CHECK(res.selectedSubIndex == -1);
                    CHECK(!res.keepExistingSubmenu);
                }
            }

            const PointD deadzonePts[4] = {
                kCenter,
                { kCenter.x + 10.0, kCenter.y - 6.0 },
                { kCenter.x, kCenter.y - kDeadzone },
                { kCenter.x + (kDeadzone - 0.5) * std::cos(dlAngle), kCenter.y + (kDeadzone - 0.5) * std::sin(dlAngle) }
            };
            for (const PointD& pt : deadzonePts)
            {
                const auto res = ResolveRingHover(
                    pt, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
                    downloadsSlot, downloadsSlot, origin, cards, bounds, false);
                CHECK(res.selectedSlot == -1);
                CHECK(res.selectedSubIndex == -1);
                CHECK(!res.keepExistingSubmenu);
            }
        }

        const PointD dlCenter = GetSlotCenter(kCenter.x, kCenter.y, kRingR, downloadsSlot, slotCount);
        const PointD bridgePt{ kCenter.x + 165.0 * std::cos(dlAngle), kCenter.y + 165.0 * std::sin(dlAngle) };
        const auto bridgeRes = ResolveRingHover(
            bridgePt, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
            downloadsSlot, downloadsSlot, dlCenter, cards, bounds, false);
        CHECK(bridgeRes.selectedSlot == downloadsSlot);
        CHECK(bridgeRes.selectedSubIndex == -1);
        CHECK(bridgeRes.keepExistingSubmenu);

        for (size_t i = 0; i < cards.size(); ++i)
        {
            const PointD cardCenter{ cards[i].left + cards[i].width * 0.5, cards[i].top + cards[i].height * 0.5 };
            const auto cardRes = ResolveRingHover(
                cardCenter, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
                downloadsSlot, downloadsSlot, dlCenter, cards, bounds, false);
            CHECK(cardRes.selectedSlot == downloadsSlot);
            CHECK(cardRes.selectedSubIndex == static_cast<int>(i));
            CHECK(cardRes.keepExistingSubmenu);
        }

        const auto dlArc = ComputeIconArcLayout(kCenter.x, kCenter.y, dlAngle, mainRingOuterR, 8);
        CHECK(dlArc.angles.size() == 8);
        const double gapAngle = 0.5 * (dlArc.angles[0] + dlArc.angles[1]);
        const PointD gapPt{ kCenter.x + dlArc.arcRadius * std::cos(gapAngle), kCenter.y + dlArc.arcRadius * std::sin(gapAngle) };
        const auto gapRes = ResolveRingHover(
            gapPt, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
            downloadsSlot, downloadsSlot, dlCenter, cards, bounds, false);
        CHECK(gapRes.selectedSlot == downloadsSlot);
        CHECK(gapRes.selectedSubIndex == -1);
        CHECK(gapRes.keepExistingSubmenu);

        const auto backRes = ResolveRingHover(
            dlCenter, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
            downloadsSlot, downloadsSlot, origins[0], cards, bounds, false);
        CHECK(backRes.selectedSlot == downloadsSlot);
        CHECK(backRes.selectedSubIndex == -1);
        CHECK(backRes.keepExistingSubmenu);
        CHECK(backRes.updateCorridorOrigin);

        const int oppositeSlot = (downloadsSlot + slotCount / 2) % slotCount;
        const double oppAngle = GetSlotAngle(oppositeSlot, slotCount);
        const PointD farOpp{ kCenter.x + 230.0 * std::cos(oppAngle), kCenter.y + 230.0 * std::sin(oppAngle) };
        const auto oppRes = ResolveRingHover(
            farOpp, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
            downloadsSlot, downloadsSlot, dlCenter, cards, bounds, false);
        CHECK(oppRes.selectedSlot == -1);
        CHECK(oppRes.selectedSubIndex == -1);
        CHECK(!oppRes.keepExistingSubmenu);

        const PointD midOutOpp{
            kCenter.x + (mainRingOuterR + 40.0) * std::cos(oppAngle),
            kCenter.y + (mainRingOuterR + 40.0) * std::sin(oppAngle)
        };
        const auto stickyFarRes = ResolveRingHover(
            midOutOpp, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
            downloadsSlot, downloadsSlot, dlCenter, cards, bounds, false, 12.0);
        CHECK(stickyFarRes.selectedSlot == -1);
        const auto holdFarRes = ResolveRingHover(
            midOutOpp, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
            downloadsSlot, downloadsSlot, dlCenter, cards, bounds, false, 48.0);
        CHECK(holdFarRes.selectedSlot == oppositeSlot);
        CHECK(!holdFarRes.keepExistingSubmenu);
    }

    // 2. Multi-window App in OuterArc mode across thumbnailScale = 0.5, 1.0, 1.5 (up to 9 windows).
    const double scales[] = { 0.5, 1.0, 1.5 };
    for (double scale : scales)
    {
        const int slotCount = 8;
        const int appSlot = 2;
        const double baseAngle = GetSlotAngle(appSlot, slotCount);
        const auto cards = ComputeWindowOuterArcRects(kCenter.x, kCenter.y, baseAngle, kRingR, kIconSize, scale, 9);
        CHECK(cards.size() == 9);
        const RectD bounds = ComputeUnionBounds(cards);
        const PointD origin = GetSlotCenter(kCenter.x, kCenter.y, kRingR, appSlot, slotCount);

        for (const auto& card : cards)
            CHECK(!RectIntersectsCircle(card, kCenter, mainRingOuterR));

        const PointD lastCard{ cards[8].left + cards[8].width * 0.5, cards[8].top + cards[8].height * 0.5 };
        const auto subRes = ResolveRingHover(
            lastCard, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
            appSlot, appSlot, origin, cards, bounds, false);
        CHECK(subRes.selectedSlot == appSlot);
        CHECK(subRes.selectedSubIndex == 8);
        CHECK(subRes.keepExistingSubmenu);

        for (int other = 0; other < slotCount; ++other)
        {
            if (other == appSlot)
                continue;
            const PointD otherPt = GetSlotCenter(kCenter.x, kCenter.y, kRingR, other, slotCount);
            const auto res = ResolveRingHover(
                otherPt, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
                appSlot, appSlot, origin, cards, bounds, false);
            CHECK(res.selectedSlot == other);
            CHECK(!res.keepExistingSubmenu);
        }
    }

    // 3. Multi-window App in TitleColumn mode (1, 5, 9 windows) at all 8 compass slots.
    const int counts[] = { 1, 5, 9 };
    for (int count : counts)
    {
        const int slotCount = 8;
        for (int appSlot = 0; appSlot < slotCount; ++appSlot)
        {
            const double baseAngle = GetSlotAngle(appSlot, slotCount);
            const auto cards = ComputeTitleColumnRects(kCenter.x, kCenter.y, kOverlay, baseAngle, kRingR, kIconSize, count);
            CHECK(static_cast<int>(cards.size()) == count);
            const RectD bounds = ComputeUnionBounds(cards);
            const PointD origin = GetSlotCenter(kCenter.x, kCenter.y, kRingR, appSlot, slotCount);

            for (const auto& card : cards)
            {
                CHECK(card.left >= 0.0 && card.Right() <= kOverlay);
                CHECK(card.top >= 0.0 && card.Bottom() <= kOverlay);
                CHECK(!RectIntersectsCircle(card, kCenter, mainRingOuterR));
            }

            for (int r = 0; r < count; ++r)
            {
                const PointD rowCenter{ cards[static_cast<size_t>(r)].left + cards[static_cast<size_t>(r)].width * 0.5,
                                        cards[static_cast<size_t>(r)].top + cards[static_cast<size_t>(r)].height * 0.5 };
                const auto rowRes = ResolveRingHover(
                    rowCenter, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
                    appSlot, appSlot, origin, cards, bounds, true);
                CHECK(rowRes.selectedSlot == appSlot);
                CHECK(rowRes.selectedSubIndex == r);
                CHECK(rowRes.keepExistingSubmenu);
            }

            const PointD colCenter{ bounds.left + bounds.width * 0.5, bounds.top + bounds.height * 0.5 };
            const double dirX = colCenter.x - origin.x;
            const double dirY = colCenter.y - origin.y;
            const double dirLen = std::hypot(dirX, dirY);
            if (dirLen > 1.0)
            {
                for (double t = 0.1; t < 0.95; t += 0.05)
                {
                    const PointD p{ origin.x + t * dirX, origin.y + t * dirY };
                    if (std::hypot(p.x - kCenter.x, p.y - kCenter.y) > mainRingOuterR + 4.0 && !bounds.Contains(p))
                    {
                        const auto corrRes = ResolveRingHover(
                            p, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
                            appSlot, appSlot, origin, cards, bounds, true);
                        CHECK(corrRes.selectedSlot == appSlot);
                        CHECK(corrRes.keepExistingSubmenu);
                        break;
                    }
                }
            }

            for (int other = 0; other < slotCount; ++other)
            {
                if (other == appSlot)
                    continue;
                const PointD otherPt = GetSlotCenter(kCenter.x, kCenter.y, kRingR, other, slotCount);
                const auto res = ResolveRingHover(
                    otherPt, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
                    appSlot, appSlot, origin, cards, bounds, true);
                CHECK(res.selectedSlot == other);
                CHECK(!res.keepExistingSubmenu);
            }

            const auto deadRes = ResolveRingHover(
                kCenter, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
                appSlot, appSlot, origin, cards, bounds, true);
            CHECK(deadRes.selectedSlot == -1);
            CHECK(!deadRes.keepExistingSubmenu);
        }
    }

    // 4. End-to-end multi-step trajectory simulating RingOverlay::UpdatePointer with Downloads + other icons.
    {
        constexpr int slotCount = 6;
        constexpr int downloadsSlot = 1;
        constexpr int explorerSlot = 0;
        constexpr int recycleSlot = 2;
        constexpr int collectionSlot = 4;

        int selectedSlot = -1;
        int expandedSlot = -1;
        int selectedSub = -1;
        PointD corridorOrigin = kCenter;
        std::vector<RectD> subCards;
        RectD subBounds{};

        auto stepPointer = [&](PointD pt) {
            const auto res = ResolveRingHover(
                pt, kCenter, slotCount, kDeadzone, kRingR, kIconSize,
                selectedSlot, expandedSlot, corridorOrigin, subCards, subBounds, false);
            if (res.selectedSlot != selectedSlot)
            {
                selectedSlot = res.selectedSlot;
                selectedSub = -1;
                if (selectedSlot == downloadsSlot || selectedSlot == collectionSlot)
                {
                    expandedSlot = selectedSlot;
                    corridorOrigin = pt;
                    const int itemCnt = (selectedSlot == downloadsSlot) ? 8 : 5;
                    subCards = ComputeFolderSubmenuRects(
                        kCenter.x, kCenter.y, GetSlotAngle(selectedSlot, slotCount), kRingR, kIconSize, itemCnt);
                    subBounds = ComputeUnionBounds(subCards);
                }
                else
                {
                    expandedSlot = -1;
                    subCards.clear();
                    subBounds = {};
                }
            }
            else
            {
                if (!res.keepExistingSubmenu)
                {
                    expandedSlot = -1;
                    subCards.clear();
                    subBounds = {};
                }
                if (res.updateCorridorOrigin)
                    corridorOrigin = pt;
                selectedSub = res.selectedSubIndex;
            }
        };

        const double dlAngle = GetSlotAngle(downloadsSlot, slotCount);
        stepPointer({ kCenter.x + 24.0 * std::cos(dlAngle), kCenter.y + 24.0 * std::sin(dlAngle) });
        CHECK(selectedSlot == downloadsSlot && expandedSlot == downloadsSlot && selectedSub == -1);
        CHECK(subBounds.Contains(GetSlotCenter(kCenter.x, kCenter.y, kRingR, explorerSlot, slotCount)) ||
              IsPointInHoverCorridor(GetSlotCenter(kCenter.x, kCenter.y, kRingR, explorerSlot, slotCount), corridorOrigin, subBounds));

        const PointD dlIcon = GetSlotCenter(kCenter.x, kCenter.y, kRingR, downloadsSlot, slotCount);
        stepPointer(dlIcon);
        CHECK(selectedSlot == downloadsSlot && expandedSlot == downloadsSlot);
        CHECK(std::abs(corridorOrigin.x - dlIcon.x) < 0.01 && std::abs(corridorOrigin.y - dlIcon.y) < 0.01);

        const PointD card0{ subCards[0].left + subCards[0].width * 0.5, subCards[0].top + subCards[0].height * 0.5 };
        stepPointer(card0);
        CHECK(selectedSlot == downloadsSlot && expandedSlot == downloadsSlot && selectedSub == 0);

        const auto simArc = ComputeIconArcLayout(kCenter.x, kCenter.y, dlAngle, mainRingOuterR, 8);
        const double simGapAngle = 0.5 * (simArc.angles[4] + simArc.angles[5]);
        const PointD card5{ subCards[5].left + subCards[5].width * 0.5, subCards[5].top + subCards[5].height * 0.5 };
        stepPointer({ kCenter.x + simArc.arcRadius * std::cos(simGapAngle), kCenter.y + simArc.arcRadius * std::sin(simGapAngle) });
        CHECK(selectedSlot == downloadsSlot && expandedSlot == downloadsSlot && selectedSub == -1);
        stepPointer(card5);
        CHECK(selectedSlot == downloadsSlot && expandedSlot == downloadsSlot && selectedSub == 5);

        stepPointer(GetSlotCenter(kCenter.x, kCenter.y, kRingR, recycleSlot, slotCount));
        CHECK(selectedSlot == recycleSlot && expandedSlot == -1 && selectedSub == -1);

        stepPointer(dlIcon);
        CHECK(selectedSlot == downloadsSlot && expandedSlot == downloadsSlot);
        stepPointer(GetSlotCenter(kCenter.x, kCenter.y, kRingR, explorerSlot, slotCount));
        CHECK(selectedSlot == explorerSlot && expandedSlot == -1 && selectedSub == -1);

        stepPointer(GetSlotCenter(kCenter.x, kCenter.y, kRingR, collectionSlot, slotCount));
        CHECK(selectedSlot == collectionSlot && expandedSlot == collectionSlot && subCards.size() == 5);
        stepPointer(dlIcon);
        CHECK(selectedSlot == downloadsSlot && expandedSlot == downloadsSlot && subCards.size() == 8);

        stepPointer(kCenter);
        CHECK(selectedSlot == -1 && expandedSlot == -1 && selectedSub == -1);
    }
}

static void TestCrashGuard()
{
    CrashGuardState s{};
    s = AdvanceCrashGuard(s, true, 1000);
    CHECK(!s.disabled && s.abnormalExitCount == 1);
    s = AdvanceCrashGuard(s, true, 2000);
    CHECK(!s.disabled && s.abnormalExitCount == 2);
    s = AdvanceCrashGuard(s, false, 2001);
    CHECK(!s.disabled && s.abnormalExitCount == 2);
    s = AdvanceCrashGuard(s, true, 1000 + kCrashLoopWindow100ns + 5000);
    CHECK(!s.disabled && s.abnormalExitCount == 1);
    s = AdvanceCrashGuard(s, true, 1000 + kCrashLoopWindow100ns + 6000);
    s = AdvanceCrashGuard(s, true, 1000 + kCrashLoopWindow100ns + 7000);
    CHECK(s.disabled && s.abnormalExitCount == 3);
}

static void TestSearchScoring()
{
    CHECK(ScoreSearchMatch(L"Visual Studio Code", L"vis") == 0);
    CHECK(ScoreSearchMatch(L"Visual Studio Code", L"code") == 1);
    CHECK(ScoreSearchMatch(L"PowerShell", L"ps") == 2);
    CHECK(ScoreSearchMatch(L"Visual Studio Code", L"vs") == 2);
    CHECK(ScoreSearchMatch(L"File Explorer", L"fe") == 2);
    CHECK(ScoreSearchMatch(L"Notepad", L"tepa") == 3);
    CHECK(ScoreSearchMatch(L"Notepad", L"xyz") == -1);
    CHECK(ScoreSearchMatch(L"Helium", L"") == -1);

    const std::vector<std::wstring> heliumAliases = { L"chrome", L"Helium", L"Chromium" };
    CHECK(ScoreAliases(heliumAliases, L"hel") == 0);
    CHECK(ScoreAliases(heliumAliases, L"chr") == 0);
    CHECK(ScoreAliases(heliumAliases, L"ium") == 3);
    CHECK(ScoreAliases(heliumAliases, L"nomatch") == -1);
}

static void TestClockFormat()
{
    SYSTEMTIME st{};
    st.wYear = 2026;
    st.wMonth = 11;
    st.wDay = 20; // Friday
    st.wHour = 16;
    st.wMinute = 2;
    st.wSecond = 9;

    const std::wstring compact = FormatClock(st, L"ddd d MMM  h:mm tt", ClockCasing::CompactLower);
    CHECK(compact == L"Fri 20 Nov  4:02 pm");

    const std::wstring exact = FormatClock(st, L"ddd d MMM  h:mm tt", ClockCasing::Exact);
    CHECK(exact == L"Fri 20 Nov  4:02 PM");

    const std::wstring upper = FormatClock(st, L"dddd dd MMMM HH:mm:ss", ClockCasing::Upper);
    CHECK(upper == L"FRIDAY 20 NOVEMBER 16:02:09");
}

static void CleanupTempConfigDir(const std::wstring& testDir)
{
    const std::wstring profDir = testDir + L"\\profiles";
    DeleteFileW((profDir + L"\\default.json").c_str());
    DeleteFileW((profDir + L"\\SMenu.json").c_str());
    DeleteFileW((profDir + L"\\work.json").c_str());
    DeleteFileW((profDir + L"\\gaming.json").c_str());
    RemoveDirectoryW(profDir.c_str());
    DeleteFileW((testDir + L"\\search.json").c_str());
    DeleteFileW((testDir + L"\\config.json").c_str());
    RemoveDirectoryW(testDir.c_str());
}

static void TestConfigRoundTrip()
{
    wchar_t tempDir[MAX_PATH]{};
    GetTempPathW(_countof(tempDir), tempDir);
    const std::wstring testDir = std::wstring(tempDir) + L"WinRingsTest_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(testDir.c_str(), nullptr);

    const std::wstring cfgPath = testDir + L"\\config.json";
    SwitcherConfig orig = SwitcherConfig::CreateDefault();
    CHECK(orig.version == 6);
    CHECK(orig.profiles.size() == 2);
    CHECK(orig.FindProfile(L"default") != nullptr);
    const RingProfileConfig* smenu = orig.FindProfile(L"SMenu");
    CHECK(smenu != nullptr);
    CHECK(!smenu->includeRunningApps);
    CHECK(smenu->pinnedSlots.size() == 6);
    CHECK(smenu->pinnedSlots[0].kind == SlotKind::Collection && smenu->pinnedSlots[0].items.size() == 11);
    CHECK(smenu->pinnedSlots[1].runAsAdmin == true);
    CHECK(smenu->pinnedSlots[2].runAsAdmin == true);
    CHECK(smenu->pinnedSlots[3].kind == SlotKind::Collection && smenu->pinnedSlots[3].items.size() == 3);
    CHECK(smenu->pinnedSlots[3].pathOrUrl.empty());
    CHECK(smenu->pinnedSlots[3].items[0].id == L"smenu-restart");
    CHECK(smenu->pinnedSlots[3].items[1].id == L"smenu-shutdown");
    CHECK(smenu->pinnedSlots[3].items[2].id == L"smenu-switch-user");
    const IconArcLayout bottomPowerArc = ComputeIconArcLayout(340.0, 340.0, kPi * 0.5, 149.0, 3);
    CHECK(bottomPowerArc.rects.size() == 3);
    const double restartCenterX = bottomPowerArc.rects[0].left + bottomPowerArc.rects[0].width * 0.5;
    const double shutCenterX = bottomPowerArc.rects[1].left + bottomPowerArc.rects[1].width * 0.5;
    const double switchCenterX = bottomPowerArc.rects[2].left + bottomPowerArc.rects[2].width * 0.5;
    CHECK(restartCenterX > 340.0 && std::abs(shutCenterX - 340.0) < 0.1 && switchCenterX < 340.0);
    CHECK(smenu->pinnedSlots[4].pathOrUrl == L"ms-settings:");
    CHECK(smenu->pinnedSlots[5].pathOrUrl.find(L"control.exe") != std::wstring::npos);
    CHECK(orig.surfaceTexture == SurfaceTexture::TaskbarGlass);
    CHECK(!orig.useCustomSurfaceColor);
    CHECK(orig.surfaceColor == L"#202020");
    CHECK(orig.glassLevel == 50);
    CHECK(orig.lightDarkMode == 0);
    CHECK(orig.accentColor == L"#0078D4");
    CHECK(orig.mediaIslandFullscreenMode == MediaIslandFullscreenMode::SyncWithTaskbar);
    CHECK(orig.mediaIslandOffsetXPct == -1);
    CHECK(orig.winKeyTrigger == true);
    CHECK(orig.triggers.size() == 3);
    CHECK(orig.SaveToFile(cfgPath));

    SwitcherConfig loadedDefault;
    CHECK(SwitcherConfig::LoadFromFile(cfgPath, loadedDefault));
    CHECK(loadedDefault.version == 6);
    CHECK(loadedDefault.profiles.size() == 2);
    CHECK(loadedDefault.surfaceTexture == SurfaceTexture::TaskbarGlass);
    CHECK(loadedDefault.glassLevel == 50);
    CHECK(loadedDefault.lightDarkMode == 0);
    CHECK(loadedDefault.triggers.size() == 3);
    CHECK(loadedDefault.triggers[0].kind == TriggerKind::MouseButton);
    CHECK(loadedDefault.triggers[1].kind == TriggerKind::KeyChord);
    CHECK(loadedDefault.triggers[2].kind == TriggerKind::SoloModifier && loadedDefault.triggers[2].vk == VK_LWIN);

    // Mutate both upstream v4 fields and all custom fork fields and verify full persistence.
    orig.surfaceTexture = SurfaceTexture::PureMatte;
    orig.useCustomSurfaceColor = true;
    orig.surfaceColor = L"#0F3B2E";
    orig.glassLevel = 86;
    orig.lightDarkMode = 15;
    orig.accentColor = L"#FF5522";
    orig.autoLightDark = true;
    orig.autoWindowsAccent = true;
    orig.gestureTapOpenClose = false;
    orig.gestureHoldReleaseSwitch = true;
    orig.triggers = {
        TriggerBinding{ TriggerKind::SoloModifier, MouseTriggerButton::Disabled, 0, VK_LWIN, L"work" },
        TriggerBinding{ TriggerKind::KeyChord, MouseTriggerButton::Disabled, MOD_ALT, VK_TAB, L"default" }
    };
    orig.SyncLegacyTriggerMirrors();
    orig.topBarEnabled = false;
    orig.topBarDockTop = false;
    orig.topBarHeightDip = 32;
    orig.topBarPreserveFontSize = false;
    orig.topBarClockSingleLine = false;
    orig.topBarClockFormat = L"ddd d MMM  h:mm tt";
    orig.topBarClockCasing = ClockCasing::Upper;
    orig.topBarHideAppButtons = false;
    orig.topBarHideStart = false;
    orig.topBarHideSearch = false;
    orig.topBarHideTaskView = false;
    orig.topBarHideWidgets = false;
    orig.topBarBackdrop = TopBarBackdrop::Frosted;
    orig.topBarAllMonitors = false;
    orig.disableRingBlur = true;
    orig.selectionIndicator = SelectionIndicatorStyle::PointerLine;
    orig.directSwitchEnabled = true;
    orig.directSwitchModifiers = MOD_WIN;
    orig.directSwitchVk = 'F';
    orig.touchpadPhysLeftClickTrigger = false;
    orig.touchpadCornerTrigger = true;
    orig.touchpadCornerPos = TouchpadCornerPos::TopLeft;
    orig.touchpadCornerSizePct = 24;
    orig.shakeTriggerEnabled = true;
    orig.shakeMinReversals = 5;
    orig.shakeWindowMs = 550;
    orig.shakeMinAmplitudeDip = 48;
    orig.shakeSuppressFullscreen = false;
    orig.hotCornerEnabled = true;
    orig.hotCornerPos = HotCornerPos::TopRight;
    orig.hotCornerAction = HotCornerAction::OpenRing;
    orig.hotCornerPressureThreshold = 250;
    orig.fullWorkAreaEnabled = false;
    orig.fullWorkAreaPillClip = false;
    orig.fullWorkAreaHotkeys = false;
    orig.mediaIslandEnabled = true;
    orig.mediaIslandPos = MediaIslandPos::NearTray;
    orig.mediaIslandHoverExpand = true;
    orig.mediaIslandHideWhenPaused = true;
    orig.mediaIslandScrollVolume = false;
    orig.mediaIslandMarquee = false;
    orig.mediaIslandFullscreenMode = MediaIslandFullscreenMode::GamesOnly;
    orig.mediaIslandOffsetXPct = 42;
    orig.dragToSnapEnabled = false;
    orig.dragToSnapLaunchClosed = false;
    orig.dragToSnapUseSnapAssist = true;
    orig.dragToSnapHoldMs = 240;
    orig.dragToSnapTearOffDip = 48;
    orig.pinnedSlots.push_back(PinnedSlotConfig{
        L"col-1", SlotKind::Collection, L"Dev", L"", L"", 8,
        { PinnedSlotConfig{ L"site-1", SlotKind::Website, L"Example", L"https://example.com", L"icons\\example.ico", 8, {} } }
    });
    orig.SyncDefaultProfileMirror();
    orig.profiles.push_back(RingProfileConfig{
        L"work", L"Work", false,
        { PinnedSlotConfig{ L"w-cmd", SlotKind::App, L"Cmd Admin", L"cmd.exe", L"", 8, {}, true, L"/k echo hi" } }
    });

    CHECK(orig.SaveToFile(cfgPath));
    SwitcherConfig loaded;
    CHECK(SwitcherConfig::LoadFromFile(cfgPath, loaded));
    CHECK(loaded.surfaceTexture == SurfaceTexture::PureMatte);
    CHECK(loaded.useCustomSurfaceColor == true);
    CHECK(loaded.surfaceColor == L"#0F3B2E");
    CHECK(loaded.glassLevel == 86);
    CHECK(loaded.lightDarkMode == 15);
    CHECK(loaded.accentColor == L"#FF5522");
    CHECK(loaded.autoLightDark == true);
    CHECK(loaded.autoWindowsAccent == true);
    CHECK(loaded.gestureTapOpenClose == false);
    CHECK(loaded.gestureHoldReleaseSwitch == true);
    CHECK(loaded.triggers.size() == 2);
    CHECK(loaded.triggers[0].kind == TriggerKind::SoloModifier);
    CHECK(loaded.triggers[0].vk == VK_LWIN);
    CHECK(loaded.triggers[0].profileId == L"work");
    CHECK(loaded.triggers[1].kind == TriggerKind::KeyChord);
    CHECK(loaded.triggers[1].modifiers == MOD_ALT && loaded.triggers[1].vk == VK_TAB);
    CHECK(loaded.winKeyTrigger == true);
    CHECK(loaded.topBarEnabled == false && loaded.topBarDockTop == false);
    CHECK(loaded.topBarHeightDip == 32);
    CHECK(loaded.topBarPreserveFontSize == false && loaded.topBarClockSingleLine == false);
    CHECK(loaded.topBarClockFormat == L"ddd d MMM  h:mm tt");
    CHECK(loaded.topBarClockCasing == ClockCasing::Upper);
    CHECK(loaded.topBarHideAppButtons == false && loaded.topBarHideStart == false);
    CHECK(loaded.topBarHideSearch == false && loaded.topBarHideTaskView == false && loaded.topBarHideWidgets == false);
    CHECK(loaded.topBarBackdrop == TopBarBackdrop::Frosted && loaded.topBarAllMonitors == false);
    CHECK(loaded.disableRingBlur == true);
    CHECK(loaded.selectionIndicator == SelectionIndicatorStyle::PointerLine);
    CHECK(loaded.directSwitchEnabled == true && loaded.directSwitchModifiers == MOD_WIN && loaded.directSwitchVk == 'F');
    CHECK(loaded.touchpadPhysLeftClickTrigger == false && loaded.touchpadCornerTrigger == true);
    CHECK(loaded.touchpadCornerPos == TouchpadCornerPos::TopLeft && loaded.touchpadCornerSizePct == 24);
    CHECK(loaded.shakeTriggerEnabled == true && loaded.shakeMinReversals == 5);
    CHECK(loaded.shakeWindowMs == 550 && loaded.shakeMinAmplitudeDip == 48 && loaded.shakeSuppressFullscreen == false);
    CHECK(loaded.hotCornerEnabled == true && loaded.hotCornerPos == HotCornerPos::TopRight);
    CHECK(loaded.hotCornerAction == HotCornerAction::OpenRing && loaded.hotCornerPressureThreshold == 250);
    CHECK(loaded.fullWorkAreaEnabled == false && loaded.fullWorkAreaPillClip == false && loaded.fullWorkAreaHotkeys == false);
    CHECK(loaded.mediaIslandEnabled == true && loaded.mediaIslandPos == MediaIslandPos::NearTray);
    CHECK(loaded.mediaIslandHoverExpand == true && loaded.mediaIslandHideWhenPaused == true);
    CHECK(loaded.mediaIslandScrollVolume == false && loaded.mediaIslandMarquee == false);
    CHECK(loaded.mediaIslandFullscreenMode == MediaIslandFullscreenMode::GamesOnly);
    CHECK(loaded.mediaIslandOffsetXPct == 42);
    CHECK(loaded.dragToSnapEnabled == false && loaded.dragToSnapLaunchClosed == false);
    CHECK(loaded.dragToSnapUseSnapAssist == true && loaded.dragToSnapHoldMs == 240 && loaded.dragToSnapTearOffDip == 48);
    CHECK(loaded.pinnedSlots.size() == 4);
    CHECK(loaded.pinnedSlots[3].kind == SlotKind::Collection);
    CHECK(loaded.pinnedSlots[3].items.size() == 1);
    CHECK(loaded.pinnedSlots[3].items[0].pathOrUrl == L"https://example.com");
    CHECK(loaded.profiles.size() == 3);
    const RingProfileConfig* loadedWork = loaded.FindProfile(L"work");
    CHECK(loadedWork != nullptr && !loadedWork->includeRunningApps);
    CHECK(loadedWork->pinnedSlots.size() == 1 && loadedWork->pinnedSlots[0].runAsAdmin);
    CHECK(loadedWork->pinnedSlots[0].arguments == L"/k echo hi");

    // Migrating v4 config preserves user pins in "default" and adds built-in "SMenu"
    SwitcherConfig v4Mig;
    CHECK(SwitcherConfig::ParseJsonUtf8(
        "{\"version\":4,\"pinnedSlots\":[{\"id\":\"p1\",\"kind\":\"App\",\"label\":\"Notepad\",\"pathOrUrl\":\"notepad.exe\"}]}",
        v4Mig));
    CHECK(v4Mig.profiles.size() == 2);
    CHECK(v4Mig.profiles[0].id == L"default" && v4Mig.profiles[0].pinnedSlots.size() == 1);
    CHECK(v4Mig.profiles[0].pinnedSlots[0].label == L"Notepad");
    CHECK(v4Mig.FindProfile(L"SMenu") != nullptr);

    SwitcherConfig clamped;
    CHECK(SwitcherConfig::ParseJsonUtf8(
        "{\"version\":3,\"theme\":\"DarkWood\",\"glassLevel\":150,\"lightDarkMode\":-25}",
        clamped));
    CHECK(clamped.surfaceTexture == SurfaceTexture::PureMatte);
    CHECK(clamped.glassLevel == 100);
    CHECK(clamped.lightDarkMode == 0);

    SwitcherConfig legacyBlue;
    CHECK(SwitcherConfig::ParseJsonUtf8(
        "{\"version\":3,\"theme\":\"Blue\",\"mouseTrigger\":\"Middle\",\"interceptWinTab\":true}",
        legacyBlue));
    CHECK(legacyBlue.surfaceTexture == SurfaceTexture::TaskbarGlass);
    CHECK(legacyBlue.useCustomSurfaceColor == true);
    CHECK(legacyBlue.surfaceColor == L"#142A52");
    CHECK(legacyBlue.triggers.size() == 3);
    CHECK(legacyBlue.triggers[0].mouseButton == MouseTriggerButton::Middle);
    CHECK(legacyBlue.triggers[2].modifiers == MOD_WIN && legacyBlue.triggers[2].vk == VK_TAB);

    SwitcherConfig legacyAll5;
    CHECK(SwitcherConfig::ParseJsonUtf8(
        "{\"version\":3,\"mouseTrigger\":\"SideForward\",\"hotkeyEnabled\":true,\"hotkeyModifiers\":1,"
        "\"hotkeyVk\":32,\"interceptAltTab\":true,\"interceptWinTab\":true,\"menuKeyEnabled\":true}",
        legacyAll5));
    CHECK(legacyAll5.triggers.size() == 5);
    CHECK(legacyAll5.triggers[0].kind == TriggerKind::MouseButton && legacyAll5.triggers[0].mouseButton == MouseTriggerButton::SideForward);
    CHECK(legacyAll5.triggers[1].kind == TriggerKind::KeyChord && legacyAll5.triggers[1].modifiers == MOD_ALT && legacyAll5.triggers[1].vk == VK_SPACE);
    CHECK(legacyAll5.triggers[2].kind == TriggerKind::KeyChord && legacyAll5.triggers[2].modifiers == MOD_ALT && legacyAll5.triggers[2].vk == VK_TAB);
    CHECK(legacyAll5.triggers[3].kind == TriggerKind::KeyChord && legacyAll5.triggers[3].modifiers == MOD_WIN && legacyAll5.triggers[3].vk == VK_TAB);
    CHECK(legacyAll5.triggers[4].kind == TriggerKind::KeyChord && legacyAll5.triggers[4].modifiers == 0 && legacyAll5.triggers[4].vk == VK_APPS);

    for (const char* legacyJson : {
        "{\"version\":2,\"theme\":\"LiquidGlass\"}",
        "{\"version\":2,\"theme\":\"Glass\"}",
        "{\"version\":2,\"theme\":\"Aura\"}",
        "{\"version\":5,\"surfaceTexture\":\"A4SAcrylic\"}",
        "{\"version\":5,\"surfaceTexture\":\"A4S\"}"
    })
    {
        SwitcherConfig legacyCfg;
        CHECK(SwitcherConfig::ParseJsonUtf8(legacyJson, legacyCfg));
        CHECK(legacyCfg.surfaceTexture == SurfaceTexture::TaskbarGlass);
        CHECK(!legacyCfg.useCustomSurfaceColor);
    }

    SwitcherConfig bad;
    CHECK(!SwitcherConfig::ParseJsonUtf8("{ not valid json", bad));

    CleanupTempConfigDir(testDir);
}

static void TestAkramV3ToV6Migration()
{
    // Exact v3 config.json schema & values from Akram's custom fork setup (tested strictly in-memory + %TEMP%).
    const char* kAkramV3Json = R"({
  "version": 3,
  "mouseTrigger": "SideBack",
  "scrollWheelMode": "CycleSlotsOrWindows",
  "doubleTapLastApp": true,
  "tapThresholdMs": 180,
  "doubleTapWindowMs": 280,
  "hotkeyEnabled": true,
  "hotkeyModifiers": 1,
  "hotkeyVk": 32,
  "menuKeyEnabled": false,
  "interceptWinTab": false,
  "interceptAltTab": false,
  "deadzoneDip": 18,
  "ringRadiusDip": 112,
  "iconSizeDip": 42,
  "thumbnailScale": 1,
  "disableOpeningAnimation": true,
  "windowViewMode": "OuterArc",
  "fanOutSingleWindow": true,
  "theme": "DarkWood",
  "glassLevel": 85,
  "lightDarkMode": 0,
  "accentColor": "#3186FF",
  "pointerFollow": true,
  "shiftCenterOnActiveMonitor": true,
  "includeUnpinnedRunningApps": true,
  "maxSlots": 14,
  "topBarEnabled": true,
  "topBarDockTop": true,
  "topBarHeightDip": 28,
  "topBarPreserveFontSize": true,
  "topBarClockSingleLine": true,
  "topBarClockFormat": "ddd d MMM  h:mm tt",
  "topBarClockCasing": "CompactLower",
  "topBarHideAppButtons": true,
  "topBarHideStart": true,
  "topBarHideSearch": true,
  "topBarHideTaskView": true,
  "topBarHideWidgets": true,
  "topBarBackdrop": "Clear",
  "topBarAllMonitors": true,
  "disableRingBlur": true,
  "selectionIndicator": "SectorWedge",
  "winKeyTrigger": true,
  "directSwitchEnabled": true,
  "directSwitchModifiers": 1,
  "directSwitchVk": 70,
  "touchpadPhysLeftClickTrigger": true,
  "touchpadCornerTrigger": true,
  "touchpadCornerPos": "TopRight",
  "touchpadCornerSizePct": 18,
  "shakeTriggerEnabled": true,
  "shakeMinReversals": 4,
  "shakeWindowMs": 400,
  "shakeMinAmplitudeDip": 32,
  "shakeSuppressFullscreen": true,
  "hotCornerEnabled": true,
  "hotCornerPos": "TopRight",
  "hotCornerAction": "TaskView",
  "hotCornerPressureThreshold": 190,
  "fullWorkAreaEnabled": true,
  "fullWorkAreaPillClip": true,
  "fullWorkAreaHotkeys": true,
  "mediaIslandEnabled": true,
  "mediaIslandPos": "Left",
  "mediaIslandHoverExpand": false,
  "mediaIslandHideWhenPaused": false,
  "mediaIslandScrollVolume": true,
  "mediaIslandMarquee": true,
  "mediaIslandFullscreenMode": "SyncWithTaskbar",
  "mediaIslandOffsetXPct": -1,
  "dragToSnapEnabled": true,
  "dragToSnapLaunchClosed": true,
  "dragToSnapUseSnapAssist": false,
  "dragToSnapHoldMs": 150,
  "dragToSnapTearOffDip": 36,
  "pinnedSlots": [
    {
      "id": "pin-trash",
      "kind": "RecycleBin",
      "label": "Recycle Bin",
      "pathOrUrl": "",
      "iconCacheFile": "",
      "maxFolderItems": 8,
      "items": []
    },
    {
      "id": "pin-1012453",
      "kind": "App",
      "label": "brave",
      "pathOrUrl": "C:\\Program Files\\BraveSoftware\\Brave-Browser\\Application\\brave.exe",
      "iconCacheFile": "",
      "maxFolderItems": 8,
      "items": []
    },
    {
      "id": "pin-200276250",
      "kind": "App",
      "label": "Hermes",
      "pathOrUrl": "C:\\Users\\A\\AppData\\Local\\hermes\\hermes-agent\\apps\\desktop\\release\\win-unpacked\\Hermes.exe",
      "iconCacheFile": "",
      "maxFolderItems": 8,
      "items": []
    },
    {
      "id": "pin-explorer",
      "kind": "App",
      "label": "Explorer",
      "pathOrUrl": "C:\\Windows\\explorer.exe",
      "iconCacheFile": "",
      "maxFolderItems": 8,
      "items": []
    },
    {
      "id": "pin-270889968",
      "kind": "App",
      "label": "Antigravity",
      "pathOrUrl": "C:\\Users\\A\\AppData\\Local\\Programs\\antigravity\\Antigravity.exe",
      "iconCacheFile": "",
      "maxFolderItems": 8,
      "items": []
    }
  ]
})";

    auto verifyMigrated = [](const SwitcherConfig& cfg) {
        CHECK(cfg.profiles.size() == 2);
        CHECK(cfg.profiles[0].id == L"default");
        CHECK(cfg.FindProfile(L"SMenu") != nullptr);

        // All 5 pinned slots preserved identically in default profile & mirror
        CHECK(cfg.pinnedSlots.size() == 5);
        CHECK(cfg.profiles[0].pinnedSlots.size() == 5);
        CHECK(cfg.profiles[0].pinnedSlots[0].id == L"pin-trash" && cfg.profiles[0].pinnedSlots[0].kind == SlotKind::RecycleBin);
        CHECK(cfg.profiles[0].pinnedSlots[1].id == L"pin-1012453" && cfg.profiles[0].pinnedSlots[1].label == L"brave");
        CHECK(cfg.profiles[0].pinnedSlots[2].id == L"pin-200276250" && cfg.profiles[0].pinnedSlots[2].label == L"Hermes");
        CHECK(cfg.profiles[0].pinnedSlots[3].id == L"pin-explorer" && cfg.profiles[0].pinnedSlots[3].label == L"Explorer");
        CHECK(cfg.profiles[0].pinnedSlots[4].id == L"pin-270889968" && cfg.profiles[0].pinnedSlots[4].label == L"Antigravity");

        // Triggers: SideBack + Alt+Space + SoloModifier(VK_LWIN) from winKeyTrigger=true
        CHECK(cfg.triggers.size() == 3);
        CHECK(cfg.triggers[0].kind == TriggerKind::MouseButton && cfg.triggers[0].mouseButton == MouseTriggerButton::SideBack);
        CHECK(cfg.triggers[1].kind == TriggerKind::KeyChord && cfg.triggers[1].modifiers == MOD_ALT && cfg.triggers[1].vk == VK_SPACE);
        CHECK(cfg.triggers[2].kind == TriggerKind::SoloModifier && cfg.triggers[2].vk == VK_LWIN);
        CHECK(cfg.winKeyTrigger == true);

        // DarkWood + disableRingBlur=true -> SurfaceTexture::PureMatte while preserving disableRingBlur & SectorWedge
        CHECK(cfg.surfaceTexture == SurfaceTexture::PureMatte);
        CHECK(!cfg.useCustomSurfaceColor);
        CHECK(cfg.disableRingBlur == true);
        CHECK(cfg.selectionIndicator == SelectionIndicatorStyle::SectorWedge);
        CHECK(cfg.glassLevel == 85 && cfg.lightDarkMode == 0 && cfg.accentColor == L"#3186FF");
        CHECK(std::abs(cfg.ringRadiusDip - 112.0) < 0.01 && std::abs(cfg.iconSizeDip - 42.0) < 0.01);

        // TopBar, FullWorkArea, MediaIsland, Shake, HotCorner, Touchpad, DragToSnap, DirectSwitch
        CHECK(cfg.topBarEnabled && cfg.topBarDockTop && cfg.topBarHeightDip == 28);
        CHECK(cfg.topBarClockCasing == ClockCasing::CompactLower && cfg.topBarBackdrop == TopBarBackdrop::Clear);
        CHECK(cfg.topBarHideAppButtons && cfg.topBarHideStart && cfg.topBarHideSearch && cfg.topBarHideTaskView && cfg.topBarHideWidgets);
        CHECK(cfg.topBarAllMonitors && cfg.topBarPreserveFontSize && cfg.topBarClockSingleLine);
        CHECK(cfg.fullWorkAreaEnabled && cfg.fullWorkAreaPillClip && cfg.fullWorkAreaHotkeys);
        CHECK(cfg.mediaIslandEnabled && cfg.mediaIslandPos == MediaIslandPos::Left);
        CHECK(!cfg.mediaIslandHoverExpand && !cfg.mediaIslandHideWhenPaused);
        CHECK(cfg.mediaIslandScrollVolume && cfg.mediaIslandMarquee);
        CHECK(cfg.mediaIslandFullscreenMode == MediaIslandFullscreenMode::SyncWithTaskbar && cfg.mediaIslandOffsetXPct == -1);
        CHECK(cfg.shakeTriggerEnabled && cfg.shakeMinReversals == 4 && cfg.shakeWindowMs == 400);
        CHECK(cfg.shakeMinAmplitudeDip == 32 && cfg.shakeSuppressFullscreen);
        CHECK(cfg.hotCornerEnabled && cfg.hotCornerPos == HotCornerPos::TopRight);
        CHECK(cfg.hotCornerAction == HotCornerAction::TaskView && cfg.hotCornerPressureThreshold == 190);
        CHECK(cfg.touchpadPhysLeftClickTrigger && cfg.touchpadCornerTrigger);
        CHECK(cfg.touchpadCornerPos == TouchpadCornerPos::TopRight && cfg.touchpadCornerSizePct == 18);
        CHECK(cfg.dragToSnapEnabled && cfg.dragToSnapLaunchClosed && !cfg.dragToSnapUseSnapAssist);
        CHECK(cfg.dragToSnapHoldMs == 150 && cfg.dragToSnapTearOffDip == 36);
        CHECK(cfg.directSwitchEnabled && cfg.directSwitchModifiers == MOD_ALT && cfg.directSwitchVk == 'F');
    };

    SwitcherConfig parsed{};
    CHECK(SwitcherConfig::ParseJsonUtf8(kAkramV3Json, parsed));
    verifyMigrated(parsed);

    // Round-trip persistence in %TEMP% (upgrading to version 6 with standalone profiles/*.json)
    wchar_t tempDir[MAX_PATH]{};
    GetTempPathW(_countof(tempDir), tempDir);
    const std::wstring testDir = std::wstring(tempDir) + L"WinRingsAkramMigTest_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(testDir.c_str(), nullptr);
    const std::wstring cfgPath = testDir + L"\\config.json";

    parsed.version = 6;
    CHECK(parsed.SaveToFile(cfgPath));
    SwitcherConfig reloaded{};
    CHECK(SwitcherConfig::LoadFromFile(cfgPath, reloaded));
    CHECK(reloaded.version == 6);
    verifyMigrated(reloaded);

    CleanupTempConfigDir(testDir);
}

static void TestPerProfileConfigFiles()
{
    CHECK(SwitcherConfig::SanitizeProfileId(L"  My:Work/Prof*?  ") == L"MyWorkProf");
    CHECK(SwitcherConfig::SanitizeProfileId(L"... ") == L"profile");
    CHECK(SwitcherConfig::SanitizeProfileId(L"") == L"profile");
    CHECK(SwitcherConfig::SanitizeProfileId(L"VeryLongProfileIdentifierNameOverTwentyEightChars").size() == 28);

    wchar_t tempDir[MAX_PATH]{};
    GetTempPathW(_countof(tempDir), tempDir);
    const std::wstring testDir = std::wstring(tempDir) + L"WinRingsProfTest_" + std::to_wstring(GetCurrentProcessId());
    const std::wstring cfgPath = testDir + L"\\config.json";
    CreateDirectoryW(testDir.c_str(), nullptr);

    SwitcherConfig cfg = SwitcherConfig::CreateDefault();
    cfg.profiles.push_back(RingProfileConfig{
        L"work", L"Work", false,
        { PinnedSlotConfig{ L"w-app", SlotKind::App, L"Notepad", L"notepad.exe", L"", 8, {}, false, L"" } }
    });
    CHECK(cfg.SaveToFile(cfgPath));

    HANDLE hCfg = CreateFileW(cfgPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(hCfg != INVALID_HANDLE_VALUE);
    if (hCfg != INVALID_HANDLE_VALUE)
    {
        LARGE_INTEGER sz{};
        GetFileSizeEx(hCfg, &sz);
        std::string raw(static_cast<size_t>(sz.QuadPart), '\0');
        DWORD rd = 0;
        ReadFile(hCfg, raw.data(), static_cast<DWORD>(raw.size()), &rd, nullptr);
        CloseHandle(hCfg);
        CHECK(raw.find("\"profiles\"") == std::string::npos);
        CHECK(raw.find("\"pinnedSlots\"") == std::string::npos);
    }

    RingProfileConfig defDisk, smenuDisk, workDisk;
    CHECK(RingProfileConfig::LoadFromFile(SwitcherConfig::ProfileFilePath(L"default", cfgPath), defDisk));
    CHECK(RingProfileConfig::LoadFromFile(SwitcherConfig::ProfileFilePath(L"SMenu", cfgPath), smenuDisk));
    CHECK(RingProfileConfig::LoadFromFile(SwitcherConfig::ProfileFilePath(L"work", cfgPath), workDisk));
    CHECK(defDisk.id == L"default" && defDisk.includeRunningApps);
    CHECK(smenuDisk.id == L"SMenu" && smenuDisk.pinnedSlots.size() == 6);
    CHECK(workDisk.id == L"work" && workDisk.pinnedSlots.size() == 1);

    RingProfileConfig gaming;
    gaming.id = L"gaming";
    gaming.name = L"Gaming";
    gaming.includeRunningApps = false;
    gaming.pinnedSlots.push_back(PinnedSlotConfig{ L"g-1", SlotKind::Website, L"Steam", L"https://store.steampowered.com", L"", 8, {} });
    CHECK(gaming.SaveToFile(SwitcherConfig::ProfileFilePath(L"gaming", cfgPath)));

    SwitcherConfig reloaded;
    CHECK(SwitcherConfig::LoadFromFile(cfgPath, reloaded));
    CHECK(reloaded.profiles.size() == 4);
    CHECK(reloaded.profiles[0].id == L"default");
    CHECK(reloaded.profiles[1].id == L"SMenu");
    const RingProfileConfig* loadedGaming = reloaded.FindProfile(L"gaming");
    CHECK(loadedGaming != nullptr && loadedGaming->pinnedSlots.size() == 1);
    CHECK(loadedGaming->pinnedSlots[0].pathOrUrl == L"https://store.steampowered.com");

    CHECK(SwitcherConfig::DeleteProfileFile(L"gaming", cfgPath));
    SwitcherConfig afterDel;
    CHECK(SwitcherConfig::LoadFromFile(cfgPath, afterDel));
    CHECK(afterDel.profiles.size() == 3);
    CHECK(afterDel.FindProfile(L"gaming") == nullptr);

    RingProfileConfig legacySMenu = SwitcherConfig::CreateBuiltInSMenuProfile();
    legacySMenu.pinnedSlots[3].pathOrUrl = L"winrings://power/shutdown";
    std::swap(legacySMenu.pinnedSlots[3].items[0], legacySMenu.pinnedSlots[3].items[2]);
    CHECK(legacySMenu.SaveToFile(SwitcherConfig::ProfileFilePath(L"SMenu", cfgPath)));
    SwitcherConfig upgraded;
    CHECK(SwitcherConfig::LoadFromFile(cfgPath, upgraded));
    const RingProfileConfig* upSMenu = upgraded.FindProfile(L"SMenu");
    CHECK(upSMenu != nullptr && upSMenu->pinnedSlots[3].pathOrUrl.empty());
    CHECK(upSMenu->pinnedSlots[3].items[0].id == L"smenu-restart");
    CHECK(upSMenu->pinnedSlots[3].items[2].id == L"smenu-switch-user");

    CleanupTempConfigDir(testDir);
}

static void TestPointerGlideSafety()
{
    const RectD primaryMon{ 0.0, 0.0, 1920.0, 1080.0 };
    const RectD primaryWork{ 0.0, 0.0, 1920.0, 1032.0 };
    const RectD virtDesktop{ -1920.0, 0.0, 3840.0, 1080.0 };

    const RectD iconicSentinel{ -32000.0, -32000.0, 160.0, 28.0 };
    const RectD normalPos{ 400.0, 180.0, 900.0, 620.0 };
    const RectD restored = ResolveRestoredWindowRect(
        true, iconicSentinel, true, normalPos, false, primaryMon, primaryWork, primaryWork);
    CHECK(restored.left >= 0.0 && restored.top >= 0.0);
    const PointerGlidePlan restoredPlan = ComputeSafePointerGlideTarget(
        { 100.0, 100.0 }, restored, primaryWork, virtDesktop);
    CHECK(restoredPlan.shouldGlide);
    CHECK(std::abs(restoredPlan.target.x - 850.0) < 0.1);
    CHECK(std::abs(restoredPlan.target.y - 490.0) < 0.1);

    const RectD maxRestored = ResolveRestoredWindowRect(
        true, iconicSentinel, true, normalPos, true, primaryMon, primaryWork, primaryWork);
    CHECK(!ComputeSafePointerGlideTarget({ 50.0, 50.0 }, maxRestored, primaryWork, virtDesktop).shouldGlide);
    const PointerGlidePlan maxPlan = ComputeSafePointerGlideTarget(
        { -300.0, 200.0 }, maxRestored, primaryWork, virtDesktop);
    CHECK(maxPlan.shouldGlide);
    CHECK(std::abs(maxPlan.target.x - 960.0) < 0.1);
    CHECK(std::abs(maxPlan.target.y - 516.0) < 0.1);

    const RectD topBarWork{ 0.0, 48.0, 1920.0, 1032.0 };
    const RectD shifted = ResolveRestoredWindowRect(
        true, iconicSentinel, true, RectD{ 200.0, 100.0, 600.0, 400.0 }, false,
        primaryMon, topBarWork, topBarWork);
    CHECK(std::abs(shifted.left - 200.0) < 0.1 && std::abs(shifted.top - 148.0) < 0.1);

    const RectD leftMonWork{ -1920.0, 0.0, 1920.0, 1040.0 };
    const RectD leftWin{ -1500.0, 200.0, 800.0, 600.0 };
    const PointerGlidePlan leftPlan = ComputeSafePointerGlideTarget(
        { 300.0, 300.0 }, leftWin, leftMonWork, virtDesktop);
    CHECK(leftPlan.shouldGlide);
    CHECK(std::abs(leftPlan.target.x - (-1100.0)) < 0.1);
    CHECK(std::abs(leftPlan.target.y - 500.0) < 0.1);

    const PointerGlidePlan insidePlan = ComputeSafePointerGlideTarget(
        { 700.0, 400.0 }, normalPos, primaryWork, virtDesktop);
    CHECK(!insidePlan.shouldGlide);

    CHECK(!ComputeSafePointerGlideTarget({ 500.0, 500.0 }, RectD{ -32000.0, -32000.0, 160.0, 28.0 }, primaryWork, virtDesktop).shouldGlide);
    CHECK(!ComputeSafePointerGlideTarget({ 500.0, 500.0 }, RectD{ 10.0, 10.0, 8.0, 8.0 }, primaryWork, virtDesktop).shouldGlide);
    CHECK(!ComputeSafePointerGlideTarget({ 500.0, 500.0 }, RectD{ 2200.0, 100.0, 500.0, 400.0 }, primaryWork, virtDesktop).shouldGlide);

    const RectD partOff{ 1600.0, 700.0, 800.0, 600.0 };
    const PointerGlidePlan partPlan = ComputeSafePointerGlideTarget(
        { 200.0, 200.0 }, partOff, primaryWork, virtDesktop);
    CHECK(partPlan.shouldGlide);
    CHECK(partPlan.target.x >= 1600.0 && partPlan.target.x <= 1912.0);
    CHECK(partPlan.target.y >= 700.0 && partPlan.target.y <= 1024.0);

    CHECK(!IsUserPointerOverride({ 500.0, 500.0 }, { 480.0, 490.0 }, { 500.0, 500.0 }, 10.0));
    CHECK(!IsUserPointerOverride({ 483.0, 492.0 }, { 480.0, 490.0 }, { 540.0, 540.0 }, 10.0));
    CHECK(IsUserPointerOverride({ 650.0, 300.0 }, { 480.0, 490.0 }, { 500.0, 500.0 }, 10.0));
}

static void TestThemeMaterialEngine()
{
    // Default TaskbarGlass material values
    SwitcherConfig base = SwitcherConfig::CreateDefault();
    const RingMaterialSpec mTaskbar = ComputeRingMaterial(base, 1.0);
    CHECK(mTaskbar.surfaceTexture == SurfaceTexture::TaskbarGlass);
    CHECK(std::abs(mTaskbar.tintR - (28.0f / 255.0f)) < 0.002f);
    CHECK(std::abs(mTaskbar.tintAlpha - 0.50f) < 0.005f);
    CHECK(mTaskbar.blurSigma > 40.0f);
    CHECK(mTaskbar.saturation > 1.20f);
    CHECK(mTaskbar.luminosityAlpha > 0.65f);
    CHECK(mTaskbar.noiseOpacity > 0.004f && mTaskbar.noiseOpacity <= 0.012f);
    CHECK(mTaskbar.borderColorRef == RGB(62, 62, 62));
    CHECK(mTaskbar.ringStrokeWidth <= 0.85f);
    CHECK(mTaskbar.isLightText);
    CHECK(std::abs(mTaskbar.hoverRevealColor.b - (212.0f / 255.0f)) < 0.005f);

    SwitcherConfig lightCfg = base;
    lightCfg.lightDarkMode = 100;
    const RingMaterialSpec mLight = ComputeRingMaterial(lightCfg, 1.0);
    CHECK(mLight.tintR > 0.90f && mLight.tintG > 0.90f && mLight.tintB > 0.90f);
    CHECK(!mLight.isLightText);
    CHECK(mLight.textColor.r < 0.20f);

    SwitcherConfig customAcc = base;
    customAcc.accentColor = L"#FF5522";
    const RingMaterialSpec mAcc = ComputeRingMaterial(customAcc, 1.0);
    CHECK(mAcc.accentColorRef == RGB(0xFF, 0x55, 0x22));
    CHECK(std::abs(mAcc.hoverRevealColor.r - 1.0f) < 0.005f);

    // Texture 2: Pure Matte (zero blur, zero noise)
    SwitcherConfig matte = base;
    matte.surfaceTexture = SurfaceTexture::PureMatte;
    matte.glassLevel = 86;
    const RingMaterialSpec mMatte = ComputeRingMaterial(matte, 1.0);
    CHECK(mMatte.blurSigma == 0.0f);
    CHECK(mMatte.noiseOpacity == 0.0f);
    CHECK(mMatte.tintAlpha > 0.80f);

    // Custom Fast Mode: disableRingBlur forces zero blur, luminosity, and noise even on TaskbarGlass.
    SwitcherConfig fastMode = base;
    fastMode.disableRingBlur = true;
    const RingMaterialSpec mFast = ComputeRingMaterial(fastMode, 1.0);
    CHECK(mFast.blurSigma == 0.0f);
    CHECK(mFast.luminosityAlpha == 0.0f);
    CHECK(mFast.noiseOpacity == 0.0f);

    // Any texture + any custom surface color (e.g. Emerald Green & Light Alabaster)
    SwitcherConfig greenGlass = base;
    greenGlass.useCustomSurfaceColor = true;
    greenGlass.surfaceColor = L"#0F3B2E";
    const RingMaterialSpec mGreen = ComputeRingMaterial(greenGlass, 1.0);
    CHECK(mGreen.tintG > mGreen.tintR && mGreen.tintG > mGreen.tintB);
    CHECK(mGreen.isLightText);
    CHECK(mGreen.blurSigma > 40.0f);

    SwitcherConfig lightCustom = matte;
    lightCustom.useCustomSurfaceColor = true;
    lightCustom.surfaceColor = L"#F3F3F3";
    const RingMaterialSpec mLightCustom = ComputeRingMaterial(lightCustom, 1.0);
    CHECK(!mLightCustom.isLightText);
    CHECK(mLightCustom.textColor.r < 0.20f);

    const std::vector<uint8_t> noise = GenerateAcrylicNoiseBgra256();
    CHECK(noise.size() == 256u * 256u * 4u);
    uint8_t minLuma = 255, maxLuma = 0;
    bool premulOk = true;
    for (size_t i = 0; i < noise.size(); i += 4u)
    {
        if (noise[i + 0] > noise[i + 3] || noise[i + 1] > noise[i + 3] || noise[i + 2] > noise[i + 3])
            premulOk = false;
        if (noise[i + 0] < minLuma) minLuma = noise[i + 0];
        if (noise[i + 0] > maxLuma) maxLuma = noise[i + 0];
    }
    CHECK(premulOk);
    CHECK(maxLuma > minLuma + 80);
}

static void TestTriggerModelAndDeltaIpc()
{
    CHECK(NormalizeTriggerVk(VK_RWIN) == VK_LWIN);
    CHECK(NormalizeTriggerVk(VK_LMENU) == VK_MENU);
    CHECK(NormalizeTriggerVk(VK_RMENU) == VK_MENU);
    CHECK(NormalizeTriggerVk(VK_LCONTROL) == VK_CONTROL);
    CHECK(NormalizeTriggerVk(VK_RSHIFT) == VK_SHIFT);
    CHECK(IsModifierVk(VK_RWIN) && IsModifierVk(VK_LMENU) && !IsModifierVk(VK_TAB));

    TriggerBinding soloWin{ TriggerKind::SoloModifier, MouseTriggerButton::Disabled, 0, VK_LWIN, L"default" };
    CHECK(FormatTriggerBinding(soloWin) == L"Win");
    CHECK(AnalyzeTriggerConflict(soloWin).hasWarning);
    CHECK(AnalyzeTriggerConflict(soloWin).summary.find(L"Start Menu") != std::wstring::npos);

    TriggerBinding soloAlt{ TriggerKind::SoloModifier, MouseTriggerButton::Disabled, 0, VK_MENU, L"default" };
    CHECK(FormatTriggerBinding(soloAlt) == L"Alt");
    CHECK(AnalyzeTriggerConflict(soloAlt).hasWarning);

    TriggerBinding altTab{ TriggerKind::KeyChord, MouseTriggerButton::Disabled, MOD_ALT, VK_TAB, L"dev" };
    CHECK(FormatTriggerBinding(altTab) == L"Alt + Tab");
    CHECK(AnalyzeTriggerConflict(altTab).hasWarning);

    TriggerBinding winTab{ TriggerKind::KeyChord, MouseTriggerButton::Disabled, MOD_WIN, VK_TAB, L"default" };
    CHECK(FormatTriggerBinding(winTab) == L"Win + Tab");
    CHECK(AnalyzeTriggerConflict(winTab).hasWarning);

    TriggerBinding rlChord{ TriggerKind::RightLeftChord, MouseTriggerButton::RightLeftChord, 0, 0, L"default" };
    CHECK(FormatTriggerBinding(rlChord) == L"Right + Left Click");
    CHECK(!AnalyzeTriggerConflict(rlChord).hasWarning);

    SwitcherConfig cfg = SwitcherConfig::CreateDefault();
    const size_t initialPins = cfg.pinnedSlots.size();

    SwitcherConfig lookSrc = cfg;
    lookSrc.surfaceTexture = SurfaceTexture::TaskbarGlass;
    lookSrc.useCustomSurfaceColor = true;
    lookSrc.surfaceColor = L"#2A1B4E";
    lookSrc.glassLevel = 72;
    lookSrc.ringRadiusDip = 140.0;
    lookSrc.disableRingBlur = true;
    lookSrc.selectionIndicator = SelectionIndicatorStyle::PointerLine;
    const WinRingsDeltaPacket lookPkt = MakeLookDelta(lookSrc);
    CHECK(lookPkt.disableRingBlur == 1);
    CHECK(lookPkt.selectionIndicator == static_cast<uint32_t>(SelectionIndicatorStyle::PointerLine));
    CHECK(ApplyDeltaToConfig(cfg, lookPkt));
    CHECK(cfg.surfaceTexture == SurfaceTexture::TaskbarGlass);
    CHECK(cfg.useCustomSurfaceColor);
    CHECK(cfg.surfaceColor == L"#2A1B4E");
    CHECK(cfg.glassLevel == 72);
    CHECK(std::abs(cfg.ringRadiusDip - 140.0) < 0.01);
    CHECK(cfg.disableRingBlur == true);
    CHECK(cfg.selectionIndicator == SelectionIndicatorStyle::PointerLine);
    CHECK(cfg.pinnedSlots.size() == initialPins);

    // Clear disableRingBlur + switch selectionIndicator to GlowOnly via Delta IPC
    lookSrc.disableRingBlur = false;
    lookSrc.selectionIndicator = SelectionIndicatorStyle::GlowOnly;
    CHECK(ApplyDeltaToConfig(cfg, MakeLookDelta(lookSrc)));
    CHECK(cfg.disableRingBlur == false);
    CHECK(cfg.selectionIndicator == SelectionIndicatorStyle::GlowOnly);

    SwitcherConfig trigSrc = cfg;
    trigSrc.triggers = { soloWin, altTab, rlChord };
    CHECK(ApplyDeltaToConfig(cfg, MakeTriggersDelta(trigSrc)));
    CHECK(cfg.triggers.size() == 3);
    CHECK(cfg.triggers[0].kind == TriggerKind::SoloModifier && cfg.triggers[0].vk == VK_LWIN);
    CHECK(cfg.triggers[1].profileId == L"dev");
    CHECK(cfg.winKeyTrigger == true);
    CHECK(cfg.interceptAltTab == true);
    CHECK(cfg.mouseTrigger == MouseTriggerButton::RightLeftChord);

    // Removing SoloModifier(VK_LWIN) via Delta IPC clears winKeyTrigger mirror too.
    trigSrc.triggers = { altTab, rlChord };
    CHECK(ApplyDeltaToConfig(cfg, MakeTriggersDelta(trigSrc)));
    CHECK(cfg.winKeyTrigger == false);

    TriggerBinding keyF1{ TriggerKind::KeyChord, MouseTriggerButton::Disabled, 0, VK_F1, L"default" };
    TriggerBinding keyTilde{ TriggerKind::KeyChord, MouseTriggerButton::Disabled, 0, VK_OEM_3, L"default" };
    TriggerBinding sideBack{ TriggerKind::MouseButton, MouseTriggerButton::SideBack, 0, 0, L"default" };
    TriggerBinding sideFwd{ TriggerKind::MouseButton, MouseTriggerButton::SideForward, 0, 0, L"default" };
    SwitcherConfig sixSrc = cfg;
    sixSrc.triggers = { sideBack, sideFwd, soloWin, altTab, keyF1, keyTilde };
    CHECK(ApplyDeltaToConfig(cfg, MakeTriggersDelta(sixSrc)));
    CHECK(cfg.triggers.size() == 6);
    CHECK(cfg.triggers[0].kind == TriggerKind::MouseButton && cfg.triggers[0].mouseButton == MouseTriggerButton::SideBack);
    CHECK(cfg.triggers[1].kind == TriggerKind::MouseButton && cfg.triggers[1].mouseButton == MouseTriggerButton::SideForward);
    CHECK(cfg.triggers[2].kind == TriggerKind::SoloModifier && cfg.triggers[2].vk == VK_LWIN);
    CHECK(cfg.triggers[3].kind == TriggerKind::KeyChord && cfg.triggers[3].modifiers == MOD_ALT && cfg.triggers[3].vk == VK_TAB);
    CHECK(cfg.triggers[4].kind == TriggerKind::KeyChord && cfg.triggers[4].modifiers == 0 && cfg.triggers[4].vk == VK_F1);
    CHECK(cfg.triggers[5].kind == TriggerKind::KeyChord && cfg.triggers[5].modifiers == 0 && cfg.triggers[5].vk == VK_OEM_3);

    SwitcherConfig gestSrc = cfg;
    gestSrc.gestureTapOpenClose = false;
    gestSrc.gestureHoldReleaseSwitch = true;
    gestSrc.doubleTapLastApp = false;
    gestSrc.pointerFollow = false;
    CHECK(ApplyDeltaToConfig(cfg, MakeGesturesDelta(gestSrc)));
    CHECK(!cfg.gestureTapOpenClose && cfg.gestureHoldReleaseSwitch);
    CHECK(!cfg.doubleTapLastApp && !cfg.pointerFollow);
    CHECK(cfg.pinnedSlots.size() == initialPins);

    const WinRingsDeltaPacket openEdit = MakeOpenProfileForEditDelta(420, 360, L"SMenu");
    CHECK(openEdit.op == DeltaOp::PreviewLiveRing && openEdit.intParam == 2u);
    CHECK(openEdit.anchorScreenX == 420 && openEdit.anchorScreenY == 360);
    CHECK(std::wstring(openEdit.previewProfileId) == L"SMenu");

    for (UINT sysVk : { UINT('I'), UINT('R'), UINT('S'), UINT('D'), UINT('E'), UINT('X'), UINT('L'), UINT('V'),
                        UINT('1'), UINT(VK_LEFT), UINT(VK_RIGHT), UINT(VK_UP), UINT(VK_DOWN),
                        UINT(VK_TAB), UINT(VK_ESCAPE), UINT(VK_RETURN), UINT(VK_SPACE), UINT(VK_OEM_PERIOD), UINT(VK_OEM_MINUS) })
    {
        CHECK(ShouldPassThroughWinSystemChord(true, sysVk));
        CHECK(!ShouldPassThroughWinSystemChord(false, sysVk));
    }
    for (UINT modVk : { UINT(VK_LWIN), UINT(VK_RWIN), UINT(VK_LSHIFT), UINT(VK_RSHIFT), UINT(VK_LCONTROL), UINT(VK_LMENU) })
    {
        CHECK(!ShouldPassThroughWinSystemChord(true, modVk));
    }
    CHECK(ResolveWinKeyHeld(true, false, -1.0, false));
    CHECK(ResolveWinKeyHeld(false, false, -1.0, true));
    CHECK(ResolveWinKeyHeld(false, true, 12.0, false));
    CHECK(!ResolveWinKeyHeld(false, true, 250.0, false));
    CHECK(!ResolveWinKeyHeld(false, false, -1.0, false));
}

static void TestSlotMatchingAndPreviews()
{
    CHECK(IsExplorerExecutablePath(L"C:\\Windows\\explorer.exe"));
    CHECK(IsExplorerExecutablePath(L"C:/Windows/Explorer.EXE"));
    CHECK(IsExplorerExecutablePath(L"explorer.exe"));
    CHECK(!IsExplorerExecutablePath(L"C:\\Windows\\notepad.exe"));
    CHECK(!IsExplorerExecutablePath(L""));

    const std::wstring dlPath = L"C:\\Users\\Administrator\\Downloads";
    CHECK(ExplorerWindowMatchesFolder(L"Downloads - File Explorer", dlPath));
    CHECK(ExplorerWindowMatchesFolder(L"downloads - file explorer", dlPath + L"\\"));
    CHECK(ExplorerWindowMatchesFolder(L"Downloads", dlPath));
    CHECK(ExplorerWindowMatchesFolder(L"C:\\Users\\Administrator\\Downloads - File Explorer", L"C:/Users/Administrator/Downloads/"));
    CHECK(!ExplorerWindowMatchesFolder(L"Documents - File Explorer", dlPath));
    CHECK(!ExplorerWindowMatchesFolder(L"This PC - File Explorer", dlPath));
    CHECK(!ExplorerWindowMatchesFolder(L"Recycle Bin - File Explorer", dlPath));
    CHECK(!ExplorerWindowMatchesFolder(L"C:", L"C:\\"));
    CHECK(ExplorerWindowMatchesFolder(L"C:\\ - File Explorer", L"C:\\"));

    CHECK(ExplorerWindowMatchesRecycleBin(L"Recycle Bin - File Explorer"));
    CHECK(ExplorerWindowMatchesRecycleBin(L"recycle bin"));
    CHECK(ExplorerWindowMatchesRecycleBin(L"Corbeille - File Explorer", L"Corbeille"));
    CHECK(!ExplorerWindowMatchesRecycleBin(L"Downloads - File Explorer"));
    CHECK(!ExplorerWindowMatchesRecycleBin(L""));

    CHECK(ShouldShowSlotWindowPreview(SlotKind::App, 1, true));
    CHECK(!ShouldShowSlotWindowPreview(SlotKind::App, 1, false));
    CHECK(ShouldShowSlotWindowPreview(SlotKind::App, 2, false));
    CHECK(!ShouldShowSlotWindowPreview(SlotKind::Folder, 1, true));
    CHECK(!ShouldShowSlotWindowPreview(SlotKind::Folder, 3, false));
    CHECK(!ShouldShowSlotWindowPreview(SlotKind::RecycleBin, 1, true));
    CHECK(!ShouldShowSlotWindowPreview(SlotKind::RecycleBin, 3, false));

    CHECK(ExplorerWindowMatchesControlPanel(L"Control Panel"));
    CHECK(ExplorerWindowMatchesControlPanel(L"All Control Panel Items - File Explorer"));
    CHECK(!ExplorerWindowMatchesControlPanel(L"Downloads - File Explorer"));
    CHECK(IsSystemSettingsExePath(L"C:\\Windows\\ImmersiveControlPanel\\SystemSettings.exe"));
    CHECK(!IsSystemSettingsExePath(L"C:\\Windows\\notepad.exe"));

    CHECK(CanSlotToggleRunAsAdmin(SlotKind::App, L"C:\\Windows\\System32\\cmd.exe"));
    CHECK(CanSlotToggleRunAsAdmin(SlotKind::Script, L"D:\\tools\\run.ps1"));
    CHECK(CanSlotToggleRunAsAdmin(SlotKind::File, L"C:\\Windows\\System32\\eventvwr.msc"));
    CHECK(!CanSlotToggleRunAsAdmin(SlotKind::App, L"winrings://power/shutdown"));
    CHECK(!CanSlotToggleRunAsAdmin(SlotKind::File, L"ms-settings:about"));
    CHECK(!CanSlotToggleRunAsAdmin(SlotKind::Website, L"https://example.com"));
    CHECK(!CanSlotToggleRunAsAdmin(SlotKind::Folder, L"C:\\Users"));
    CHECK(!CanSlotToggleRunAsAdmin(SlotKind::Collection, L""));
    CHECK(!CanSlotToggleRunAsAdmin(SlotKind::RecycleBin, L""));

    CHECK(FormatCustomIconDisplayName(L"") == L"Default icon");
    CHECK(FormatCustomIconDisplayName(L"builtin:power") == L"Built-in icon");
    CHECK(FormatCustomIconDisplayName(L"C:\\Icons\\handy.png") == L"handy.png");
    CHECK(FormatCustomIconDisplayName(L"icons/example.ico") == L"example.ico");
}

static void TestDragSpringAndReorder()
{
    const auto s0 = EvaluateSpringHover(0.0);
    CHECK(std::abs(s0.scaleMultiplier - 1.0) < 1e-6 && !s0.pulsing && !s0.shouldActivate);
    const auto s250 = EvaluateSpringHover(250.0);
    CHECK(std::abs(s250.scaleMultiplier - 1.0) < 1e-6 && !s250.pulsing && !s250.shouldActivate);
    const auto s499 = EvaluateSpringHover(499.0);
    CHECK(std::abs(s499.scaleMultiplier - 1.0) < 1e-6 && !s499.pulsing && !s499.shouldActivate);

    const auto b1Peak = EvaluateSpringHover(552.5);
    CHECK(b1Peak.pulsing && !b1Peak.shouldActivate && b1Peak.scaleMultiplier > 1.18);
    const auto b1Dip = EvaluateSpringHover(657.5);
    CHECK(b1Dip.pulsing && !b1Dip.shouldActivate && b1Dip.scaleMultiplier < 0.92);
    const auto b2Peak = EvaluateSpringHover(762.5);
    CHECK(b2Peak.pulsing && !b2Peak.shouldActivate && b2Peak.scaleMultiplier > 1.18);
    const auto b2Dip = EvaluateSpringHover(867.5);
    CHECK(b2Dip.pulsing && !b2Dip.shouldActivate && b2Dip.scaleMultiplier < 0.92);

    const auto trigger = EvaluateSpringHover(920.0);
    CHECK(!trigger.pulsing && trigger.shouldActivate && std::abs(trigger.scaleMultiplier - 1.0) < 1e-6);

    CHECK(ComputeReorderTargetSlotIndex(0.0, -90.0, 5, 8) == 0);
    CHECK(ComputeReorderTargetSlotIndex(90.0, 0.0, 5, 8) == 2);
    CHECK(ComputeReorderTargetSlotIndex(0.0, 90.0, 5, 8) == 4);
    CHECK(ComputeReorderTargetSlotIndex(-90.0, 0.0, 5, 8) == 4);
    CHECK(ComputeReorderTargetSlotIndex(90.0, 0.0, 1, 8) == 0);

    CHECK(ComputeUnpinnedDragTargetIndex(0.0, -90.0, 5, 8) == 0);
    CHECK(ComputeUnpinnedDragTargetIndex(0.0, 90.0, 5, 8) == 4);
    CHECK(ComputeUnpinnedDragTargetIndex(-90.0, 90.0, 5, 8) == 5);
    CHECK(ComputeUnpinnedDragTargetIndex(-90.0, 0.0, 5, 8) == 5);
    CHECK(ComputeUnpinnedDragTargetIndex(0.0, 90.0, 0, 8) == 0);

    std::vector<int> v1{ 10, 20, 30, 40, 50 };
    ReorderVectorElement(v1, 0, 3);
    CHECK((v1 == std::vector<int>{ 20, 30, 40, 10, 50 }));

    std::vector<int> v2{ 10, 20, 30, 40, 50 };
    ReorderVectorElement(v2, 4, 1);
    CHECK((v2 == std::vector<int>{ 10, 50, 20, 30, 40 }));

    std::vector<int> v3{ 10, 20, 30, 40, 50 };
    ReorderVectorElement(v3, 2, 2);
    CHECK((v3 == std::vector<int>{ 10, 20, 30, 40, 50 }));
}

static void TestHiddenPinsSearchAndReorderMapping()
{
    const auto handyAliases = BuildBasicSearchAliases(L"Handy", L"D:\\Portable\\Tools\\handy.exe");
    CHECK(ScoreAliases(handyAliases, L"han") == 0);
    CHECK(ScoreAliases(handyAliases, L"handy") == 0);
    CHECK(ScoreAliases(handyAliases, L"portable") == -1);
    CHECK(ScoreAliases(handyAliases, L"tools") == -1);

    const auto siteAliases = BuildBasicSearchAliases(L"GitHub", L"https://www.github.com/org/repo");
    CHECK(ScoreAliases(siteAliases, L"git") == 0);
    CHECK(ScoreAliases(siteAliases, L"github.com") == 0);

    const auto cmdAliases = BuildBasicSearchAliases(L"Admin Shell", L"C:\\Windows\\System32\\cmd.exe");
    CHECK(ScoreAliases(cmdAliases, L"cmd") == 0);
    CHECK(ScoreAliases(cmdAliases, L"as") == 2);

    CHECK(CanonicalSearchKey(L"\"D:/Portable/Handy/handy.exe\"") == L"d:\\portable\\handy\\handy.exe");
    CHECK(CanonicalSearchKey(L"D:\\Portable\\Folder\\") == L"d:\\portable\\folder");
    CHECK(CanonicalSearchKey(L"HTTPS://Example.COM/app") == L"https://example.com/app");

    CHECK(CompareSearchRankKey(SearchRankKey{ 0, 2, 4 }, SearchRankKey{ 1, 0, 10 }));
    CHECK(CompareSearchRankKey(SearchRankKey{ 0, 0, 12 }, SearchRankKey{ 0, 1, 5 }));
    CHECK(CompareSearchRankKey(SearchRankKey{ 0, 1, 12 }, SearchRankKey{ 0, 2, 5 }));
    CHECK(CompareSearchRankKey(SearchRankKey{ 1, 1, 5 }, SearchRankKey{ 1, 1, 9 }));

    const std::vector<std::wstring> downloadsPrimary{ L"Downloads" };
    const std::vector<std::wstring> downloadsSecondary{ L"Handy-portable.zip", L"Handy - File Explorer" };
    const std::vector<std::wstring> handyPrimary{ L"Handy", L"handy.exe" };
    CHECK(ScoreSlotAliases(downloadsPrimary, downloadsSecondary, L"ha") == 4);
    CHECK(ScoreSlotAliases(downloadsPrimary, downloadsSecondary, L"han") == 4);
    CHECK(ScoreSlotAliases(handyPrimary, {}, L"ha") == 0);
    CHECK(ScoreSlotAliases(handyPrimary, {}, L"han") == 0);
    CHECK(CompareSearchRankKey(SearchRankKey{ 0, 1, 5 }, SearchRankKey{ 4, 0, 9 }));
    CHECK(CompareSearchRankKey(SearchRankKey{ 0, 1, 5 }, SearchRankKey{ 3, 0, 5 }));
    CHECK(ScoreSlotAliases(downloadsPrimary, downloadsSecondary, L"portable") == 5);
    CHECK(ScoreSlotAliases(downloadsPrimary, downloadsSecondary, L"nomatch") == -1);

    const std::vector<bool> hiddenFlags{ false, true, false, true, false };
    CHECK(MapVisiblePinnedIndexToConfigIndex(hiddenFlags, 0) == 0);
    CHECK(MapVisiblePinnedIndexToConfigIndex(hiddenFlags, 1) == 2);
    CHECK(MapVisiblePinnedIndexToConfigIndex(hiddenFlags, 2) == 4);
    CHECK(MapVisiblePinnedIndexToConfigIndex(hiddenFlags, 3) == static_cast<size_t>(-1));
    CHECK(MapVisiblePinnedInsertPosToConfigIndex(hiddenFlags, 0) == 0);
    CHECK(MapVisiblePinnedInsertPosToConfigIndex(hiddenFlags, 1) == 2);
    CHECK(MapVisiblePinnedInsertPosToConfigIndex(hiddenFlags, 2) == 4);
    CHECK(MapVisiblePinnedInsertPosToConfigIndex(hiddenFlags, 3) == 5);
    CHECK(ShouldKeepSearchSelectionOnPointer(-1, -1));
    CHECK(!ShouldKeepSearchSelectionOnPointer(2, -1));
    CHECK(!ShouldKeepSearchSelectionOnPointer(-1, 0));

    wchar_t tempDir[MAX_PATH]{};
    GetTempPathW(_countof(tempDir), tempDir);
    const std::wstring testDir = std::wstring(tempDir) + L"WinRingsSearchTest_" + std::to_wstring(GetCurrentProcessId());
    const std::wstring cfgPath = testDir + L"\\config.json";
    const std::wstring legacySearchPath = testDir + L"\\search.json";
    CreateDirectoryW(testDir.c_str(), nullptr);

    SwitcherConfig cfg = SwitcherConfig::CreateDefault();
    PinnedSlotConfig handyPin{ L"pin-handy", SlotKind::App, L"Handy", L"D:\\Portable\\Handy\\handy.exe", L"C:\\Icons\\handy.png", 8, {}, true, L"--tray", true };
    PinnedSlotConfig hiddenFolder{ L"pin-notes", SlotKind::Folder, L"Notes", L"D:\\Notes", L"", 6, {}, false, L"", true };
    cfg.FindProfile(L"default")->pinnedSlots.push_back(handyPin);
    cfg.FindProfile(L"SMenu")->pinnedSlots.push_back(hiddenFolder);
    cfg.PullFromDefaultProfileMirror();
    CHECK(cfg.SaveToFile(cfgPath));
    CHECK(GetFileAttributesW(legacySearchPath.c_str()) == INVALID_FILE_ATTRIBUTES);

    SwitcherConfig inlineRoundTrip;
    CHECK(SwitcherConfig::ParseJsonUtf8(cfg.ToJsonUtf8(true), inlineRoundTrip));
    CHECK(inlineRoundTrip.FindProfile(L"default")->pinnedSlots.back().hiddenFromRing);

    SwitcherConfig loaded;
    CHECK(SwitcherConfig::LoadFromFile(cfgPath, loaded));
    const RingProfileConfig* defLoaded = loaded.FindProfile(L"default");
    const RingProfileConfig* smenuLoaded = loaded.FindProfile(L"SMenu");
    CHECK(defLoaded != nullptr && defLoaded->pinnedSlots.back().id == L"pin-handy");
    CHECK(defLoaded->pinnedSlots.back().hiddenFromRing == true);
    CHECK(defLoaded->pinnedSlots.back().runAsAdmin == true);
    CHECK(defLoaded->pinnedSlots.back().iconCacheFile == L"C:\\Icons\\handy.png");
    CHECK(smenuLoaded != nullptr && smenuLoaded->pinnedSlots.back().id == L"pin-notes");
    CHECK(smenuLoaded->pinnedSlots.back().hiddenFromRing == true);

    const std::string legacyJson =
        "{\"version\":1,\"items\":[{\"id\":\"srch-1\",\"kind\":\"Website\",\"label\":\"Docs\",\"pathOrUrl\":\"https://example.com/docs\",\"iconCacheFile\":\"\",\"maxFolderItems\":8,\"items\":[]}]}";
    HANDLE hLegacy = CreateFileW(legacySearchPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(hLegacy != INVALID_HANDLE_VALUE);
    if (hLegacy != INVALID_HANDLE_VALUE)
    {
        DWORD wr = 0;
        WriteFile(hLegacy, legacyJson.data(), static_cast<DWORD>(legacyJson.size()), &wr, nullptr);
        CloseHandle(hLegacy);
    }
    SwitcherConfig migrated;
    CHECK(SwitcherConfig::LoadFromFile(cfgPath, migrated));
    const auto& migratedPins = migrated.FindProfile(L"default")->pinnedSlots;
    CHECK(migratedPins.back().label == L"Docs" && migratedPins.back().hiddenFromRing);

    CleanupTempConfigDir(testDir);
}

static void TestSettingsStageAndPreviewMath()
{
    CHECK(kSettingsTabCount == 5);
    CHECK(!ShouldShowLiveRingForTab(0, false, true, false)); // 0 = General never shows live Ring
    CHECK(ShouldShowLiveRingForTab(1, false, true, false));  // 1 = Appearance shows Ring
    CHECK(ShouldShowLiveRingForTab(2, false, true, false));  // 2 = Profiles shows Ring
    CHECK(!ShouldShowLiveRingForTab(3, false, true, false)); // 3 = TopBarIsland full-width, no Ring
    CHECK(!ShouldShowLiveRingForTab(4, false, true, false)); // 4 = GesturesSnap full-width, no Ring
    CHECK(!ShouldShowLiveRingForTab(SettingsTab::TopBarIsland, false, true, false));
    CHECK(!ShouldShowLiveRingForTab(SettingsTab::GesturesSnap, false, true, false));
    CHECK(ShouldShowLiveRingForTab(SettingsTab::Appearance, false, true, false));
    CHECK(ShouldShowLiveRingForTab(SettingsTab::Profiles, false, true, false));
    CHECK(TabUsesFullWidthLayout(SettingsTab::General));
    CHECK(!TabUsesFullWidthLayout(SettingsTab::Appearance));
    CHECK(!TabUsesFullWidthLayout(SettingsTab::Profiles));
    CHECK(TabUsesFullWidthLayout(SettingsTab::TopBarIsland));
    CHECK(TabUsesFullWidthLayout(SettingsTab::GesturesSnap));
    CHECK(!ShouldShowLiveRingForTab(1, true, true, false));  // Minimized hides Ring
    CHECK(!ShouldShowLiveRingForTab(2, false, false, false)); // Inactive hides Ring
    CHECK(!ShouldShowLiveRingForTab(1, false, true, true));  // Paused hides Ring

    const POINT c100 = ComputeRingStageCenterPhysical(POINT{ 100, 50 }, 1.0, 488.0f, 16.0f, 784.0f, 508.0f);
    CHECK(c100.x == 736 && c100.y == 312);

    const POINT c150 = ComputeRingStageCenterPhysical(POINT{ 120, 80 }, 1.5, 488.0f, 16.0f, 784.0f, 508.0f);
    CHECK(c150.x == 1074 && c150.y == 473);

    const RectD work{ 0.0, 0.0, 1920.0, 1040.0 };
    const PointD interior = ComputePreviewRingClampedCenter(736.0, 312.0, 149.6, work);
    CHECK(std::abs(interior.x - 736.0) < 0.001 && std::abs(interior.y - 312.0) < 0.001);

    const PointD edge = ComputePreviewRingClampedCenter(20.0, 1030.0, 149.6, work);
    CHECK(std::abs(edge.x - 157.6) < 0.001);
    CHECK(std::abs(edge.y - (1040.0 - 157.6)) < 0.001);

    const double hitDefault = ComputePreviewOverlayHitRadiusDip(149.6, 380.0);
    CHECK(std::abs(hitDefault - 151.6) < 0.001);
    const double hitClampedMax = ComputePreviewOverlayHitRadiusDip(390.0, 380.0);
    CHECK(std::abs(hitClampedMax - 380.0) < 0.001);
    const double hitClampedMin = ComputePreviewOverlayHitRadiusDip(-20.0, 380.0);
    CHECK(std::abs(hitClampedMin - 24.0) < 0.001);

    CHECK(ShouldClipOverlayToActiveRegion(true, false));
    CHECK(!ShouldClipOverlayToActiveRegion(false, false));
    CHECK(ShouldClipOverlayToActiveRegion(true, true)); // Never unclip full 760x760 TOPMOST box while open

    CHECK(!IsRingSlotPressWithinOuterRadius(20.0, 32.0, 149.6));
    CHECK(IsRingSlotPressWithinOuterRadius(96.0, 32.0, 149.6));
    CHECK(IsRingSlotPressWithinOuterRadius(151.0, 32.0, 149.6));
    CHECK(!IsRingSlotPressWithinOuterRadius(155.0, 32.0, 149.6));

    CHECK(std::abs(ResolveSidebarIconHoverAlpha(false, false) - 0.0f) < 0.001f);
    CHECK(std::abs(ResolveSidebarIconHoverAlpha(false, true) - 0.45f) < 0.001f);
    CHECK(std::abs(ResolveSidebarIconHoverAlpha(true, true) - 1.0f) < 0.001f);
    CHECK(std::abs(ResolveSidebarIconHoverAlpha(true, false) - 1.0f) < 0.001f);

    CHECK(ShouldFooterStatusClickTogglePause(true, false));
    CHECK(ShouldFooterStatusClickTogglePause(false, true));
    CHECK(!ShouldFooterStatusClickTogglePause(false, false));

    CHECK(std::abs(ComputeUnifiedProfilesCardBottomDip(184.0f, 0, 28.0f, 4.0f, 512.0f) - 184.0f) < 0.001f);
    CHECK(std::abs(ComputeUnifiedProfilesCardBottomDip(184.0f, 2, 28.0f, 4.0f, 512.0f) - 248.0f) < 0.001f);
    CHECK(std::abs(ComputeUnifiedProfilesCardBottomDip(184.0f, 4, 28.0f, 4.0f, 512.0f) - 304.0f) < 0.001f);
    CHECK(std::abs(ComputeUnifiedProfilesCardBottomDip(184.0f, 20, 28.0f, 4.0f, 512.0f) - 512.0f) < 0.001f);

    CHECK(!ShouldShowProfileDeleteAction(true, false));
    CHECK(!ShouldShowProfileDeleteAction(false, true));
    CHECK(ShouldShowProfileDeleteAction(false, false));
}

static void TestSnapEdgeClassification()
{
    CHECK(SwitcherConfig::CreateDefault().dragToSnapUseSnapAssist == false);

    CHECK(ClassifySnapEdge(10, 400, 0, 0, 1280, 800, 56, 44) == SnapZone::Left);
    CHECK(ClassifySnapEdge(1260, 400, 0, 0, 1280, 800, 56, 44) == SnapZone::Right);
    CHECK(ClassifySnapEdge(640, 12, 0, 0, 1280, 800, 56, 44) == SnapZone::TopMaximize);
    CHECK(ClassifySnapEdge(640, 400, 0, 0, 1280, 800, 56, 44) == SnapZone::None);
    CHECK(ClassifySnapEdge(-10, 400, 0, 0, 1280, 800, 56, 44) == SnapZone::None);
    CHECK(ClassifySnapEdge(-1270, 400, -1280, 0, 0, 800, 56, 44) == SnapZone::Left);

    const SnapRect rLeft = ComputeDirectSnapRect(SnapZone::Left, 0, 0, 1920, 1080, 7, 0, 7, 7);
    CHECK(rLeft.left == -7 && rLeft.top == 0 && rLeft.right == 967 && rLeft.bottom == 1087);

    const SnapRect rRight = ComputeDirectSnapRect(SnapZone::Right, 0, 0, 1920, 1080, 7, 0, 7, 7);
    CHECK(rRight.left == 953 && rRight.top == 0 && rRight.right == 1927 && rRight.bottom == 1087);

    const SnapRect rMax = ComputeDirectSnapRect(SnapZone::TopMaximize, 0, 0, 1920, 1080, 0, 0, 0, 0);
    CHECK(rMax.left == 0 && rMax.top == 0 && rMax.right == 1920 && rMax.bottom == 1080);

    const SnapRect rNegLeft = ComputeDirectSnapRect(SnapZone::Left, -1920, 0, 0, 1080, 7, 0, 7, 7);
    CHECK(rNegLeft.left == -1927 && rNegLeft.top == 0 && rNegLeft.right == -953 && rNegLeft.bottom == 1087);

    const SnapRect rClamp = ComputeDirectSnapRect(SnapZone::Left, 0, 0, 1920, 1080, -5, 99, 7, 7);
    CHECK(rClamp.left == 0 && rClamp.top == -32 && rClamp.right == 967 && rClamp.bottom == 1087);

    CHECK(IsNormalizedPointInTouchpadCorner(0.90, 0.08, true, 18));
    CHECK(IsNormalizedPointInTouchpadCorner(0.82, 0.18, true, 18));
    CHECK(!IsNormalizedPointInTouchpadCorner(0.80, 0.10, true, 18));
    CHECK(!IsNormalizedPointInTouchpadCorner(0.90, 0.25, true, 18));
    CHECK(IsNormalizedPointInTouchpadCorner(0.10, 0.10, false, 18));
    CHECK(!IsNormalizedPointInTouchpadCorner(0.50, 0.10, false, 18));
    CHECK(!IsNormalizedPointInTouchpadCorner(-0.05, 0.05, false, 18));
    CHECK(!IsNormalizedPointInTouchpadCorner(1.05, 0.05, true, 18));
}

static void TestTopBarClampAndSearchPin()
{
    const auto dropClamp = ClampTopDockedTaskbarWindowPos(true, 0, 1200, 42, 108, true, true, 1128, 72, 0, 42);
    CHECK(dropClamp.modifiedMove && dropClamp.y == 0);
    CHECK(dropClamp.modifiedSize && dropClamp.cy == 42);

    const auto okTop = ClampTopDockedTaskbarWindowPos(true, 0, 1200, 42, 108, true, true, 0, 42, 0, 42);
    CHECK(!okTop.modifiedMove && !okTop.modifiedSize);

    const auto autoHide = ClampTopDockedTaskbarWindowPos(true, 0, 1200, 42, 108, true, true, -40, 2, -40, 2);
    CHECK(!autoHide.modifiedMove && autoHide.y == -40);
    CHECK(!autoHide.modifiedSize && autoHide.cy == 2);

    const auto unlocked = ClampTopDockedTaskbarWindowPos(false, 0, 1200, 42, 108, true, true, 1128, 72, 0, 42);
    CHECK(!unlocked.modifiedMove && unlocked.y == 1128);
    CHECK(!unlocked.modifiedSize && unlocked.cy == 72);

    const auto negMon = ClampTopDockedTaskbarWindowPos(true, -1080, 0, 42, 108, true, false, -72, 42, -1080, 42);
    CHECK(negMon.modifiedMove && negMon.y == -1080);
    CHECK(!negMon.modifiedSize);

    CHECK(ChooseSearchPinPath(
        L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Brave.lnk",
        L"C:\\Program Files\\BraveSoftware\\Brave-Browser\\Application\\brave.exe",
        L"") == L"C:\\Program Files\\BraveSoftware\\Brave-Browser\\Application\\brave.exe");
    CHECK(ChooseSearchPinPath(
        L"C:\\Users\\A\\Desktop\\App.lnk",
        L"C:\\App\\app.exe",
        L"--profile=work") == L"C:\\Users\\A\\Desktop\\App.lnk");
    CHECK(ChooseSearchPinPath(
        L"shell:AppsFolder\\Microsoft.WindowsTerminal_8wekyb3d8bbwe!App",
        L"",
        L"") == L"shell:AppsFolder\\Microsoft.WindowsTerminal_8wekyb3d8bbwe!App");

    std::vector<PinnedSlotConfig> pins;
    PinnedSlotConfig p1;
    p1.id = L"pin-1";
    p1.kind = SlotKind::App;
    p1.label = L"Brave";
    p1.pathOrUrl = L"C:\\Program Files\\BraveSoftware\\Brave-Browser\\Application\\brave.exe";
    pins.push_back(p1);

    PinnedSlotConfig p2;
    p2.id = L"col-1";
    p2.kind = SlotKind::Collection;
    p2.label = L"Col";
    pins.push_back(p2);

    CHECK(FindPinnedSlotIndexByPath(
        pins,
        L"c:/Program Files/BraveSoftware/Brave-Browser/Application/BRAVE.EXE",
        L"C:\\ProgramData\\Start Menu\\Brave.lnk") == 0);
    CHECK(FindPinnedSlotIndexByPath(
        pins,
        L"C:\\Program Files\\Everything\\Everything.exe",
        L"") == -1);
}

static void TestAdminBridgeDecisionAndPayload()
{
    CHECK(!ShouldAdminBridgeInterceptInput(false, true, true, false, true, true, false));
    CHECK(!ShouldAdminBridgeInterceptInput(true, false, true, false, true, true, false));
    CHECK(!ShouldAdminBridgeInterceptInput(true, true, false, false, true, true, false));
    CHECK(!ShouldAdminBridgeInterceptInput(true, true, true, true, true, true, false));

    CHECK(ShouldAdminBridgeInterceptInput(true, true, true, false, true, false, true));
    CHECK(ShouldAdminBridgeInterceptInput(true, true, true, false, true, false, false));

    CHECK(!ShouldAdminBridgeInterceptInput(true, true, true, false, false, true, true));
    CHECK(ShouldAdminBridgeInterceptInput(true, true, true, false, false, true, false));
    CHECK(!ShouldAdminBridgeInterceptInput(true, true, true, false, false, false, false));

    CHECK(!IsProcessElevated(0));
    CHECK(!IsWindowElevated(nullptr));
    static_assert(sizeof(WinRingsAdminWindowActionPayload) == 48, "Unexpected payload size");
    static_assert(sizeof(WinRingsAdminWindowActionPayload) % 8 == 0, "Payload must stay 8-byte aligned");
}

static void TestMaximizedRefitGeometry()
{
    const auto fullOk = ComputeMaximizedRefitRect(
        0, 0, 1920, 1200,
        0, 0, 1920, 1200,
        -11, -11, 1931, 1211);
    CHECK(!fullOk.shouldRefit);

    const auto pushedTopDwm = ComputeMaximizedRefitRect(
        0, 0, 1920, 1200,
        0, 42, 1920, 1200,
        -11, 31, 1931, 1211);
    CHECK(pushedTopDwm.shouldRefit);
    CHECK(pushedTopDwm.left == -11 && pushedTopDwm.top == -11 &&
        pushedTopDwm.width == 1942 && pushedTopDwm.height == 1222);

    const auto pushedTopFlat = ComputeMaximizedRefitRect(
        0, 0, 1920, 1200,
        0, 42, 1920, 1200,
        0, 42, 1920, 1200);
    CHECK(pushedTopFlat.shouldRefit);
    CHECK(pushedTopFlat.left == 0 && pushedTopFlat.top == 0 &&
        pushedTopFlat.width == 1920 && pushedTopFlat.height == 1200);

    const auto pushedBottom = ComputeMaximizedRefitRect(
        0, 0, 1280, 800,
        0, 0, 1280, 752,
        -8, -8, 1288, 760);
    CHECK(pushedBottom.shouldRefit);
    CHECK(pushedBottom.left == -8 && pushedBottom.top == -8 &&
        pushedBottom.width == 1296 && pushedBottom.height == 816);

    const auto fixedMax = ComputeMaximizedRefitRect(
        0, 0, 1920, 1200,
        0, 42, 1400, 1200,
        0, 42, 1400, 1200);
    CHECK(!fixedMax.shouldRefit);

    const auto tinyWin = ComputeMaximizedRefitRect(
        0, 0, 1920, 1200,
        0, 42, 400, 300,
        0, 42, 400, 300);
    CHECK(!tinyWin.shouldRefit);

    const auto secMon = ComputeMaximizedRefitRect(
        -1920, 0, 0, 1080,
        -1920, 42, 0, 1080,
        -1928, 34, 8, 1088);
    CHECK(secMon.shouldRefit);
    CHECK(secMon.left == -1928 && secMon.top == -8 &&
        secMon.width == 1936 && secMon.height == 1096);
}

static void TestFullWorkAreaAndWakeHelpers()
{
    // Bug #1 debounced maximized-window refit delay helper checks
    // Initial event (pendingSince == 0 -> quietDelayMs)
    CHECK(ComputeDebouncedRefitDelayMs(10000ull, 0ull, 140u, 450u) == 140u);

    // Mid-burst (remaining >= quietDelayMs -> quietDelayMs)
    CHECK(ComputeDebouncedRefitDelayMs(10100ull, 10000ull, 140u, 450u) == 140u);
    CHECK(ComputeDebouncedRefitDelayMs(10310ull, 10000ull, 140u, 450u) == 140u);

    // Near-cap clamping (elapsed 380 / maxWait 450 -> 70; elapsed 449 / maxWait 450 -> 1)
    CHECK(ComputeDebouncedRefitDelayMs(10380ull, 10000ull, 140u, 450u) == 70u);
    CHECK(ComputeDebouncedRefitDelayMs(10449ull, 10000ull, 140u, 450u) == 1u);

    // At/past-cap flush (returns 0 -> flush immediately)
    CHECK(ComputeDebouncedRefitDelayMs(10450ull, 10000ull, 140u, 450u) == 0u);
    CHECK(ComputeDebouncedRefitDelayMs(10800ull, 10000ull, 140u, 450u) == 0u);

    // Clock wrap / now <= pendingSince safety (returns quietDelayMs)
    CHECK(ComputeDebouncedRefitDelayMs(10000ull, 10000ull, 140u, 450u) == 140u);
    CHECK(ComputeDebouncedRefitDelayMs(9900ull, 10000ull, 140u, 450u) == 140u);

    // Zero quietDelayMs -> 0, zero maxWaitMs -> quietDelayMs
    CHECK(ComputeDebouncedRefitDelayMs(10050ull, 10000ull, 0u, 450u) == 0u);
    CHECK(ComputeDebouncedRefitDelayMs(10050ull, 0ull, 0u, 0u) == 0u);
    CHECK(ComputeDebouncedRefitDelayMs(10500ull, 10000ull, 140u, 0u) == 140u);

    // Bug #1 / #2 fullscreen refit skip checks (normal maximized window under FullWorkArea must NOT skip!)
    CHECK(!ShouldSkipRefitForFullscreenWindow(true, true, false));   // normal WS_CAPTION maximized app behind taskbar
    CHECK(!ShouldSkipRefitForFullscreenWindow(false, false, true));  // non-covering window
    CHECK(!ShouldSkipRefitForFullscreenWindow(true, false, false));  // normal floating window
    CHECK(ShouldSkipRefitForFullscreenWindow(false, true, false));   // borderless fullscreen covering monitor
    CHECK(ShouldSkipRefitForFullscreenWindow(true, true, true));     // fullscreen window above taskbar
    CHECK(ShouldSkipRefitForFullscreenWindow(false, true, true));    // exclusive/borderless fullscreen above taskbar

    // Centered Tray Pill 12% shift + MediaIsland shift-aware safeRightPx
    CHECK(ComputeCenteredPillShiftPx(1920) == 230);
    CHECK(ComputeCenteredPillShiftPx(1280) == 153);
    CHECK(ComputeCenteredPillShiftPx(1920, -5) == 0);
    CHECK(ComputeCenteredPillShiftPx(1920, 50) == 576);
    CHECK(ComputeCenteredPillShiftPx(0) == 0);

    CHECK(ComputeMediaIslandSafeRightPx(1920, 1920, 740, 18, 230) == 932);
    CHECK(ComputeMediaIslandSafeRightPx(1920, 1920, 740, 18, 0) == 1162);
    CHECK(ComputeMediaIslandSafeRightPx(1920, 1920, 0, 18, 230) == 846);
    CHECK(ComputeMediaIslandSafeRightPx(1920, 1920, 0, 18, -10) == 1076);

    // Centered pill above-tray fullscreen suppression checks
    CHECK(!ShouldSuppressCenteredPillForWindowAboveTray(true, false, true, true, true));   // normal WS_CAPTION IsZoomed app
    CHECK(!ShouldSuppressCenteredPillForWindowAboveTray(false, false, false, false, true)); // non-foreground window
    CHECK(!ShouldSuppressCenteredPillForWindowAboveTray(true, true, false, false, true));   // tool/noactivate overlay
    CHECK(!ShouldSuppressCenteredPillForWindowAboveTray(true, false, false, false, false)); // does not cover monitor
    CHECK(ShouldSuppressCenteredPillForWindowAboveTray(true, false, false, false, true));   // borderless fullscreen foreground
    CHECK(ShouldSuppressCenteredPillForWindowAboveTray(true, false, false, true, true));    // borderless zoomed fullscreen
    CHECK(ShouldSuppressCenteredPillForWindowAboveTray(true, false, true, false, true));    // unmaximized caption fullscreen
}

static void TestGameMouseSuppressionAndWarpOscillation()
{
    // Bug #3: ShouldSuppressGameMouseGesture
    CHECK(!ShouldSuppressGameMouseGesture(false, true, true, true, true));
    CHECK(!ShouldSuppressGameMouseGesture(true, false, false, false, false));
    CHECK(ShouldSuppressGameMouseGesture(true, true, false, false, false));
    CHECK(ShouldSuppressGameMouseGesture(true, false, true, false, false));
    CHECK(ShouldSuppressGameMouseGesture(true, false, false, true, false));
    CHECK(ShouldSuppressGameMouseGesture(true, false, false, false, true));

    // Bug #3: IsLikelyCursorWarpOscillation (vector<PointD> and zero-alloc POINT* overloads)
    const std::vector<PointD> minecraftWarps{
        { 960.0, 540.0 },
        { 962.0, 541.0 },
        { 958.0, 539.0 },
        { 961.0, 540.0 }
    };
    CHECK(IsLikelyCursorWarpOscillation(minecraftWarps, 240.0, 12.0, 32.0));

    const POINT warpPts[4] = {
        { 960, 540 },
        { 963, 542 },
        { 957, 538 },
        { 1010, 540 } // 3 of 4 clustered around center (>= 75%)
    };
    CHECK(IsLikelyCursorWarpOscillation(warpPts, 4, 180.0, 12.0, 32.0));

    // Genuine desktop shake has wide alternating reversal endpoints -> must NOT suppress!
    const std::vector<PointD> desktopShake{
        { 760.0, 540.0 },
        { 890.0, 540.0 },
        { 765.0, 545.0 },
        { 885.0, 538.0 }
    };
    CHECK(!IsLikelyCursorWarpOscillation(desktopShake, 420.0, 12.0, 32.0));

    const POINT desktopShakePts[4] = {
        { 760, 540 },
        { 890, 540 },
        { 765, 545 },
        { 885, 538 }
    };
    CHECK(!IsLikelyCursorWarpOscillation(desktopShakePts, 4, 420.0, 12.0, 32.0));

    // Degenerate / guard inputs
    CHECK(!IsLikelyCursorWarpOscillation(std::vector<PointD>{ { 960.0, 540.0 }, { 961.0, 540.0 } }, 100.0, 12.0, 32.0));
    CHECK(!IsLikelyCursorWarpOscillation(minecraftWarps, 12.0, 12.0, 32.0));
    CHECK(!IsLikelyCursorWarpOscillation(minecraftWarps, 240.0, 0.0, 32.0));
    CHECK(!IsLikelyCursorWarpOscillation(static_cast<const POINT*>(nullptr), 4, 240.0, 12.0, 32.0));
}

static void TestStandaloneAndWinRustCompat()
{
    // Process detection helpers
    CHECK(IsExternalShellProcessName(L"topbar.exe"));
    CHECK(IsExternalShellProcessName(L"TOPBAR.EXE"));
    CHECK(IsExternalShellProcessName(L"rs-shell.exe"));
    CHECK(!IsExternalShellProcessName(L"explorer.exe"));
    CHECK(!IsExternalShellProcessName(nullptr));

    CHECK(IsWinRustProtectedProcessName(L"topbar.exe"));
    CHECK(IsWinRustProtectedProcessName(L"rs-shell.exe"));
    CHECK(IsWinRustProtectedProcessName(L"reshell.exe"));
    CHECK(IsWinRustProtectedProcessName(L"rust-explorer.exe"));
    CHECK(!IsWinRustProtectedProcessName(L"notepad.exe"));

    // Winlogon Shell registry value parsing
    CHECK(!IsCustomWinlogonShellValue(nullptr));
    CHECK(!IsCustomWinlogonShellValue(L""));
    CHECK(!IsCustomWinlogonShellValue(L"   "));
    CHECK(!IsCustomWinlogonShellValue(L"explorer.exe"));
    CHECK(!IsCustomWinlogonShellValue(L"\"C:\\Windows\\Explorer.exe\""));
    CHECK(!IsCustomWinlogonShellValue(L"C:\\Windows\\explorer.exe"));
    CHECK(IsCustomWinlogonShellValue(L"rs-shell.exe"));
    CHECK(IsCustomWinlogonShellValue(L"\"C:\\Program Files\\topbar\\rs-shell.exe\""));

    // Runtime mode decision tree
    CHECK(DecideShellRuntimeMode(true, false, false, true, 0, 3) == ShellRuntimeMode::Standalone);
    CHECK(DecideShellRuntimeMode(false, true, false, true, 0, 3) == ShellRuntimeMode::Standalone);
    CHECK(DecideShellRuntimeMode(false, false, true, true, 0, 3) == ShellRuntimeMode::Standalone);
    CHECK(DecideShellRuntimeMode(false, false, false, true, 0, 3) == ShellRuntimeMode::ExplorerInject);
    CHECK(DecideShellRuntimeMode(false, false, false, false, 0, 3) == ShellRuntimeMode::ExplorerInject);
    CHECK(DecideShellRuntimeMode(false, false, false, false, 2, 3) == ShellRuntimeMode::ExplorerInject);
    CHECK(DecideShellRuntimeMode(false, false, false, false, 3, 3) == ShellRuntimeMode::Standalone);

    // MediaIsland fullscreen detection when Shell_TrayWnd is absent/hidden/offscreen (WinRust topbar)
    CHECK(!ShouldMediaIslandHideForFullscreenHelper(false, false, false, true, true, false));
    CHECK(!ShouldMediaIslandHideForFullscreenHelper(false, true, false, true, true, false));
    CHECK(ShouldMediaIslandHideForFullscreenHelper(false, true, false, false, false, false));
    CHECK(ShouldMediaIslandHideForFullscreenHelper(false, true, false, true, true, true));

    // MediaIsland fullscreen detection when stock Shell_TrayWnd is visible on screen
    CHECK(!ShouldMediaIslandHideForFullscreenHelper(true, true, false, false, false, false));
    CHECK(ShouldMediaIslandHideForFullscreenHelper(true, true, true, true, true, false));

    // Live runtime mode switching (e.g. WinRust trial / Express / uninstall while Explorer runs)
    CHECK(ShouldSwitchShellModeLive(false, false, true, true));
    CHECK(!ShouldSwitchShellModeLive(false, false, false, true));
    CHECK(!ShouldSwitchShellModeLive(true, false, true, true));
    CHECK(!ShouldSwitchShellModeLive(true, true, false, true));
    CHECK(ShouldSwitchShellModeLive(true, false, false, true));
    CHECK(!ShouldSwitchShellModeLive(true, false, false, false));

    // External 0xE8 mask key (e.g. WinRust Win+Space / Win+1..9) must chord solo Win modifier
    CHECK(ShouldExternalMaskKeyChordSoloModifier(0xE8ul, 0u, 0x57524E47ull, 0x5752494Eull, true, true));
    CHECK(!ShouldExternalMaskKeyChordSoloModifier(0xE8ul, 0x57524E47ull, 0x57524E47ull, 0x5752494Eull, true, true));
    CHECK(!ShouldExternalMaskKeyChordSoloModifier(0xE8ul, 0x5752494Eull, 0x57524E47ull, 0x5752494Eull, true, true));
    CHECK(!ShouldExternalMaskKeyChordSoloModifier(0xE8ul, 0u, 0x57524E47ull, 0x5752494Eull, false, true));
    CHECK(!ShouldExternalMaskKeyChordSoloModifier(0xE8ul, 0u, 0x57524E47ull, 0x5752494Eull, true, false));
    CHECK(!ShouldExternalMaskKeyChordSoloModifier(VK_SPACE, 0u, 0x57524E47ull, 0x5752494Eull, true, true));

    // De-elevated launch helpers for elevated Standalone WinRingsHost
    CHECK(ShouldAttemptDeElevatedLaunch(true, false));
    CHECK(!ShouldAttemptDeElevatedLaunch(true, true));
    CHECK(!ShouldAttemptDeElevatedLaunch(false, false));
    CHECK(!ShouldAttemptDeElevatedLaunch(false, true));

    CHECK(IsDirectExecutablePath(L"C:\\Program Files\\App\\app.exe"));
    CHECK(IsDirectExecutablePath(L"\"C:\\Tools\\run.EXE\" "));
    CHECK(IsDirectExecutablePath(L"helper.com"));
    CHECK(IsDirectExecutablePath(L"saver.ScR"));
    CHECK(!IsDirectExecutablePath(L"C:\\Users\\A\\app.lnk"));
    CHECK(!IsDirectExecutablePath(L"https://example.com/file.exe/page"));
    CHECK(!IsDirectExecutablePath(L"   "));

    CHECK(BuildDeElevatedCommandLine(L"C:\\Program Files\\App\\app.exe", L"") == L"\"C:\\Program Files\\App\\app.exe\"");
    CHECK(BuildDeElevatedCommandLine(L"C:\\Program Files\\App\\app.exe", L"--flag \"val\"") == L"\"C:\\Program Files\\App\\app.exe\" --flag \"val\"");
    CHECK(BuildDeElevatedCommandLine(L"\"C:\\Program Files\\App\\app.exe\"", L"--flag") == L"\"C:\\Program Files\\App\\app.exe\" --flag");
}

static void TestMouseSafetyIsolation()
{
    // 1. Click-through (WS_EX_TRANSPARENT) invariant:
    // Closed -> always click-through
    CHECK(ShouldOverlayBeClickThrough(false, false, false, false, false));
    CHECK(ShouldOverlayBeClickThrough(false, true, true, true, true));
    // Hold-trigger mode (not locked open) -> click-through unless dragging/context menu
    CHECK(ShouldOverlayBeClickThrough(true, false, true, false, false));
    CHECK(ShouldOverlayBeClickThrough(true, false, false, false, false));
    // Locked-open mode -> click-through whenever mouse is NOT on the ring!
    CHECK(ShouldOverlayBeClickThrough(true, true, false, false, false));
    // Locked-open mode + mouse directly ON the ring -> interactive!
    CHECK(!ShouldOverlayBeClickThrough(true, true, true, false, false));
    // Active drag/reorder or context menu -> interactive
    CHECK(!ShouldOverlayBeClickThrough(true, true, false, true, false));
    CHECK(!ShouldOverlayBeClickThrough(true, true, false, false, true));

    // 2. Strict ring surface hit-testing: full ring disk (deadzone + highlighted inner wedges + annulus)
    // is ON the ring, while empty space outside outerR (and in the ring-to-arc gap) is NOT on the ring!
    const IconArcLayout arc = ComputeIconArcLayout(380.0, 380.0, -kPi * 0.5, 149.0, 6, 40.0, 12.0, 4.01426, false);
    const std::vector<RectD> noCards;
    const RectD emptyRect{};
    const RectD pillRect{ 340.0, 366.0, 80.0, 28.0 };

    // Inside ring disk (r = 0, r = 12 deadzone, r = 40 inner highlighted sector wedge) -> ON ring!
    CHECK(IsPointStrictlyOnRingSurface(0.0, 0.0, 380.0, 380.0, 149.0, 64.0, false, false, emptyRect, false, emptyRect, false, arc, noCards));
    CHECK(IsPointStrictlyOnRingSurface(12.0, 0.0, 380.0, 380.0, 149.0, 64.0, false, false, emptyRect, false, emptyRect, false, arc, noCards));
    CHECK(IsPointStrictlyOnRingSurface(40.0, 0.0, 380.0, 380.0, 149.0, 64.0, false, false, emptyRect, false, emptyRect, false, arc, noCards));
    // Inside ring disk when visible pill is present -> ON ring everywhere inside outerRadius + 2!
    CHECK(IsPointStrictlyOnRingSurface(0.0, 0.0, 380.0, 380.0, 149.0, 64.0, false, true, pillRect, false, emptyRect, false, arc, noCards));
    CHECK(IsPointStrictlyOnRingSurface(0.0, 40.0, 380.0, 380.0, 149.0, 64.0, false, true, pillRect, false, emptyRect, false, arc, noCards));
    // Directly on ring annulus (r = 115 in [64, 149]) -> ON ring!
    CHECK(IsPointStrictlyOnRingSurface(115.0, 0.0, 380.0, 380.0, 149.0, 64.0, false, false, emptyRect, false, emptyRect, false, arc, noCards));
    // Outside ring (r = 155 > outerR + 2 = 151) with no arc -> NOT on ring!
    CHECK(!IsPointStrictlyOnRingSurface(155.0, 0.0, 380.0, 380.0, 149.0, 64.0, false, false, emptyRect, false, emptyRect, false, arc, noCards));
    // In the 10 DIP parallel gap between main ring (149) and arc inner edge (159) -> NOT on ring!
    CHECK(!IsPointStrictlyOnRingSurface(0.0, -154.0, 380.0, 380.0, 149.0, 64.0, false, false, emptyRect, false, emptyRect, true, arc, noCards));
    // Directly on the curved arc track (r = 187, angle = -pi/2) -> ON ring!
    CHECK(IsPointStrictlyOnRingSurface(0.0, -187.0, 380.0, 380.0, 149.0, 64.0, false, false, emptyRect, false, emptyRect, true, arc, noCards));
    // During OLE file drag from Explorer -> center hole accepts drop to pin!
    CHECK(IsPointStrictlyOnRingSurface(0.0, 0.0, 380.0, 380.0, 149.0, 64.0, true, false, emptyRect, false, emptyRect, false, arc, noCards));

    // 3. Auto-release capture invariant
    CHECK(!ShouldAutoReleaseOverlayCapture(false, false, false, false));
    CHECK(!ShouldAutoReleaseOverlayCapture(true, true, true, true));
    CHECK(ShouldAutoReleaseOverlayCapture(true, false, true, true)); // LButton released & no queued UP -> must release capture
    CHECK(!ShouldAutoReleaseOverlayCapture(true, false, true, true, true)); // WM_LBUTTONUP queued -> do NOT race/cancel click!
    CHECK(ShouldAutoReleaseOverlayCapture(true, true, false, true)); // Ring closed -> must release capture
    CHECK(ShouldAutoReleaseOverlayCapture(true, true, true, false)); // Not locked open -> must release capture

    // 3b. WM_LBUTTONUP capture-release ordering: state MUST be snapshotted/cleared before ReleaseCapture()
    const OverlayPressReleaseResult clickOk = SimulateOverlayLeftButtonUpOrder(true, false, true);
    CHECK(clickOk.commitPress && !clickOk.commitReorder && !clickOk.cancelledByCaptureChanged);
    const OverlayPressReleaseResult clickBroken = SimulateOverlayLeftButtonUpOrder(true, false, false);
    CHECK(!clickBroken.commitPress && clickBroken.cancelledByCaptureChanged);
    const OverlayPressReleaseResult reorderOk = SimulateOverlayLeftButtonUpOrder(true, true, true);
    CHECK(reorderOk.commitReorder && !reorderOk.commitPress && !reorderOk.cancelledByCaptureChanged);
    const OverlayPressReleaseResult reorderBroken = SimulateOverlayLeftButtonUpOrder(true, true, false);
    CHECK(!reorderBroken.commitReorder && reorderBroken.cancelledByCaptureChanged);

    // Center deadzone vs inner highlighted wedge vs outside ring
    CHECK(IsPointStrictlyOnRingSurface(0.0, 0.0, 380.0, 380.0, 149.0, 64.0, false, false, emptyRect, false, emptyRect, false, arc, noCards, 18.0));
    CHECK(IsPointStrictlyOnRingSurface(12.0, 0.0, 380.0, 380.0, 149.0, 64.0, false, false, emptyRect, false, emptyRect, false, arc, noCards, 18.0));
    CHECK(IsPointStrictlyOnRingSurface(40.0, 0.0, 380.0, 380.0, 149.0, 64.0, false, false, emptyRect, false, emptyRect, false, arc, noCards, 18.0));
    CHECK(IsRingSlotPressWithinOuterRadius(40.0, 18.0, 149.6));
    CHECK(!IsRingSlotPressWithinOuterRadius(12.0, 18.0, 149.6));
    CHECK(!IsRingSlotPressWithinOuterRadius(155.0, 18.0, 149.6));

    // 4. Right+Left chord WH_MOUSE_LL safety: never swallow LButton if hardware RButton is not down!
    CHECK(CanSwallowLeftDownForRightLeftChord(true, true, true, false));
    CHECK(!CanSwallowLeftDownForRightLeftChord(true, true, false, false));  // stuck m_rightButtonDown healed!
    CHECK(!CanSwallowLeftDownForRightLeftChord(true, false, true, false));
    CHECK(!CanSwallowLeftDownForRightLeftChord(false, true, true, false));
    CHECK(!CanSwallowLeftDownForRightLeftChord(true, true, true, true));
    CHECK(CanSwallowLeftUpForRightLeftChord(true));
    CHECK(!CanSwallowLeftUpForRightLeftChord(false)); // never swallow unrelated WM_LBUTTONUP!
}

static void TestIconScaleMath()
{
    // 1. Physical pixel snapping at 100%, 125%, 150%, 200% DPI prevents sub-pixel blur
    const float dpis[] = { 1.0f, 1.25f, 1.5f, 2.0f };
    for (float dpi : dpis)
    {
        const IconRectF snapped = ComputeCrispIconDestRectDip(479.593f, 281.371f, 36.432f, dpi, true);
        const float leftPx = snapped.left * dpi;
        const float topPx = snapped.top * dpi;
        const float rightPx = snapped.right * dpi;
        const float botPx = snapped.bottom * dpi;
        CHECK(std::abs(leftPx - std::round(leftPx)) < 1e-3f);
        CHECK(std::abs(topPx - std::round(topPx)) < 1e-3f);
        CHECK(std::abs(rightPx - std::round(rightPx)) < 1e-3f);
        CHECK(std::abs(botPx - std::round(botPx)) < 1e-3f);
        CHECK(std::abs((rightPx - leftPx) - (botPx - topPx)) < 1e-3f);
    }

    // Smooth un-snapped rect during hover zoom animation preserves exact fractional center
    const IconRectF smooth = ComputeCrispIconDestRectDip(100.3f, 200.7f, 40.5f, 1.0f, false);
    CHECK(std::abs((smooth.left + smooth.right) * 0.5f - 100.3f) < 1e-4f);
    CHECK(std::abs((smooth.right - smooth.left) - 40.5f) < 1e-4f);

    // 2. Classic Windows SHIL_JUMBO top-left 32x32 unscaled icon detection inside 256x256 canvas
    std::vector<uint8_t> jumbo(256u * 256u * 4u, 0u);
    for (int y = 2; y < 30; ++y)
    {
        for (int x = 2; x < 30; ++x)
            jumbo[(static_cast<size_t>(y) * 256u + static_cast<size_t>(x)) * 4u + 3u] = 255u;
    }
    const IconCropBox cropTopLeft = DetectTopLeftPaddedIconCrop(jumbo.data(), 256, 256, 256 * 4);
    CHECK(cropTopLeft.needsCrop);
    CHECK(cropTopLeft.x == 0 && cropTopLeft.y == 0 && cropTopLeft.width == 32 && cropTopLeft.height == 32);

    // Centered full-size icon inside 128x128 must NOT be cropped
    std::vector<uint8_t> fullIcon(128u * 128u * 4u, 0u);
    for (int y = 12; y < 116; ++y)
    {
        for (int x = 12; x < 116; ++x)
            fullIcon[(static_cast<size_t>(y) * 128u + static_cast<size_t>(x)) * 4u + 3u] = 255u;
    }
    const IconCropBox cropFull = DetectTopLeftPaddedIconCrop(fullIcon.data(), 128, 128, 128 * 4);
    CHECK(!cropFull.needsCrop);

    // Centered small icon (not top-left) must NOT be cropped
    std::vector<uint8_t> centeredSmall(128u * 128u * 4u, 0u);
    for (int y = 48; y < 80; ++y)
    {
        for (int x = 48; x < 80; ++x)
            centeredSmall[(static_cast<size_t>(y) * 128u + static_cast<size_t>(x)) * 4u + 3u] = 255u;
    }
    CHECK(!DetectTopLeftPaddedIconCrop(centeredSmall.data(), 128, 128, 128 * 4).needsCrop);

    // Framed legacy icon: 1px opaque outer border + centered 32x32 icon at [48..79]
    std::vector<uint8_t> framedZip(128u * 128u * 4u, 0u);
    for (int i = 0; i < 128; ++i)
    {
        framedZip[(0u * 128u + static_cast<size_t>(i)) * 4u + 3u] = 255u;
        framedZip[(127u * 128u + static_cast<size_t>(i)) * 4u + 3u] = 255u;
        framedZip[(static_cast<size_t>(i) * 128u + 0u) * 4u + 3u] = 255u;
        framedZip[(static_cast<size_t>(i) * 128u + 127u) * 4u + 3u] = 255u;
    }
    for (int y = 48; y < 80; ++y)
    {
        for (int x = 48; x < 80; ++x)
            framedZip[(static_cast<size_t>(y) * 128u + static_cast<size_t>(x)) * 4u + 3u] = 255u;
    }
    const IconCropBox cropFramed = DetectFramedCenteredIconCrop(framedZip.data(), 128, 128, 128 * 4);
    CHECK(cropFramed.needsCrop);
    CHECK(cropFramed.x == 46 && cropFramed.y == 46 && cropFramed.width == 36 && cropFramed.height == 36);
    const IconCropBox cropWrapper = DetectPaddedOrFramedIconCrop(framedZip.data(), 128, 128, 128 * 4);
    CHECK(cropWrapper.needsCrop && cropWrapper.x == 46 && cropWrapper.width == 36);

    // Full-bleed icon [8..119] must NOT be cropped by DetectFramedCenteredIconCrop
    std::vector<uint8_t> bleedIcon(128u * 128u * 4u, 0u);
    for (int y = 8; y < 120; ++y)
    {
        for (int x = 8; x < 120; ++x)
            bleedIcon[(static_cast<size_t>(y) * 128u + static_cast<size_t>(x)) * 4u + 3u] = 255u;
    }
    CHECK(!DetectFramedCenteredIconCrop(bleedIcon.data(), 128, 128, 128 * 4).needsCrop);

    // 3. Resolution preference: native 128px shell icon beats blurry 32px WM_GETICON
    CHECK(ShouldPreferShellIconOverWindowIcon(false, 128, 32));
    CHECK(ShouldPreferShellIconOverWindowIcon(false, 256, 32));
    CHECK(!ShouldPreferShellIconOverWindowIcon(false, 32, 64));
    CHECK(!ShouldPreferShellIconOverWindowIcon(true, 128, 32)); // generic host keeps custom window icon
    CHECK(IsGenericWindowHostExe(L"javaw.exe"));
    CHECK(IsGenericWindowHostExe(L"ApplicationFrameHost.exe"));
    CHECK(!IsGenericWindowHostExe(L"chrome.exe"));
    CHECK(!IsGenericWindowHostExe(L"Antigravity.exe"));

    // 4. Multi-frame .ico selection picks highest resolution (and higher-bpp tie-breaker)
    const std::vector<std::pair<uint32_t, uint32_t>> icoFrames = {
        { 16, 16 }, { 32, 32 }, { 48, 48 }, { 256, 256 }, { 64, 64 }
    };
    CHECK(SelectBestIconFrameIndex(icoFrames) == 3u);
    const std::vector<std::pair<uint32_t, uint32_t>> tieFrames = {
        { 48, 48 }, { 48, 48 }
    };
    CHECK(SelectBestIconFrameIndex(tieFrames) == 1u);
}

static void TestPipLayoutAndDragRegionMath()
{
    // 1. Source size validation rejects 0x0 and tiny classic minimized-bar stubs
    CHECK(!IsUsableDwmThumbSourceSize(0, 0));
    CHECK(!IsUsableDwmThumbSourceSize(32, 24));
    CHECK(IsUsableDwmThumbSourceSize(1920, 1080));
    CHECK(IsUsableDwmThumbSourceSize(400, 300));

    // 2. Exact aspect-ratio preserving thumbnail fit inside viewport
    const PipPixelRect fit16x9 = ComputePipThumbFitRectPx(180, 100, 1920, 1080);
    CHECK(fit16x9.left >= 0 && fit16x9.top >= 0 && fit16x9.right <= 180 && fit16x9.bottom <= 100);
    const double aspect = static_cast<double>(fit16x9.right - fit16x9.left) /
        static_cast<double>(fit16x9.bottom - fit16x9.top);
    CHECK(std::abs(aspect - (16.0 / 9.0)) < 0.05);

    // 3. PIP card anatomy: close button at top-right never overlaps title or preview viewport!
    const RectD card{ 100.0, 200.0, 192.0, 128.0 };
    const PipCardAnatomy a = ComputePipCardAnatomy(card, false);
    CHECK(a.closeBtnRect.Right() <= card.Right());
    CHECK(a.closeBtnRect.top >= card.top);
    CHECK(a.closeBtnRect.left >= a.titleRect.Right());
    CHECK(a.thumbViewportRect.top >= a.headerRect.Bottom()); // thumbnail never covers header or X button!
    CHECK(HitTestPipCloseButton({ a.closeBtnRect.left + 9.0, a.closeBtnRect.top + 9.0 }, card, false));
    CHECK(!HitTestPipCloseButton({ card.left + 40.0, card.top + 80.0 }, card, false));

    // Title-column anatomy also has non-overlapping right-side X close button
    const RectD row{ 100.0, 200.0, 180.0, 32.0 };
    const PipCardAnatomy ra = ComputePipCardAnatomy(row, true);
    CHECK(ra.closeBtnRect.left >= ra.titleRect.Right());
    CHECK(HitTestPipCloseButton({ ra.closeBtnRect.left + 9.0, ra.closeBtnRect.top + 9.0 }, row, true));

    // 4. Work-area clamping prevents bottom-of-screen clipping (Image 2 bug!)
    const RectD bottomClippedWork{ 0.0, 0.0, 760.0, 560.0 }; // bottom edge only 180 DIP below center 380!
    const auto clampedBottom = ComputePipPreviewCardRects(
        380.0, 380.0, 760.0, kPi * 0.5, 149.0, 1.0, 1, bottomClippedWork);
    CHECK(clampedBottom.size() == 1);
    CHECK(clampedBottom[0].Bottom() <= bottomClippedWork.Bottom() - 7.5);
    CHECK(clampedBottom[0].top >= 7.5);
    // Must not overlap main ring center disk!
    CHECK(!RectIntersectsCircle(clampedBottom[0], { 380.0, 380.0 }, 149.0));

    // Multi-window curved arc (2..6 windows): hugs the 14 DIP ring clearance curve with zero card-to-card
    // overlap, zero ring collision, exact symmetry around the radial line, and curves down around the ring!
    const RectD fullWork{ 0.0, 0.0, 760.0, 760.0 };
    for (int n = 2; n <= 6; ++n)
    {
        const auto curved = ComputePipPreviewCardRects(
            380.0, 380.0, 760.0, -kPi * 0.5, 149.0, 1.0, n, fullWork);
        CHECK(static_cast<int>(curved.size()) == n);

        for (int i = 0; i < n; ++i)
        {
            const RectD& r = curved[static_cast<size_t>(i)];
            CHECK(r.left >= 7.5 && r.top >= 7.5 && r.Right() <= 752.5 && r.Bottom() <= 752.5);
            // Every card clears the ring by ~14 DIP (never overlapping the ring like the old 4-card 2-row grid!)
            const double qx = std::clamp(380.0, r.left, r.Right());
            const double qy = std::clamp(380.0, r.top, r.Bottom());
            const double clearance = std::hypot(qx - 380.0, qy - 380.0);
            CHECK(clearance >= 161.0 && clearance <= 166.0);

            // Pairwise non-overlap with >= 8 DIP gap (allowing 1 DIP rounding)
            for (int j = i + 1; j < n; ++j)
            {
                const RectD& o = curved[static_cast<size_t>(j)];
                const bool separated =
                    (r.Right() + 8.0 <= o.left) || (o.Right() + 8.0 <= r.left) ||
                    (r.Bottom() + 8.0 <= o.top) || (o.Bottom() + 8.0 <= r.top);
                CHECK(separated);
            }
        }

        // Exact symmetry around the -90 deg radial line (center X = 380):
        // mirror pairs (i, n-1-i) have symmetric X offsets and matching Y!
        for (int i = 0; i < n / 2; ++i)
        {
            const RectD& leftCard = curved[static_cast<size_t>(i)];
            const RectD& rightCard = curved[static_cast<size_t>(n - 1 - i)];
            const double acx = leftCard.left + leftCard.width * 0.5;
            const double bcx = rightCard.left + rightCard.width * 0.5;
            CHECK(std::abs((acx + bcx) * 0.5 - 380.0) <= 1.5);
            CHECK(std::abs(leftCard.top - rightCard.top) <= 1.5);
        }
        // For 3+ windows at 12 o'clock, outer wings MUST curve downward (lower Y than top center)!
        if (n >= 3)
        {
            const double midY = curved[static_cast<size_t>(n / 2)].top;
            CHECK(curved[0].top > midY + 12.0);
            CHECK(curved[static_cast<size_t>(n - 1)].top > midY + 12.0);
        }
    }

    // Also verify 4 windows at diagonal and cardinal angles stay cleanly on the curve without ring overlap
    const double multiAnglesDeg[] = { -130.0, -90.0, 0.0, 70.0, 180.0 };
    for (double deg : multiAnglesDeg)
    {
        const auto four = ComputePipPreviewCardRects(
            380.0, 380.0, 760.0, deg * kPi / 180.0, 149.0, 1.0, 4, fullWork);
        CHECK(four.size() == 4);
        for (const auto& r : four)
        {
            CHECK(r.left >= 7.5 && r.top >= 7.5 && r.Right() <= 752.5 && r.Bottom() <= 752.5);
            CHECK(!RectIntersectsCircle(r, { 380.0, 380.0 }, 149.0));
        }
    }

    // 5. Exact radial center-line alignment: Ring Center -> Icon -> PIP Center lies on the exact same line
    //    across cardinals AND diagonals (e.g. PowerShell 10:30 = -130 deg, Antigravity 5:30 = +70 deg)!
    const double testAnglesDeg[] = { -130.0, -90.0, -45.0, 0.0, 35.0, 70.0, 90.0, 145.0, 180.0 };
    for (double deg : testAnglesDeg)
    {
        const double rad = deg * kPi / 180.0;
        const auto single = ComputePipPreviewCardRects(380.0, 380.0, 760.0, rad, 149.0, 1.0, 1, fullWork);
        CHECK(single.size() == 1);
        const double pcx = single[0].left + single[0].width * 0.5;
        const double pcy = single[0].top + single[0].height * 0.5;
        // Perpendicular distance from PIP center to the ray (cos(rad), sin(rad)) must be <= 1.0 DIP (rounding only)
        const double perpErr = std::abs((pcx - 380.0) * (-std::sin(rad)) + (pcy - 380.0) * std::cos(rad));
        CHECK(perpErr <= 1.0);
        // Closest point on card to ring center must clear 149 + 14 = 163 DIP (within rounding)
        const double qx = std::clamp(380.0, single[0].left, single[0].Right());
        const double qy = std::clamp(380.0, single[0].top, single[0].Bottom());
        const double clearance = std::hypot(qx - 380.0, qy - 380.0);
        CHECK(clearance >= 162.0 && clearance <= 165.0);
    }

    // 6. Drag-reorder region covers solid disk so dragged icon is never sliced in half (Image 3 bug!)
    CHECK(!ShouldOverlayHitRegionCoverDragDisk(false, false));
    CHECK(ShouldOverlayHitRegionCoverDragDisk(true, false));
    CHECK(ShouldOverlayHitRegionCoverDragDisk(false, true));

    // 7. True 1:1 PIP preview dimensions & slider mapping (General tab PIP size preview)
    const PipCardSizeDip szMin = ComputeSinglePipCardSizeDip(0.70);
    const PipCardSizeDip szDef = ComputeSinglePipCardSizeDip(1.00);
    const PipCardSizeDip szMax = ComputeSinglePipCardSizeDip(1.50);
    CHECK(szMin.width == 134.0 && szMin.height == 90.0);
    CHECK(szDef.width == 192.0 && szDef.height == 128.0);
    CHECK(szMax.width == 288.0 && szMax.height == 192.0);
    // Even at 150% max, true 1:1 DIP size fits comfortably inside the 318x346 General tab preview stage
    CHECK(szMax.width <= 318.0 && szMax.height <= 346.0);
    CHECK(std::abs(ThumbnailScaleToSliderFraction(0.70) - 0.0) < 1e-6);
    CHECK(std::abs(ThumbnailScaleToSliderFraction(1.00) - 0.375) < 1e-6);
    CHECK(std::abs(ThumbnailScaleToSliderFraction(1.50) - 1.0) < 1e-6);
    CHECK(std::abs(SliderFractionToThumbnailScale(0.0) - 0.70) < 1e-6);
    CHECK(std::abs(SliderFractionToThumbnailScale(0.375) - 1.00) < 1e-6);
    CHECK(std::abs(SliderFractionToThumbnailScale(1.0) - 1.50) < 1e-6);

    // 8. Gestures delta IPC & JSON round-trip preserve thumbnailScale + pipHoverZoomEnabled + pipHoverZoomScale
    SwitcherConfig srcCfg = SwitcherConfig::CreateDefault();
    srcCfg.gestureTapOpenClose = false;
    srcCfg.gestureHoldReleaseSwitch = true;
    srcCfg.doubleTapLastApp = true;
    srcCfg.pointerFollow = false;
    srcCfg.thumbnailScale = 1.50;
    srcCfg.pipHoverZoomEnabled = true;
    srcCfg.pipHoverZoomScale = 1.35;
    const WinRingsDeltaPacket gestPkt = MakeGesturesDelta(srcCfg);
    SwitcherConfig dstCfg = SwitcherConfig::CreateDefault();
    dstCfg.pipHoverZoomEnabled = false;
    dstCfg.pipHoverZoomScale = 1.10;
    CHECK(ApplyDeltaToConfig(dstCfg, gestPkt));
    CHECK(dstCfg.gestureTapOpenClose == false);
    CHECK(dstCfg.gestureHoldReleaseSwitch == true);
    CHECK(dstCfg.doubleTapLastApp == true);
    CHECK(dstCfg.pointerFollow == false);
    CHECK(std::abs(dstCfg.thumbnailScale - 1.50) < 1e-6);
    CHECK(dstCfg.pipHoverZoomEnabled == true);
    CHECK(std::abs(dstCfg.pipHoverZoomScale - 1.35) < 1e-6);

    SwitcherConfig jsonParsed;
    CHECK(SwitcherConfig::ParseJsonUtf8(srcCfg.ToJsonUtf8(), jsonParsed));
    CHECK(jsonParsed.pipHoverZoomEnabled == true);
    CHECK(std::abs(jsonParsed.pipHoverZoomScale - 1.35) < 1e-6);

    // 9. Exact 1:1 scaling bug fix: at 150% on the 1080 DIP overlay canvas, a single PIP card
    //    must be EXACTLY 288x192 DIP at ALL angles (never crushed to 210x140!).
    const RectD bigWork{ 0.0, 0.0, 1080.0, 1080.0 };
    const double check150Angles[] = { -90.0, 0.0, 90.0, 180.0, -45.0, 135.0 };
    for (double deg : check150Angles)
    {
        const auto single150 = ComputePipPreviewCardRects(
            540.0, 540.0, 1080.0, deg * kPi / 180.0, 149.0, 1.50, 1, bigWork);
        CHECK(single150.size() == 1);
        CHECK(std::abs(single150[0].width - 288.0) <= 0.5);
        CHECK(std::abs(single150[0].height - 192.0) <= 0.5);
    }

    // 10. Hover-zoom slider mapping & outward expansion math
    CHECK(std::abs(PipHoverZoomScaleToSliderFraction(1.05) - 0.0) < 1e-6);
    CHECK(std::abs(PipHoverZoomScaleToSliderFraction(1.50) - 1.0) < 1e-6);
    CHECK(std::abs(SliderFractionToPipHoverZoomScale(0.0) - 1.05) < 1e-6);
    CHECK(std::abs(SliderFractionToPipHoverZoomScale(1.0) - 1.50) < 1e-6);
    CHECK(std::abs(ResolveTargetPipHoverScale(false, 1.40) - 1.0) < 1e-6);
    CHECK(std::abs(ResolveTargetPipHoverScale(true, 1.30) - 1.30) < 1e-6);

    // Single hovered PIP expands radially outward: bottom stays clear of ring, never clips canvas!
    const auto baseSingle = ComputePipPreviewCardRects(540.0, 540.0, 1080.0, -kPi * 0.5, 149.0, 1.25, 1, bigWork);
    CHECK(baseSingle.size() == 1);
    const auto zoomSingle = ComputeExpandedPipCardRects(
        baseSingle, { 1.30 }, 0, 540.0, 540.0, 1080.0, 149.0, bigWork);
    CHECK(zoomSingle.size() == 1);
    CHECK(zoomSingle[0].width > baseSingle[0].width + 50.0);
    CHECK(zoomSingle[0].height > baseSingle[0].height + 35.0);
    CHECK(std::abs(zoomSingle[0].Bottom() - baseSingle[0].Bottom()) <= 1.5); // bottom anchored at 14 DIP ring clearance!
    CHECK(!RectIntersectsCircle(zoomSingle[0], { 540.0, 540.0 }, 149.0));
    CHECK(zoomSingle[0].top >= 7.5 && zoomSingle[0].left >= 7.5 && zoomSingle[0].Right() <= 1072.5);

    // Multi-window PIP: hovering middle card enlarges it and glides neighbors aside with zero overlap!
    const auto baseThree = ComputePipPreviewCardRects(540.0, 540.0, 1080.0, -kPi * 0.5, 149.0, 1.0, 3, bigWork);
    CHECK(baseThree.size() == 3);
    const auto zoomThree = ComputeExpandedPipCardRects(
        baseThree, { 1.0, 1.30, 1.0 }, 1, 540.0, 540.0, 1080.0, 149.0, bigWork);
    CHECK(zoomThree.size() == 3);
    CHECK(zoomThree[1].width > baseThree[1].width + 35.0);
    for (size_t i = 0; i < zoomThree.size(); ++i)
    {
        CHECK(!RectIntersectsCircle(zoomThree[i], { 540.0, 540.0 }, 149.0));
        for (size_t j = i + 1; j < zoomThree.size(); ++j)
        {
            const bool sep =
                (zoomThree[i].Right() + 4.0 <= zoomThree[j].left) ||
                (zoomThree[j].Right() + 4.0 <= zoomThree[i].left) ||
                (zoomThree[i].Bottom() + 4.0 <= zoomThree[j].top) ||
                (zoomThree[j].Bottom() + 4.0 <= zoomThree[i].top);
            CHECK(sep);
        }
    }
}

static void TestSetupPlanMath()
{
    // 1. Standard per-user install path & legacy v1 root resolution
    CHECK(ResolveDefaultInstallDir(L"C:\\Users\\Test\\AppData\\Local\\") == L"C:\\Users\\Test\\AppData\\Local\\Programs\\WinRings");
    CHECK(ResolveLegacyInstallRoot(L"C:\\Users\\Test\\AppData\\Local") == L"C:\\Users\\Test\\AppData\\Local\\WinRings");

    // 2. Path safety guards prevent destructive install/uninstall targets
    CHECK(IsSafeInstallDirPath(L"C:\\Users\\Test\\AppData\\Local\\Programs\\WinRings"));
    CHECK(IsSafeInstallDirPath(L"D:\\Apps\\WinRings"));
    CHECK(!IsSafeInstallDirPath(L""));
    CHECK(!IsSafeInstallDirPath(L"WinRings"));
    CHECK(!IsSafeInstallDirPath(L"C:\\"));
    CHECK(!IsSafeInstallDirPath(L"C:\\Windows"));
    CHECK(!IsSafeInstallDirPath(L"C:\\Program Files"));
    CHECK(!IsSafeInstallDirPath(L"C:\\Users"));
    CHECK(!IsSafeInstallDirPath(L"C:\\Users\\Test\\..\\Windows"));

    // 3. Self-inside-directory check for clean temp-runner uninstall
    CHECK(IsPathInsideDirectory(
        L"C:\\Users\\Test\\AppData\\Local\\Programs\\WinRings\\WinRingsSetup.exe",
        L"C:\\Users\\Test\\AppData\\Local\\Programs\\WinRings"));
    CHECK(!IsPathInsideDirectory(
        L"C:\\Temp\\WinRingsSetup.exe",
        L"C:\\Users\\Test\\AppData\\Local\\Programs\\WinRings"));
    CHECK(PathsEqualCaseInsensitive(L"c:/Apps/WinRings/", L"C:\\Apps\\WinRings"));

    // 4. CLI parsing
    const wchar_t* argv1[] = {
        L"WinRingsSetup.exe", L"--install", L"--silent", L"--no-launch",
        L"--desktop-shortcut", L"--restart-explorer", L"--dir=D:/Tools/WinRings/"
    };
    const SetupCliOptions o1 = ParseSetupCli(7, argv1);
    CHECK(o1.install && o1.silent && o1.noLaunch && o1.desktopShortcut && o1.restartExplorer);
    CHECK(!o1.uninstall && !o1.removeData);
    CHECK(o1.customDir == L"D:\\Tools\\WinRings");

    const wchar_t* argv2[] = {
        L"WinRingsSetup.exe", L"--uninstall-worker", L"--remove-data", L"--target", L"C:\\Apps\\WinRings"
    };
    const SetupCliOptions o2 = ParseSetupCli(5, argv2);
    CHECK(o2.uninstallWorker && o2.removeData);
    CHECK(o2.workerTargetDir == L"C:\\Apps\\WinRings");

    // 5. Mode resolution & metadata formatting
    CHECK(ResolveInitialSetupMode(false, false) == SetupMode::Install);
    CHECK(ResolveInitialSetupMode(false, true) == SetupMode::UpdateRepair);
    CHECK(ResolveInitialSetupMode(true, true) == SetupMode::Uninstall);
    CHECK(FormatInstallDateYyyymmdd(2026, 12, 2) == L"20261202");
    CHECK(ComputeEstimatedSizeKb(1536000) == 1500u);

    // 6. Native Windows LZMS compression/decompression round-trip
    std::vector<BYTE> sample(32768u);
    for (size_t i = 0; i < sample.size(); ++i)
        sample[i] = static_cast<BYTE>((i % 64u) ^ ((i / 256u) & 0xFFu));
    std::vector<BYTE> packed;
    std::vector<BYTE> unpacked;
    CHECK(CompressLzmsBuffer(sample.data(), sample.size(), packed));
    CHECK(!packed.empty() && packed.size() < sample.size());
    CHECK(DecompressLzmsBuffer(packed.data(), packed.size(), unpacked));
    CHECK(unpacked == sample);
}

static void TestExternalConfigSyncMerge()
{
    // 1. Clean Settings (dirty == false): adopts ring-side pins AND non-profile disk changes
    SwitcherConfig settingsCfg = SwitcherConfig::CreateDefault();
    settingsCfg.glassLevel = 50;
    SwitcherConfig diskCfg = settingsCfg;
    diskCfg.glassLevel = 65;
    RingProfileConfig* diskDef = diskCfg.FindProfile(L"default");
    CHECK(diskDef != nullptr);
    diskDef->pinnedSlots.push_back(PinnedSlotConfig{
        L"pin-ring-added", SlotKind::App, L"Codex", L"C:\\Apps\\ChatGPT.exe", L"", 8, {}
    });
    diskCfg.PullFromDefaultProfileMirror();

    std::wstring selProf = L"default";
    MergeExternalConfigIntoSettings(settingsCfg, diskCfg, false, &selProf);
    CHECK(settingsCfg.glassLevel == 65);
    CHECK(selProf == L"default");
    const RingProfileConfig* mergedDef = settingsCfg.FindProfile(L"default");
    CHECK(mergedDef != nullptr && mergedDef->pinnedSlots.size() == 4u);
    CHECK(mergedDef->pinnedSlots.back().id == L"pin-ring-added");
    CHECK(settingsCfg.pinnedSlots.size() == 4u);

    // 2. Dirty Settings (pending Look/Gesture/Trigger edits): adopts fresh ring-side pins
    //    WITHOUT clobbering unsaved Settings edits, so CloseWindow() never wipes ring pins!
    SwitcherConfig dirtySettings = SwitcherConfig::CreateDefault();
    dirtySettings.glassLevel = 82;
    dirtySettings.ringRadiusDip = 140.0;
    dirtySettings.thumbnailScale = 1.25;
    dirtySettings.gestureTapOpenClose = false;

    SwitcherConfig freshDisk = SwitcherConfig::CreateDefault();
    RingProfileConfig* freshDef = freshDisk.FindProfile(L"default");
    CHECK(freshDef != nullptr);
    freshDef->pinnedSlots.push_back(PinnedSlotConfig{
        L"pin-new-app", SlotKind::App, L"Notepad", L"C:\\Windows\\notepad.exe", L"", 8, {}
    });
    freshDisk.PullFromDefaultProfileMirror();

    selProf = L"RemovedProfile";
    MergeExternalConfigIntoSettings(dirtySettings, freshDisk, true, &selProf);
    CHECK(selProf == L"default"); // falls back cleanly when selected profile no longer exists
    CHECK(dirtySettings.glassLevel == 82);
    CHECK(std::abs(dirtySettings.ringRadiusDip - 140.0) < 1e-6);
    CHECK(std::abs(dirtySettings.thumbnailScale - 1.25) < 1e-6);
    CHECK(dirtySettings.gestureTapOpenClose == false);
    const RingProfileConfig* dirtyDef = dirtySettings.FindProfile(L"default");
    CHECK(dirtyDef != nullptr && dirtyDef->pinnedSlots.size() == 4u);
    CHECK(dirtyDef->pinnedSlots.back().id == L"pin-new-app");
    CHECK(dirtySettings.pinnedSlots.size() == 4u);

    // 3. Preserves selectedProfileId when that custom profile still exists on disk
    RingProfileConfig customProf;
    customProf.id = L"Work";
    customProf.name = L"Work";
    freshDisk.profiles.push_back(customProf);
    selProf = L"Work";
    MergeExternalConfigIntoSettings(dirtySettings, freshDisk, true, &selProf);
    CHECK(selProf == L"Work");
    CHECK(dirtySettings.FindProfile(L"Work") != nullptr);
}

static void TestMsixAumidPinningAndMatching()
{
    // 1. shell:AppsFolder parsing is case-insensitive and trims cleanly
    CHECK(ExtractShellAppsFolderAumid(L"shell:AppsFolder\\OpenAI.Codex_2p2nqsd0c76g0!App") ==
        L"OpenAI.Codex_2p2nqsd0c76g0!App");
    CHECK(ExtractShellAppsFolderAumid(L"  SHELL:appsfolder\\Microsoft.ScreenSketch_8wekyb3d8bbwe!App  ") ==
        L"Microsoft.ScreenSketch_8wekyb3d8bbwe!App");
    CHECK(ExtractShellAppsFolderAumid(L"C:\\Windows\\notepad.exe").empty());
    CHECK(IsShellAppsFolderPath(L"shell:AppsFolder\\OpenAI.Codex_2p2nqsd0c76g0!App"));
    CHECK(!IsShellAppsFolderPath(L"shell:AppsFolder\\"));
    CHECK(!CanSlotToggleRunAsAdmin(SlotKind::App, L"shell:AppsFolder\\OpenAI.Codex_2p2nqsd0c76g0!App"));

    // 2. PackageFamilyName extraction from AUMID
    CHECK(ExtractPackageFamilyFromAumid(L"OpenAI.Codex_2p2nqsd0c76g0!App") == L"OpenAI.Codex_2p2nqsd0c76g0");
    CHECK(ExtractPackageFamilyFromAumid(L"NoBangHere").empty());
    CHECK(ExtractPackageFamilyFromAumid(L"MissingAppId!").empty());

    // 3. Legacy versioned WindowsApps path -> version-independent PackageFamilyName
    CHECK(ExtractWindowsAppsPackageFamilyFromPath(
        L"C:\\Program Files\\WindowsApps\\OpenAI.Codex_26.1212.2500.0_x64__2p2nqsd0c76g0\\app\\ChatGPT.exe") ==
        L"OpenAI.Codex_2p2nqsd0c76g0");
    CHECK(ExtractWindowsAppsPackageFamilyFromPath(
        L"C:\\Program Files\\WindowsApps\\Microsoft.ScreenSketch_11.2307.52.0_x64__8wekyb3d8bbwe\\SnippingTool\\SnippingTool.exe") ==
        L"Microsoft.ScreenSketch_8wekyb3d8bbwe");
    CHECK(ExtractWindowsAppsPackageFamilyFromPath(
        L"C:/Program Files/WindowsApps/Contoso.App_1.2.3.4_arm64_neutral_12345abcde678/bin/app.exe") ==
        L"Contoso.App_12345abcde678");
    CHECK(ExtractWindowsAppsPackageFamilyFromPath(L"C:\\Program Files\\Parsec\\parsecd.exe").empty());
    CHECK(ExtractWindowsAppsPackageFamilyFromPath(L"C:\\Program Files\\WindowsApps\\NotAValidPkg\\app.exe").empty());

    // 4. Pinning a running MSIX app chooses version-independent shell:AppsFolder\<AUMID>,
    //    while normal Win32 apps keep their executable path.
    CHECK(PreferredPinTargetForRunningApp(
        L"C:\\Program Files\\WindowsApps\\OpenAI.Codex_26.1212.4238.0_x64__2p2nqsd0c76g0\\app\\ChatGPT.exe",
        L"OpenAI.Codex_2p2nqsd0c76g0!App") ==
        L"shell:AppsFolder\\OpenAI.Codex_2p2nqsd0c76g0!App");
    CHECK(PreferredPinTargetForRunningApp(
        L"C:\\Users\\Administrator\\AppData\\Local\\Programs\\antigravity\\Antigravity.exe",
        L"") ==
        L"C:\\Users\\Administrator\\AppData\\Local\\Programs\\antigravity\\Antigravity.exe");

    // 5. Window matching: both new shell:AppsFolder pins and legacy broken .2500.0 WindowsApps pins
    //    match the updated running .4238.0 MSIX app without merging distinct AppIds!
    CHECK(DoesPinnedMsixMatchRunningAumid(
        L"shell:AppsFolder\\OpenAI.Codex_2p2nqsd0c76g0!App",
        L"OpenAI.Codex_2p2nqsd0c76g0!App",
        L"openai.codex_2p2nqsd0c76g0!app"));
    CHECK(!DoesPinnedMsixMatchRunningAumid(
        L"shell:AppsFolder\\Contoso.Suite_abcde12345678!Word",
        L"Contoso.Suite_abcde12345678!Word",
        L"Contoso.Suite_abcde12345678!Excel"));
    CHECK(DoesPinnedMsixMatchRunningAumid(
        L"C:\\Program Files\\WindowsApps\\OpenAI.Codex_26.1212.2500.0_x64__2p2nqsd0c76g0\\app\\ChatGPT.exe",
        L"",
        L"OpenAI.Codex_2p2nqsd0c76g0!App"));
    CHECK(!DoesPinnedMsixMatchRunningAumid(
        L"C:\\Program Files\\WindowsApps\\OpenAI.Codex_26.1212.2500.0_x64__2p2nqsd0c76g0\\app\\ChatGPT.exe",
        L"",
        L"Microsoft.ScreenSketch_8wekyb3d8bbwe!App"));

    // 6. Pinned WinRingsHost.exe detection & duplicate host launch -> open Settings
    CHECK(IsWinRingsHostExecutablePath(L"C:\\Users\\Administrator\\AppData\\Local\\Programs\\WinRings\\WinRingsHost.exe"));
    CHECK(IsWinRingsHostExecutablePath(L"\"C:/Tools/winringshost.exe\""));
    CHECK(!IsWinRingsHostExecutablePath(L"C:\\Tools\\WinRingsSetup.exe"));
    CHECK(!IsWinRingsHostExecutablePath(L""));
    CHECK(ShouldForwardDuplicateHostLaunchToSettings(true, false));
    CHECK(!ShouldForwardDuplicateHostLaunchToSettings(true, true));   // --no-tray stays silent
    CHECK(!ShouldForwardDuplicateHostLaunchToSettings(false, false));

    // 7. Live preview IPC dedupe skips redundant cross-process SendMessage when anchor & profile are unchanged
    CHECK(ShouldSendLivePreviewUpdate(false, false, POINT{ 100, 200 }, POINT{ 100, 200 }, L"default", L"default"));
    CHECK(!ShouldSendLivePreviewUpdate(true, false, POINT{ 100, 200 }, POINT{ 100, 200 }, L"default", L"DEFAULT"));
    CHECK(ShouldSendLivePreviewUpdate(true, true, POINT{ 100, 200 }, POINT{ 100, 200 }, L"default", L"default"));
    CHECK(ShouldSendLivePreviewUpdate(true, false, POINT{ 100, 200 }, POINT{ 104, 200 }, L"default", L"default"));
    CHECK(ShouldSendLivePreviewUpdate(true, false, POINT{ 100, 200 }, POINT{ 100, 200 }, L"default", L"SMenu"));
}

static void TestWindowVisibilityAndLaunchForeground()
{
    const PixelRect target{ 100, 100, 900, 700 }; // 800x600 = 480,000 px^2

    // 1. IsWindowUnobstructedOnTopLayer
    CHECK(IsWindowUnobstructedOnTopLayer(target, {}));
    CHECK(!IsWindowUnobstructedOnTopLayer(PixelRect{}, {}));
    CHECK(!IsWindowUnobstructedOnTopLayer(target, { PixelRect{ 100, 100, 900, 700 } })); // 100% covered
    CHECK(!IsWindowUnobstructedOnTopLayer(target, { PixelRect{ 500, 100, 1100, 700 } })); // 50% covered
    // Adjacent tiled window with 2px border/shadow overlap (2*600 / 480,000 = 0.25% < 2%)
    CHECK(IsWindowUnobstructedOnTopLayer(target, { PixelRect{ 898, 100, 1600, 700 } }));
    // Small floating window overlapping 200x100 = 20,000 px^2 (4.17% > 2%)
    CHECK(!IsWindowUnobstructedOnTopLayer(target, { PixelRect{ 300, 200, 500, 300 } }));
    // Non-overlapping side-by-side window
    CHECK(IsWindowUnobstructedOnTopLayer(target, { PixelRect{ 920, 100, 1700, 700 } }));

    // 2. ResolveRunningWindowClickAction
    CHECK(ResolveRunningWindowClickAction(false, false, false, true, true) == SlotClickAction::Activate);
    CHECK(ResolveRunningWindowClickAction(true, false, false, true, true) == SlotClickAction::Minimize);
    CHECK(ResolveRunningWindowClickAction(true, true, false, true, true) == SlotClickAction::Activate);
    CHECK(ResolveRunningWindowClickAction(true, false, true, true, true) == SlotClickAction::Activate);
    CHECK(ResolveRunningWindowClickAction(true, false, false, false, true) == SlotClickAction::Activate);
    CHECK(ResolveRunningWindowClickAction(true, false, false, true, false) == SlotClickAction::Activate);

    // 3. ShouldPromoteNewlyCreatedWindowToForeground
    CHECK(ShouldPromoteNewlyCreatedWindowToForeground(1000, 4500, true));
    CHECK(ShouldPromoteNewlyCreatedWindowToForeground(4500, 4500, true));
    CHECK(!ShouldPromoteNewlyCreatedWindowToForeground(4501, 4500, true));
    CHECK(!ShouldPromoteNewlyCreatedWindowToForeground(1000, 0, true));
    CHECK(!ShouldPromoteNewlyCreatedWindowToForeground(1000, 4500, false));

    // 4. Config JSON & Gestures Delta IPC round-trip
    SwitcherConfig cfg = SwitcherConfig::CreateDefault();
    CHECK(cfg.clickActiveAppToMinimize);

    cfg.clickActiveAppToMinimize = false;
    SwitcherConfig parsedFalse;
    CHECK(SwitcherConfig::ParseJsonUtf8(cfg.ToJsonUtf8(true), parsedFalse));
    CHECK(!parsedFalse.clickActiveAppToMinimize);

    const WinRingsDeltaPacket deltaFalse = MakeGesturesDelta(parsedFalse);
    SwitcherConfig ipcDst = SwitcherConfig::CreateDefault();
    CHECK(ApplyDeltaToConfig(ipcDst, deltaFalse));
    CHECK(!ipcDst.clickActiveAppToMinimize);

    ipcDst.clickActiveAppToMinimize = true;
    const WinRingsDeltaPacket deltaTrue = MakeGesturesDelta(ipcDst);
    CHECK(ApplyDeltaToConfig(parsedFalse, deltaTrue));
    CHECK(parsedFalse.clickActiveAppToMinimize);
}

static void TestContextFlyoutRadialPlacement()
{
    const PixelRect safe{ 0, 0, 1920, 1040 };
    constexpr int kMenuW = 240;
    constexpr int kMenuH = 220;
    constexpr int kR = 150;
    constexpr int kPad = 8;
    constexpr int kGap = 10;

    // Top-left icon (10:30, ux < 0) -> strictly left of ring
    const FlyoutOriginPx topLeft = ComputeContextFlyoutOriginPx(
        true, 850, 430, 960, 540, kR, -3.0 * kPi / 4.0, kMenuW, kMenuH, safe, kPad, kGap);
    CHECK(topLeft.x + kMenuW <= 960 - kR - kGap);

    // Right icon (3:00, ux = 1) -> strictly right of ring and vertically centered around 540
    const FlyoutOriginPx right = ComputeContextFlyoutOriginPx(
        true, 1080, 540, 960, 540, kR, 0.0, kMenuW, kMenuH, safe, kPad, kGap);
    CHECK(right.x >= 960 + kR + kGap);
    CHECK(right.y == 540 - kMenuH / 2);

    // Top icon (12:00, uy = -1) -> strictly above ring
    const FlyoutOriginPx top = ComputeContextFlyoutOriginPx(
        true, 960, 420, 960, 540, kR, -kPi * 0.5, kMenuW, kMenuH, safe, kPad, kGap);
    CHECK(top.y + kMenuH <= 540 - kR - kGap);

    // Bottom icon (6:00, uy = +1) -> strictly below ring
    const FlyoutOriginPx bottom = ComputeContextFlyoutOriginPx(
        true, 960, 660, 960, 540, kR, kPi * 0.5, kMenuW, kMenuH, safe, kPad, kGap);
    CHECK(bottom.y >= 540 + kR + kGap);

    // Left edge flip: ring at (180, 540), 9:00 icon flips cleanly to the right side of the ring
    const FlyoutOriginPx flippedRight = ComputeContextFlyoutOriginPx(
        true, 60, 540, 180, 540, kR, kPi, kMenuW, kMenuH, safe, kPad, kGap);
    CHECK(flippedRight.x >= 180 + kR + kGap);

    // Top edge fallback: ring at (960, 180), 12:00 icon falls back cleanly to the right side of the ring
    const FlyoutOriginPx topFallback = ComputeContextFlyoutOriginPx(
        true, 960, 60, 960, 180, kR, -kPi * 0.5, kMenuW, kMenuH, safe, kPad, kGap);
    CHECK(topFallback.x >= 960 + kR + kGap);

    // Center deadzone (avoidRingCircle = false): anchors at cursor with normal edge clamping
    const FlyoutOriginPx center = ComputeContextFlyoutOriginPx(
        false, 960, 540, 960, 540, kR, 0.0, kMenuW, kMenuH, safe, kPad, kGap);
    CHECK(center.x == 960 && center.y == 540);
    const FlyoutOriginPx centerClamped = ComputeContextFlyoutOriginPx(
        false, 1900, 1020, 960, 540, kR, 0.0, kMenuW, kMenuH, safe, kPad, kGap);
    CHECK(centerClamped.x == 1900 - kMenuW && centerClamped.y == 1020 - kMenuH);
}

static void TestOrbitalMenuMath()
{
    const PointD slotCenter{ 300.0, 220.0 };
    const double slotAngle = -kPi * 0.5;

    // 1. Non-overlapping button spacing for 3, 6, and 8 actions
    for (int count : { 3, 6, 8 })
    {
        const OrbitalMenuGeometry g = ComputeOrbitalMenuGeometry(slotCenter, slotAngle, 44.0, count);
        CHECK(g.haloOuterRadiusDip > g.orbitRadiusDip + g.buttonRadiusDip);
        if (count >= 2)
        {
            const PointD b0 = ComputeOrbitalButtonCenter(g, 0, count);
            const PointD b1 = ComputeOrbitalButtonCenter(g, 1, count);
            const double centerDist = std::hypot(b1.x - b0.x, b1.y - b0.y);
            CHECK(centerDist >= g.buttonRadiusDip * 2.0 + 1.0);
        }
    }

    // 2. Angular neighbor shift
    CHECK(std::abs(ComputeOrbitalSlotAngleOffsetRad(0, 0, 10, 1.0)) < 1e-9);
    CHECK(std::abs(ComputeOrbitalSlotAngleOffsetRad(1, 0, 10, 0.0)) < 1e-9);
    CHECK(ComputeOrbitalSlotAngleOffsetRad(1, 0, 10, 1.0) > 0.0);
    CHECK(ComputeOrbitalSlotAngleOffsetRad(9, 0, 10, 1.0) < 0.0);
    CHECK(std::abs(ComputeOrbitalSlotAngleOffsetRad(5, 0, 10, 1.0)) < 1e-9); // opposite side untouched

    // 3. Target icon shrink
    CHECK(std::abs(ComputeOrbitalTargetIconScale(1.20, 0.0) - 1.20) < 1e-9);
    CHECK(std::abs(ComputeOrbitalTargetIconScale(1.20, 1.0) - 0.72) < 1e-9);

    // 4. Hit-testing, proximity hover & comfort bounds
    const OrbitalMenuGeometry g8 = ComputeOrbitalMenuGeometry(slotCenter, slotAngle, 44.0, 8);
    CHECK(IsPointInOrbitalMenuBounds(slotCenter, g8));
    CHECK(HitTestOrbitalMenu(slotCenter, g8, 8) == -2);
    for (int i = 0; i < 8; ++i)
    {
        const PointD bc = ComputeOrbitalButtonCenter(g8, i, 8);
        CHECK(IsPointInOrbitalMenuBounds(bc, g8));
        CHECK(HitTestOrbitalMenu(bc, g8, 8) == i);
    }
    // Just 14 DIP away from center (inside haloInnerRadiusDip=22, outside kOrbitalCenterDeadzoneDip=10) -> highlights action 0!
    const PointD nearCenterDir0{ slotCenter.x + 14.0 * std::cos(slotAngle), slotCenter.y + 14.0 * std::sin(slotAngle) };
    CHECK(HitTestOrbitalMenu(nearCenterDir0, g8, 8) == 0);
    // 12 DIP outside haloOuterRadiusDip -> still within comfort pad and highlights action 0!
    const PointD outerComfortDir0{
        slotCenter.x + (g8.haloOuterRadiusDip + 12.0) * std::cos(slotAngle),
        slotCenter.y + (g8.haloOuterRadiusDip + 12.0) * std::sin(slotAngle)
    };
    CHECK(IsPointInOrbitalMenuBounds(outerComfortDir0, g8));
    CHECK(HitTestOrbitalMenu(outerComfortDir0, g8, 8) == 0);
    const PointD farOutside{ slotCenter.x + g8.haloOuterRadiusDip + kOrbitalHoverOuterPadDip + 10.0, slotCenter.y };
    CHECK(!IsPointInOrbitalMenuBounds(farOutside, g8));
    CHECK(HitTestOrbitalMenu(farOutside, g8, 8) == -1);
    CHECK(g8.haloInnerRadiusDip >= 25.5);
    CHECK(g8.orbitRadiusDip >= g8.haloInnerRadiusDip + g8.buttonRadiusDip + 3.0);
}

int wmain()
{
    TestRadialMath();
    TestDownloadsAndSubmenuHoverTransitions();
    TestSearchScoring();
    TestClockFormat();
    TestCrashGuard();
    TestConfigRoundTrip();
    TestAkramV3ToV6Migration();
    TestPerProfileConfigFiles();
    TestPointerGlideSafety();
    TestThemeMaterialEngine();
    TestTriggerModelAndDeltaIpc();
    TestSlotMatchingAndPreviews();
    TestDragSpringAndReorder();
    TestHiddenPinsSearchAndReorderMapping();
    TestSettingsStageAndPreviewMath();
    TestSnapEdgeClassification();
    TestTopBarClampAndSearchPin();
    TestAdminBridgeDecisionAndPayload();
    TestMaximizedRefitGeometry();
    TestFullWorkAreaAndWakeHelpers();
    TestGameMouseSuppressionAndWarpOscillation();
    TestStandaloneAndWinRustCompat();
    TestMouseSafetyIsolation();
    TestIconScaleMath();
    TestPipLayoutAndDragRegionMath();
    TestSetupPlanMath();
    TestExternalConfigSyncMerge();
    TestMsixAumidPinningAndMatching();
    TestWindowVisibilityAndLaunchForeground();
    TestContextFlyoutRadialPlacement();
    TestOrbitalMenuMath();

    if (g_failures == 0)
    {
        std::printf("WinRingsTests: ALL PASSED\n");
        return 0;
    }
    std::printf("WinRingsTests: %d FAILURE(S)\n", g_failures);
    return 1;
}
