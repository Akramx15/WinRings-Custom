#include "DwmThumbPool.h"

#include <algorithm>

#include "../shared/PipLayoutMath.h"
#include "../shared/WinRingsIdentity.h"

namespace winrings
{
    namespace
    {
        bool IsWindowDwmCloaked(HWND hwnd) noexcept
        {
            DWORD cloaked = 0;
            return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
        }
    } // namespace

    DwmThumbPool::~DwmThumbPool()
    {
        Shutdown();
    }

    bool DwmThumbPool::Initialize(HINSTANCE instance, HWND ownerHwnd)
    {
        m_instance = instance;
        m_ownerHwnd = ownerHwnd;

        if (!m_classRegistered)
        {
            WNDCLASSEXW wc{ sizeof(wc) };
            wc.lpfnWndProc = CardWndProc;
            wc.hInstance = m_instance;
            wc.hbrBackground = nullptr;
            wc.lpszClassName = WINRINGS_THUMBCARD_CLASS_W;
            if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS)
                m_classRegistered = true;
        }
        return m_classRegistered;
    }

    void DwmThumbPool::Shutdown()
    {
        HideAll();
        m_ownerHwnd = nullptr;
    }

    LRESULT CALLBACK DwmThumbPool::CardWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_MOUSEACTIVATE)
            return MA_NOACTIVATE;
        if (msg == WM_NCHITTEST)
            return HTTRANSPARENT;
        if (msg == WM_ERASEBKGND)
            return 1;
        if (msg == WM_PAINT)
        {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            const COLORREF col = static_cast<COLORREF>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (HBRUSH br = CreateSolidBrush(col))
            {
                FillRect(hdc, &ps.rcPaint, br);
                DeleteObject(br);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    bool DwmThumbPool::EnsureCardCreated(size_t slotIndex)
    {
        if (slotIndex >= kPoolSize || !m_classRegistered)
            return false;
        if (m_cards[slotIndex].cardHwnd && IsWindow(m_cards[slotIndex].cardHwnd))
            return true;

        // Strictly click-through, non-activating popup created hidden until DWM thumbnail validates.
        HWND hwnd = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOPMOST,
            WINRINGS_THUMBCARD_CLASS_W,
            L"",
            WS_POPUP,
            0, 0, 1, 1,
            m_ownerHwnd,
            nullptr,
            m_instance,
            nullptr);
        if (!hwnd)
            return false;

        const DWORD cornerPref = 3; // DWMWCP_ROUNDSMALL (4px crisp inset corners)
        DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &cornerPref, sizeof(cornerPref));
        const DWORD noBorder = 0xFFFFFFFEu; // DWMWA_COLOR_NONE (RingOverlay draws the glass frame)
        DwmSetWindowAttribute(hwnd, 34 /* DWMWA_BORDER_COLOR */, &noBorder, sizeof(noBorder));

        m_cards[slotIndex].cardHwnd = hwnd;
        m_cards[slotIndex].visible = false;
        return true;
    }

    bool DwmThumbPool::ShowCard(
        size_t slotIndex,
        HWND sourceHwnd,
        int screenLeftPx,
        int screenTopPx,
        int widthPx,
        int heightPx,
        COLORREF backdropColor,
        BYTE opacity,
        bool bringToTop)
    {
        if (slotIndex >= kPoolSize || !sourceHwnd || !IsWindow(sourceHwnd) ||
            !IsWindowVisible(sourceHwnd) || IsWindowDwmCloaked(sourceHwnd))
        {
            HideCard(slotIndex);
            return false;
        }

        const int w = (std::max)(1, widthPx);
        const int h = (std::max)(1, heightPx);
        if (w < 16 || h < 12)
        {
            HideCard(slotIndex);
            return false;
        }

        if (!EnsureCardCreated(slotIndex))
            return false;

        CardSlot& slot = m_cards[slotIndex];
        if (slot.thumb && slot.sourceHwnd != sourceHwnd)
        {
            DwmUnregisterThumbnail(slot.thumb);
            slot.thumb = nullptr;
            slot.sourceHwnd = nullptr;
        }

        if (!slot.thumb)
        {
            if (FAILED(DwmRegisterThumbnail(slot.cardHwnd, sourceHwnd, &slot.thumb)) || !slot.thumb)
            {
                HideCard(slotIndex);
                return false;
            }
            slot.sourceHwnd = sourceHwnd;
        }

        SIZE srcSize{};
        if (FAILED(DwmQueryThumbnailSourceSize(slot.thumb, &srcSize)) ||
            !IsUsableDwmThumbSourceSize(srcSize.cx, srcSize.cy))
        {
            HideCard(slotIndex);
            return false;
        }

        if (slot.backdropColor != backdropColor || !slot.visible)
        {
            slot.backdropColor = backdropColor;
            SetWindowLongPtrW(slot.cardHwnd, GWLP_USERDATA, static_cast<LONG_PTR>(backdropColor));
            InvalidateRect(slot.cardHwnd, nullptr, FALSE);
        }

        const PipPixelRect fit = ComputePipThumbFitRectPx(w, h, srcSize.cx, srcSize.cy);
        const bool geomChanged = !slot.visible ||
            slot.leftPx != screenLeftPx || slot.topPx != screenTopPx ||
            slot.widthPx != w || slot.heightPx != h;
        const bool thumbPropsChanged = !slot.visible ||
            slot.fitLeft != fit.left || slot.fitTop != fit.top ||
            slot.fitRight != fit.right || slot.fitBottom != fit.bottom ||
            slot.opacity != opacity;

        if (thumbPropsChanged)
        {
            DWM_THUMBNAIL_PROPERTIES props{};
            props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
            props.fVisible = TRUE;
            props.fSourceClientAreaOnly = FALSE;
            props.opacity = opacity;
            props.rcDestination = RECT{ fit.left, fit.top, fit.right, fit.bottom };

            if (FAILED(DwmUpdateThumbnailProperties(slot.thumb, &props)))
            {
                HideCard(slotIndex);
                return false;
            }
            slot.fitLeft = fit.left;
            slot.fitTop = fit.top;
            slot.fitRight = fit.right;
            slot.fitBottom = fit.bottom;
            slot.opacity = opacity;
        }

        if (geomChanged || bringToTop)
        {
            UINT swpFlags = SWP_NOACTIVATE | SWP_SHOWWINDOW;
            if (!geomChanged)
                swpFlags |= SWP_NOMOVE | SWP_NOSIZE;
            if (slot.visible && !bringToTop)
                swpFlags |= SWP_NOZORDER;
            SetWindowPos(slot.cardHwnd, HWND_TOPMOST, screenLeftPx, screenTopPx, w, h, swpFlags);
            slot.leftPx = screenLeftPx;
            slot.topPx = screenTopPx;
            slot.widthPx = w;
            slot.heightPx = h;
            slot.visible = true;
        }
        return true;
    }

    void DwmThumbPool::HideCard(size_t slotIndex)
    {
        if (slotIndex >= kPoolSize)
            return;
        CardSlot& slot = m_cards[slotIndex];
        if (slot.thumb)
        {
            DwmUnregisterThumbnail(slot.thumb);
            slot.thumb = nullptr;
        }
        slot.sourceHwnd = nullptr;
        if (slot.cardHwnd)
        {
            if (IsWindow(slot.cardHwnd))
                DestroyWindow(slot.cardHwnd);
            slot.cardHwnd = nullptr;
        }
        slot.leftPx = 0;
        slot.topPx = 0;
        slot.widthPx = 0;
        slot.heightPx = 0;
        slot.fitLeft = 0;
        slot.fitTop = 0;
        slot.fitRight = 0;
        slot.fitBottom = 0;
        slot.opacity = 255;
        slot.visible = false;
    }

    void DwmThumbPool::HideAll()
    {
        for (size_t i = 0; i < kPoolSize; ++i)
            HideCard(i);
    }

    size_t DwmThumbPool::ActiveCount() const noexcept
    {
        size_t count = 0;
        for (const auto& card : m_cards)
        {
            if (card.cardHwnd != nullptr && card.visible)
                ++count;
        }
        return count;
    }
} // namespace winrings
