#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

namespace winrings
{
    constexpr int kPreferredIconExtractPx = 128;

    struct IconRectF
    {
        float left = 0.0f;
        float top = 0.0f;
        float right = 0.0f;
        float bottom = 0.0f;
    };

    struct IconCropBox
    {
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
        bool needsCrop = false;
    };

    // Computes a crisp square icon destination rect in DIPs.
    // When snapToPhysicalPixels is true (icon settled at idle or selected scale), aligns both
    // the origin and exact width/height to integer physical pixels at any DPI scale (100%, 125%,
    // 150%, 200%) to prevent sub-pixel bilinear softening.
    inline IconRectF ComputeCrispIconDestRectDip(
        float centerXDip,
        float centerYDip,
        float sizeDip,
        float dpiScale,
        bool snapToPhysicalPixels) noexcept
    {
        const float safeSize = (std::max)(1.0f, sizeDip);
        if (!snapToPhysicalPixels)
        {
            const float half = safeSize * 0.5f;
            return IconRectF{
                centerXDip - half,
                centerYDip - half,
                centerXDip + half,
                centerYDip + half
            };
        }

        const float safeDpi = (std::max)(0.5f, dpiScale);
        const int sizePx = (std::max)(1, static_cast<int>(std::lround(safeSize * safeDpi)));
        const int leftPx = static_cast<int>(std::lround(centerXDip * safeDpi - static_cast<float>(sizePx) * 0.5f));
        const int topPx = static_cast<int>(std::lround(centerYDip * safeDpi - static_cast<float>(sizePx) * 0.5f));
        return IconRectF{
            static_cast<float>(leftPx) / safeDpi,
            static_cast<float>(topPx) / safeDpi,
            static_cast<float>(leftPx + sizePx) / safeDpi,
            static_cast<float>(topPx + sizePx) / safeDpi
        };
    }

    // Detects the classic Windows SHIL_JUMBO / IShellItemImageFactory legacy-icon artifact where
    // a 32x32 or 48x48 icon sits unscaled in the top-left corner of a 128x128 or 256x256 bitmap,
    // returning a tight standard-bucket crop box [0..side, 0..side].
    inline IconCropBox DetectTopLeftPaddedIconCrop(
        const uint8_t* pbgraPixels,
        int width,
        int height,
        int strideBytes) noexcept
    {
        IconCropBox out{ 0, 0, width, height, false };
        if (!pbgraPixels || width < 64 || height < 64 || strideBytes < width * 4)
            return out;

        int minX = width;
        int minY = height;
        int maxX = -1;
        int maxY = -1;

        for (int y = 0; y < height; ++y)
        {
            const uint8_t* row = pbgraPixels + static_cast<size_t>(y) * static_cast<size_t>(strideBytes);
            for (int x = 0; x < width; ++x)
            {
                if (row[static_cast<size_t>(x) * 4u + 3u] > 8u)
                {
                    if (x < minX) minX = x;
                    if (y < minY) minY = y;
                    if (x > maxX) maxX = x;
                    if (y > maxY) maxY = y;
                }
            }
        }

        if (maxX < minX || maxY < minY)
            return out;

        // Only crop when the non-transparent content is pinned strictly inside the top-left quadrant.
        const bool pinnedTopLeft = (minX <= width / 8) && (minY <= height / 8);
        const bool confinedToQuadrant = (maxX < (width * 55) / 100) && (maxY < (height * 55) / 100);
        if (!pinnedTopLeft || !confinedToQuadrant)
            return out;

        const int contentExtent = (std::max)(maxX + 1, maxY + 1);
        int bucket = contentExtent;
        constexpr int kStandardBuckets[] = { 16, 24, 32, 48, 64, 96, 128 };
        for (int b : kStandardBuckets)
        {
            if (b >= contentExtent)
            {
                bucket = b;
                break;
            }
        }
        const int maxSide = (std::min)(width, height);
        bucket = (std::clamp)(bucket, 16, maxSide);
        if (bucket >= maxSide)
            return out;

        out.x = 0;
        out.y = 0;
        out.width = bucket;
        out.height = bucket;
        out.needsCrop = true;
        return out;
    }

    // Detects the Windows IShellItemImageFactory legacy-icon artifact where a small 32x32 or 48x48
    // icon (such as .zip or legacy file-type icons) sits centered inside a large transparent moat
    // framed by a thin outer border, returning a tight square crop excluding the frame.
    inline IconCropBox DetectFramedCenteredIconCrop(
        const uint8_t* pbgraPixels,
        int width,
        int height,
        int strideBytes) noexcept
    {
        IconCropBox out{ 0, 0, width, height, false };
        if (!pbgraPixels || width < 64 || height < 64 || strideBytes < width * 4)
            return out;

        constexpr int kBorderSkip = 3;
        int iMinX = width;
        int iMinY = height;
        int iMaxX = -1;
        int iMaxY = -1;

        for (int y = kBorderSkip; y < height - kBorderSkip; ++y)
        {
            const uint8_t* row = pbgraPixels + static_cast<size_t>(y) * static_cast<size_t>(strideBytes);
            for (int x = kBorderSkip; x < width - kBorderSkip; ++x)
            {
                if (row[static_cast<size_t>(x) * 4u + 3u] > 16u)
                {
                    if (x < iMinX) iMinX = x;
                    if (y < iMinY) iMinY = y;
                    if (x > iMaxX) iMaxX = x;
                    if (y > iMaxY) iMaxY = y;
                }
            }
        }

        if (iMaxX < iMinX || iMaxY < iMinY)
            return out;

        // Require a transparent moat separating the interior icon from the outer frame border.
        if (iMinX < 10 || iMinY < 10 || iMaxX > width - 11 || iMaxY > height - 11)
            return out;

        const int contentW = iMaxX - iMinX + 1;
        const int contentH = iMaxY - iMinY + 1;
        if (contentW < 8 || contentH < 8)
            return out;
        if (contentW > (width * 58) / 100 || contentH > (height * 58) / 100)
            return out;

        const int side = (std::min)((std::min)(width, height), (std::max)(contentW, contentH) + 4);
        const int cx = (iMinX + iMaxX + 1) / 2;
        const int cy = (iMinY + iMaxY + 1) / 2;
        int x0 = std::clamp(cx - side / 2, 0, width - side);
        int y0 = std::clamp(cy - side / 2, 0, height - side);

        out.x = x0;
        out.y = y0;
        out.width = side;
        out.height = side;
        out.needsCrop = true;
        return out;
    }

    inline IconCropBox DetectPaddedOrFramedIconCrop(
        const uint8_t* pbgraPixels,
        int width,
        int height,
        int strideBytes) noexcept
    {
        const IconCropBox tl = DetectTopLeftPaddedIconCrop(pbgraPixels, width, height, strideBytes);
        if (tl.needsCrop)
            return tl;
        return DetectFramedCenteredIconCrop(pbgraPixels, width, height, strideBytes);
    }

    inline bool IsGenericWindowHostExe(const std::wstring& exeFileName) noexcept
    {
        if (exeFileName.empty())
            return false;
        std::wstring lower = exeFileName;
        for (wchar_t& ch : lower)
            ch = static_cast<wchar_t>(std::towlower(ch));

        return lower == L"applicationframehost.exe" ||
            lower == L"javaw.exe" ||
            lower == L"java.exe" ||
            lower == L"python.exe" ||
            lower == L"pythonw.exe" ||
            lower == L"wscript.exe" ||
            lower == L"cscript.exe" ||
            lower == L"mshta.exe" ||
            lower == L"rundll32.exe" ||
            lower == L"dllhost.exe";
    }

    inline constexpr bool ShouldPreferShellIconOverWindowIcon(
        bool isGenericHost,
        int shellWidthPx,
        int windowIconWidthPx) noexcept
    {
        if (shellWidthPx <= 0)
            return false;
        if (windowIconWidthPx <= 0)
            return true;
        if (isGenericHost)
            return (windowIconWidthPx < 32 && shellWidthPx >= 64);
        return (shellWidthPx >= 64 && shellWidthPx >= windowIconWidthPx) ||
            (shellWidthPx > windowIconWidthPx);
    }

    // Selects the highest-resolution frame in a multi-frame .ico / image container.
    // On equal pixel area, prefers the later frame (typically higher color depth / 32bpp RGBA).
    inline uint32_t SelectBestIconFrameIndex(
        const std::vector<std::pair<uint32_t, uint32_t>>& frameSizes) noexcept
    {
        uint32_t bestIdx = 0;
        uint64_t bestArea = 0;
        for (size_t i = 0; i < frameSizes.size(); ++i)
        {
            const uint64_t area =
                static_cast<uint64_t>(frameSizes[i].first) * static_cast<uint64_t>(frameSizes[i].second);
            if (area >= bestArea)
            {
                bestArea = area;
                bestIdx = static_cast<uint32_t>(i);
            }
        }
        return bestIdx;
    }
} // namespace winrings
