#include "RingOverlay.h"

#include <ShellScalingApi.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_set>

#include "../shared/ElevationUtil.h"
#include "../shared/IconScaleMath.h"
#include "../shared/SearchMatch.h"
#include "../shared/SettingsLayoutMath.h"
#include "../shared/WindowVisibilityMath.h"
#include "../shared/WinRingsDeltaIpc.h"
#include "../shared/WinRingsIdentity.h"
#include "AppIndex.h"
#include "ContextFlyout.h"

namespace winrings
{
    namespace
    {
        constexpr double kOverlayDip = 1080.0;
        constexpr double kCenterDip = kOverlayDip * 0.5;
        constexpr UINT_PTR kAnimTimerId = 101;
        constexpr UINT kAnimIntervalMs = 16;
        constexpr double kOpenDurationMs = 120.0;
        constexpr double kIdleSlotScale = 0.90;
        constexpr double kSelectedSlotScale = 1.20;
        constexpr double kSearchMouseUnlockDip = 4.0;

        inline uint64_t HashMix(uint64_t h, uint64_t v) noexcept
        {
            h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }

        D2D1_COLOR_F Argb(BYTE a, BYTE r, BYTE g, BYTE b) noexcept
        {
            return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
        }

        bool IsClientAreaAnimationEnabled() noexcept
        {
            BOOL enabled = TRUE;
            SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0);
            return enabled != FALSE;
        }

        bool IsLocalShellRevealTarget(const std::wstring& pathOrUrl) noexcept
        {
            if (pathOrUrl.empty())
                return false;
            const std::wstring low = ToLowerFold(pathOrUrl);
            return low.rfind(L"http://", 0) != 0 &&
                low.rfind(L"https://", 0) != 0 &&
                low.rfind(L"ms-settings:", 0) != 0 &&
                low.rfind(L"winrings://", 0) != 0;
        }

        bool CanRunAsAdminTarget(SlotKind kind, const std::wstring& pathOrUrl) noexcept
        {
            if (pathOrUrl.empty())
                return false;
            const std::wstring low = ToLowerFold(pathOrUrl);
            if (low.rfind(L"http://", 0) == 0 ||
                low.rfind(L"https://", 0) == 0 ||
                low.rfind(L"ms-settings:", 0) == 0 ||
                low.rfind(L"winrings://", 0) == 0)
            {
                return false;
            }
            return kind == SlotKind::App || kind == SlotKind::Script || kind == SlotKind::File;
        }
    } // namespace

    RingOverlay::~RingOverlay()
    {
        Shutdown();
    }

    bool RingOverlay::Initialize(HINSTANCE instance, HMODULE shellModule, WindowTracker* tracker,
        Callbacks callbacks, AppIndex* appIndex)
    {
        m_instance = instance;
        m_shellModule = shellModule;
        m_tracker = tracker;
        m_appIndex = appIndex;
        m_callbacks = std::move(callbacks);

        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        m_qpcFreq = freq.QuadPart > 0 ? freq.QuadPart : 1;

        if (!m_classRegistered)
        {
            WNDCLASSEXW wc{ sizeof(wc) };
            wc.style = CS_DBLCLKS;
            wc.lpfnWndProc = OverlayWndProc;
            wc.hInstance = m_instance;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = WINRINGS_OVERLAY_CLASS_W;
            if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
                return false;
            m_classRegistered = true;
        }

        m_hwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            WINRINGS_OVERLAY_CLASS_W,
            L"WinRings Overlay",
            WS_POPUP,
            0, 0, static_cast<int>(kOverlayDip), static_cast<int>(kOverlayDip),
            nullptr, nullptr, m_instance, this);
        if (!m_hwnd)
            return false;
        UpdateOverlayHitRegion();

        if (!CreateGraphicsDevices())
            return false;

        m_thumbPool.Initialize(m_instance, m_hwnd);

        m_dropTarget = new RingDropTarget({
            [this]() { OnDragEnterOverlay(); },
            [this](POINT pt) { OnDragOverOverlay(pt); },
            [this]() { OnDragLeaveOverlay(); },
            [this](POINT pt, std::vector<std::wstring> files, std::wstring text) {
                OnDropOverlay(pt, std::move(files), std::move(text));
            }
        });
        RegisterDragDrop(m_hwnd, m_dropTarget);

        return true;
    }

    void RingOverlay::Shutdown()
    {
        Dismiss();
        if (m_hwnd)
        {
            RevokeDragDrop(m_hwnd);
        }
        if (m_dropTarget)
        {
            m_dropTarget->Release();
            m_dropTarget = nullptr;
        }
        m_thumbPool.Shutdown();
        ReleaseGraphicsDevices();
        if (m_hwnd)
        {
            DestroyWindow(m_hwnd);
            m_hwnd = nullptr;
        }
    }

    void RingOverlay::SetConfig(const SwitcherConfig& config)
    {
        const bool pipScaleChanged = std::abs(m_config.thumbnailScale - config.thumbnailScale) > 0.005;
        const bool pipHoverChanged =
            (m_config.pipHoverZoomEnabled != config.pipHoverZoomEnabled) ||
            (std::abs(m_config.pipHoverZoomScale - config.pipHoverZoomScale) > 0.005);
        const bool geomChanged =
            std::abs(m_config.ringRadiusDip - config.ringRadiusDip) > 0.1 ||
            std::abs(m_config.iconSizeDip - config.iconSizeDip) > 0.1 ||
            std::abs(m_config.deadzoneDip - config.deadzoneDip) > 0.1 ||
            pipScaleChanged;
        m_config = config;
        if (m_isOpen)
        {
            if (geomChanged)
            {
                UpdateDpiAndPosition(
                    static_cast<int>(std::llround(m_centerScreenPhysical.x)),
                    static_cast<int>(std::llround(m_centerScreenPhysical.y)));
                if (pipScaleChanged && m_expandedSlotIndex >= 0 && !m_submenuHasArcTrack)
                {
                    const int openIdx = m_expandedSlotIndex;
                    const PointD savedOrigin = m_corridorOriginDip;
                    ClearSubmenu();
                    OpenSubmenuForSlot(openIdx, savedOrigin);
                }
                UpdateOverlayHitRegion();
            }
            else if (pipHoverChanged && m_expandedSlotIndex >= 0 && !m_submenuCards.empty() && !m_submenuHasArcTrack)
            {
                const double pipTarget = ResolveTargetPipHoverScale(
                    m_config.pipHoverZoomEnabled && !m_submenuIsTitleColumn,
                    m_config.pipHoverZoomScale);
                for (size_t i = 0; i < m_submenuCards.size(); ++i)
                {
                    if (m_submenuCards[i].window)
                    {
                        m_submenuCards[i].targetScale = (static_cast<int>(i) == m_selectedSubIndex) ? pipTarget : 1.0;
                        m_submenuCards[i].currentScale = m_submenuCards[i].targetScale;
                    }
                }
                RefreshActiveSubmenuCardRects();
                SyncDwmThumbnails();
                UpdateOverlayHitRegion();
            }
            Render();
        }
    }

    void RingOverlay::RefreshSlots(std::vector<RingSlot> slots)
    {
        const double prevOuterR = ActiveGeometry().outerRadius;
        m_pressKind = PressKind::None;
        m_pressSlotIndex = -1;
        m_pressSubIndex = -1;
        m_pressStartTick = 0;
        m_reorderActive = false;
        m_reorderWasUnpinned = false;
        m_reorderFromIndex = -1;
        m_reorderCurrentIndex = -1;
        m_dragActive = false;
        m_dragOverCenter = false;
        ResetDragSpringState();
        ClearSubmenu();
        m_filterQuery.clear();
        m_selectedIndex = -1;

        m_allSlots = std::move(slots);
        if (!m_isOpen)
            return;

        m_d2dBitmapCache.clear();
        m_visibleSlots = m_allSlots;
        m_slotSearchMatched.assign(m_visibleSlots.size(), true);
        m_slotScales.assign(m_visibleSlots.size(), kIdleSlotScale);
        if (std::abs(ActiveGeometry().outerRadius - prevOuterR) > 0.5)
        {
            UpdateDpiAndPosition(
                static_cast<int>(std::llround(m_centerScreenPhysical.x)),
                static_cast<int>(std::llround(m_centerScreenPhysical.y)));
        }
        RebuildLayoutAfterFilter();
    }

    bool RingOverlay::EnsureDCompPipeline()
    {
        if (m_acrylicBackdrop.IsActive())
        {
            m_acrylicBackdrop.Shutdown();
            if (m_hwnd)
            {
                const BOOL off = FALSE;
                DwmSetWindowAttribute(m_hwnd, 17 /* DWMWA_USE_HOSTBACKDROPBRUSH */, &off, sizeof(off));
                const MARGINS noGlass{ 0, 0, 0, 0 };
                DwmExtendFrameIntoClientArea(m_hwnd, &noGlass);
            }
        }
        if (m_dcompDevice && m_dcompTarget && m_dcompVisual)
            return true;
        if (!m_dxgiDevice || !m_hwnd || !m_swapChain)
            return false;
        if (FAILED(DCompositionCreateDevice(m_dxgiDevice.Get(), IID_PPV_ARGS(m_dcompDevice.ReleaseAndGetAddressOf()))))
            return false;
        if (FAILED(m_dcompDevice->CreateTargetForHwnd(m_hwnd, TRUE, m_dcompTarget.ReleaseAndGetAddressOf())))
        {
            ReleaseDCompPipeline();
            return false;
        }
        if (FAILED(m_dcompDevice->CreateVisual(m_dcompVisual.ReleaseAndGetAddressOf())))
        {
            ReleaseDCompPipeline();
            return false;
        }
        if (FAILED(m_dcompVisual->SetContent(m_swapChain.Get())) ||
            FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get())))
        {
            ReleaseDCompPipeline();
            return false;
        }
        m_dcompDevice->Commit();
        return true;
    }

    void RingOverlay::ReleaseDCompPipeline()
    {
        if (m_dcompTarget)
            m_dcompTarget->SetRoot(nullptr);
        if (m_dcompDevice)
            m_dcompDevice->Commit();
        m_dcompVisual.Reset();
        m_dcompTarget.Reset();
        m_dcompDevice.Reset();
    }

    bool RingOverlay::SyncBackdropBackend(SurfaceTexture desired, const SwitcherConfig& effectiveCfg)
    {
        const bool matteOnly = effectiveCfg.disableRingBlur || (desired == SurfaceTexture::PureMatte);
        const ActiveBackdropBackend targetBackend = matteOnly
            ? ActiveBackdropBackend::MatteDComp
            : ActiveBackdropBackend::TaskbarComposition;

        if (m_activeBackend == targetBackend &&
            ((targetBackend == ActiveBackdropBackend::TaskbarComposition && m_acrylicBackdrop.IsActive()) ||
             (targetBackend == ActiveBackdropBackend::MatteDComp && m_dcompDevice)))
        {
            return true;
        }

        if (matteOnly)
        {
            if (EnsureDCompPipeline())
            {
                m_activeBackend = ActiveBackdropBackend::MatteDComp;
                return true;
            }
            return false;
        }

        // SurfaceTexture::TaskbarGlass (HostBackdropBrush via Windows::UI::Composition)
        ReleaseDCompPipeline();
        if (m_acrylicBackdrop.Initialize(m_hwnd, m_swapChain.Get(), m_maskSwapChain.Get(),
            m_swapWidthPx, m_swapHeightPx))
        {
            AcrylicMaterialParams p = AcrylicParamsFromMaterial(ComputeRingMaterial(effectiveCfg, m_dpiScale));
            p.blurSigma *= static_cast<float>((std::max)(1.0, m_dpiScale));
            m_acrylicBackdrop.UpdateMaterial(p);
            m_activeBackend = ActiveBackdropBackend::TaskbarComposition;
            return true;
        }
        // Fallback to DComp matte if HostBackdrop is unavailable in this session
        if (EnsureDCompPipeline())
        {
            m_activeBackend = ActiveBackdropBackend::MatteDComp;
            return true;
        }
        return false;
    }

    bool RingOverlay::CreateGraphicsDevices()
    {
        const UINT d3dFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_DRIVER_TYPE drivers[] = { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP };
        HRESULT hr = E_FAIL;
        for (auto driver : drivers)
        {
            hr = D3D11CreateDevice(nullptr, driver, nullptr, d3dFlags, nullptr, 0,
                D3D11_SDK_VERSION, m_d3dDevice.ReleaseAndGetAddressOf(), nullptr, nullptr);
            if (SUCCEEDED(hr))
                break;
        }
        if (FAILED(hr) || !m_d3dDevice)
            return false;

        if (FAILED(m_d3dDevice.As(&m_dxgiDevice)) || !m_dxgiDevice)
            return false;

        D2D1_FACTORY_OPTIONS opts{};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
            &opts, reinterpret_cast<void**>(m_d2dFactory.ReleaseAndGetAddressOf()))))
            return false;

        if (FAILED(m_d2dFactory->CreateDevice(m_dxgiDevice.Get(), m_d2dDevice.ReleaseAndGetAddressOf())))
            return false;

        if (FAILED(m_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
            m_d2dContext.ReleaseAndGetAddressOf())))
            return false;

        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(m_dwriteFactory.ReleaseAndGetAddressOf()))))
            return false;

        m_dwriteFactory->CreateTextFormat(L"Segoe UI Variable Text", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            13.0f, L"en-us", m_titleFormat.ReleaseAndGetAddressOf());
        if (m_titleFormat)
        {
            m_titleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_titleFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
            m_dwriteFactory->CreateEllipsisTrimmingSign(m_titleFormat.Get(), ellipsis.GetAddressOf());
            m_titleFormat->SetTrimming(&trim, ellipsis.Get());
            m_titleFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }

        m_dwriteFactory->CreateTextFormat(L"Segoe UI Variable Text", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f, L"en-us", m_smallFormat.ReleaseAndGetAddressOf());
        if (m_smallFormat)
        {
            m_smallFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_smallFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
            m_dwriteFactory->CreateEllipsisTrimmingSign(m_smallFormat.Get(), ellipsis.GetAddressOf());
            m_smallFormat->SetTrimming(&trim, ellipsis.Get());
            m_smallFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }

        m_dwriteFactory->CreateTextFormat(L"Segoe UI Variable Text", nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.5f, L"en-us", m_pipTitleFormat.ReleaseAndGetAddressOf());
        if (m_pipTitleFormat)
        {
            m_pipTitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            m_pipTitleFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
            m_dwriteFactory->CreateEllipsisTrimmingSign(m_pipTitleFormat.Get(), ellipsis.GetAddressOf());
            m_pipTitleFormat->SetTrimming(&trim, ellipsis.Get());
            m_pipTitleFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }

        m_dwriteFactory->CreateTextFormat(L"Segoe UI Variable Text", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            13.0f, L"en-us", m_searchFormat.ReleaseAndGetAddressOf());
        if (m_searchFormat)
        {
            m_searchFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            m_searchFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
            m_dwriteFactory->CreateEllipsisTrimmingSign(m_searchFormat.Get(), ellipsis.GetAddressOf());
            m_searchFormat->SetTrimming(&trim, ellipsis.Get());
            m_searchFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }

        m_dwriteFactory->CreateTextFormat(L"Segoe UI Variable Display", nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            16.0f, L"en-us", m_glyphFormat.ReleaseAndGetAddressOf());
        if (m_glyphFormat)
        {
            m_glyphFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_glyphFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        if (!EnsureSwapChainSize(static_cast<int>(kOverlayDip), static_cast<int>(kOverlayDip)))
            return false;

        EnsureNoiseBrush();

        const SwitcherConfig effCfg = ResolveEffectiveConfigForSystem(m_config);
        m_activeBackend = ActiveBackdropBackend::None;
        return SyncBackdropBackend(effCfg.surfaceTexture, effCfg);
    }

    void RingOverlay::ReleaseGraphicsDevices()
    {
        m_d2dBitmapCache.clear();
        m_noiseBrush.Reset();
        m_noiseBitmap.Reset();
        if (m_d2dContext)
            m_d2dContext->SetTarget(nullptr);
        m_acrylicBackdrop.Shutdown();
        m_maskTargetBitmap.Reset();
        m_maskSwapChain.Reset();
        m_targetBitmap.Reset();
        m_swapChain.Reset();
        m_dcompVisual.Reset();
        m_dcompTarget.Reset();
        m_dcompDevice.Reset();
        m_activeBackend = ActiveBackdropBackend::None;
        m_glyphFormat.Reset();
        m_searchFormat.Reset();
        m_pipTitleFormat.Reset();
        m_smallFormat.Reset();
        m_titleFormat.Reset();
        m_dwriteFactory.Reset();
        m_d2dContext.Reset();
        m_d2dDevice.Reset();
        m_d2dFactory.Reset();
        m_dxgiDevice.Reset();
        m_d3dDevice.Reset();
        m_swapWidthPx = 0;
        m_swapHeightPx = 0;
    }

    bool RingOverlay::EnsureSwapChainSize(int widthPx, int heightPx)
    {
        if (!m_dxgiDevice || !m_d2dContext)
            return false;

        widthPx = (std::max)(1, widthPx);
        heightPx = (std::max)(1, heightPx);
        if (m_swapChain && m_maskSwapChain && m_swapWidthPx == widthPx && m_swapHeightPx == heightPx &&
            m_targetBitmap && m_maskTargetBitmap)
            return true;

        m_d2dContext->SetTarget(nullptr);
        m_targetBitmap.Reset();
        m_maskTargetBitmap.Reset();

        if (!m_swapChain || !m_maskSwapChain)
        {
            m_swapChain.Reset();
            m_maskSwapChain.Reset();

            Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
            if (FAILED(m_dxgiDevice->GetAdapter(adapter.GetAddressOf())))
                return false;
            Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
            if (FAILED(adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf()))))
                return false;

            DXGI_SWAP_CHAIN_DESC1 desc{};
            desc.Width = static_cast<UINT>(widthPx);
            desc.Height = static_cast<UINT>(heightPx);
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = 2;
            desc.Scaling = DXGI_SCALING_STRETCH;
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

            if (FAILED(factory->CreateSwapChainForComposition(m_dxgiDevice.Get(), &desc, nullptr,
                m_swapChain.ReleaseAndGetAddressOf())))
                return false;
            if (FAILED(factory->CreateSwapChainForComposition(m_dxgiDevice.Get(), &desc, nullptr,
                m_maskSwapChain.ReleaseAndGetAddressOf())))
                return false;

            if (m_dcompVisual && m_dcompTarget)
            {
                if (FAILED(m_dcompVisual->SetContent(m_swapChain.Get())))
                    return false;
                if (FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get())))
                    return false;
            }
        }
        else
        {
            if (FAILED(m_swapChain->ResizeBuffers(2, static_cast<UINT>(widthPx), static_cast<UINT>(heightPx),
                DXGI_FORMAT_B8G8R8A8_UNORM, 0)))
                return false;
            if (FAILED(m_maskSwapChain->ResizeBuffers(2, static_cast<UINT>(widthPx), static_cast<UINT>(heightPx),
                DXGI_FORMAT_B8G8R8A8_UNORM, 0)))
                return false;
        }

        D2D1_BITMAP_PROPERTIES1 bp{};
        bp.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
        bp.dpiX = 96.0f;
        bp.dpiY = 96.0f;

        Microsoft::WRL::ComPtr<IDXGISurface> fgSurface;
        if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(fgSurface.GetAddressOf()))) ||
            FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(fgSurface.Get(), &bp,
                m_targetBitmap.ReleaseAndGetAddressOf())))
            return false;

        Microsoft::WRL::ComPtr<IDXGISurface> maskSurface;
        if (FAILED(m_maskSwapChain->GetBuffer(0, IID_PPV_ARGS(maskSurface.GetAddressOf()))) ||
            FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(maskSurface.Get(), &bp,
                m_maskTargetBitmap.ReleaseAndGetAddressOf())))
            return false;

        m_swapWidthPx = widthPx;
        m_swapHeightPx = heightPx;
        if (m_acrylicBackdrop.IsActive())
            m_acrylicBackdrop.Resize(widthPx, heightPx);
        return true;
    }

    Microsoft::WRL::ComPtr<ID2D1Bitmap1> RingOverlay::GetOrCreateD2DBitmap(IWICBitmapSource* wicSource)
    {
        if (!wicSource || !m_d2dContext)
            return nullptr;
        if (auto it = m_d2dBitmapCache.find(wicSource); it != m_d2dBitmapCache.end())
            return it->second;

        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
        if (FAILED(m_d2dContext->CreateBitmapFromWicBitmap(wicSource, nullptr, bmp.GetAddressOf())) || !bmp)
            return nullptr;

        if (m_d2dBitmapCache.size() > 256)
            m_d2dBitmapCache.clear();
        m_d2dBitmapCache.emplace(wicSource, bmp);
        return bmp;
    }

    RingGeometry RingOverlay::ActiveGeometry() const noexcept
    {
        const int slotCount = (std::max)(1, static_cast<int>(m_visibleSlots.size()));
        return ComputeRingGeometry(slotCount, m_config.ringRadiusDip, m_config.iconSizeDip, m_config.deadzoneDip);
    }

    void RingOverlay::UpdateDpiAndPosition(int physicalX, int physicalY)
    {
        POINT pt{ physicalX, physicalY };
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);

        UINT dpiX = 96, dpiY = 96;
        using GetDpiForMonitorFn = HRESULT (WINAPI*)(HMONITOR, MONITOR_DPI_TYPE, UINT*, UINT*);
        static auto pGetDpiForMonitor = reinterpret_cast<GetDpiForMonitorFn>(
            GetProcAddress(LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), "GetDpiForMonitor"));
        if (pGetDpiForMonitor && SUCCEEDED(pGetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX > 0)
            m_dpiScale = static_cast<double>(dpiX) / 96.0;
        else
            m_dpiScale = 1.0;

        MONITORINFO mi{ sizeof(mi) };
        RectD workAreaDip{ 0.0, 0.0, 1920.0, 1080.0 };
        if (GetMonitorInfoW(mon, &mi))
        {
            workAreaDip = RectD{
                mi.rcWork.left / m_dpiScale,
                mi.rcWork.top / m_dpiScale,
                (mi.rcWork.right - mi.rcWork.left) / m_dpiScale,
                (mi.rcWork.bottom - mi.rcWork.top) / m_dpiScale
            };
            const bool customTopBar = (m_config.topBarEnabled && m_config.topBarDockTop);
            if (!customTopBar && mi.rcWork.bottom >= mi.rcMonitor.bottom - 8)
                workAreaDip.height = (std::max)(240.0, workAreaDip.height - 56.0);
        }

        const RingGeometry geom = ActiveGeometry();
        const double cursorDipX = physicalX / m_dpiScale;
        const double cursorDipY = physicalY / m_dpiScale;
        const PointD clampedDip = m_openedForTrayPreview
            ? ComputePreviewRingClampedCenter(cursorDipX, cursorDipY, geom.outerRadius, workAreaDip)
            : ClampRingCenter(
                cursorDipX,
                cursorDipY,
                (std::min)(geom.outerRadius + 78.0, (std::min)(workAreaDip.width, workAreaDip.height) * 0.48),
                workAreaDip);

        const int physSize = static_cast<int>(std::llround(kOverlayDip * m_dpiScale));
        const int leftPx = static_cast<int>(std::llround((clampedDip.x - kCenterDip) * m_dpiScale));
        const int topPx = static_cast<int>(std::llround((clampedDip.y - kCenterDip) * m_dpiScale));

        m_centerScreenPhysical = { clampedDip.x * m_dpiScale, clampedDip.y * m_dpiScale };

        EnsureSwapChainSize(physSize, physSize);
        SetWindowPos(m_hwnd, HWND_TOPMOST, leftPx, topPx, physSize, physSize, SWP_NOACTIVATE);
    }

    void RingOverlay::SetOpenedForTrayPreview(bool trayPreview) noexcept
    {
        m_openedForTrayPreview = trayPreview;
        UpdateOverlayHitRegion();
    }

    void RingOverlay::LockOpen() noexcept
    {
        m_isLockedOpen = true;
        UpdateOverlayHitRegion();
    }

    void RingOverlay::SyncOverlayClickThrough(const POINT* /*screenPt*/) noexcept
    {
        // On Windows 10/11, DirectComposition (WS_EX_NOREDIRECTIONBITMAP) windows rely on exact
        // SetWindowRgn clipping (empty 0x0 HRGN when closed, tight hollow annulus + visible pills/cards
        // when open) rather than toggling WS_EX_TRANSPARENT, which can remain stuck click-through.
    }

    void RingOverlay::UpdateOverlayHitRegion() noexcept
    {
        if (!m_hwnd)
            return;

        if (!ShouldClipOverlayToActiveRegion(m_isOpen, IsDragOrReorderActive()))
        {
            // Closed: apply an empty 0x0 region + WS_EX_TRANSPARENT so m_hwnd can NEVER intercept a click
            // on any Windows build, even if something accidentally unhid it.
            if (!m_overlayRegionClipped || m_lastOverlayRegionHash != 1ULL)
            {
                if (HRGN emptyRgn = CreateRectRgn(0, 0, 0, 0))
                {
                    if (SetWindowRgn(m_hwnd, emptyRgn, TRUE))
                    {
                        m_overlayRegionClipped = true;
                        m_lastOverlayRegionHash = 1ULL;
                    }
                    else
                    {
                        DeleteObject(emptyRgn);
                    }
                }
            }
            SyncOverlayClickThrough();
            return;
        }

        const RingGeometry geom = ActiveGeometry();
        const double outerHitDip = ComputePreviewOverlayHitRadiusDip(geom.outerRadius, kCenterDip);
        const double scale = (std::max)(0.5, m_dpiScale);
        const bool hasArcTrack = (m_expandedSlotIndex >= 0 || m_searchArcActive) &&
            !m_submenuCards.empty() && m_submenuHasArcTrack && !m_submenuArcLayout.rects.empty();

        uint64_t h = 0x517CC1B727220A95ULL;
        h = HashMix(h, static_cast<uint64_t>(std::llround(scale * 100.0)));
        h = HashMix(h, static_cast<uint64_t>(std::llround(outerHitDip * 4.0)));
        h = HashMix(h, m_dragActive ? 1ULL : 0ULL);
        h = HashMix(h, m_reorderActive ? 1ULL : 0ULL);
        h = HashMix(h, m_orbitalOpen ? 1ULL : 0ULL);
        if (m_orbitalOpen)
        {
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_orbitalGeom.centerDip.x * 2.0)));
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_orbitalGeom.centerDip.y * 2.0)));
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_orbitalGeom.haloOuterRadiusDip * 2.0)));
        }
        h = HashMix(h, m_lastHasCenterPill ? 1ULL : 0ULL);
        if (m_lastHasCenterPill)
        {
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_lastCenterPillRectDip.left * 2.0f)));
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_lastCenterPillRectDip.top * 2.0f)));
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_lastCenterPillRectDip.right * 2.0f)));
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_lastCenterPillRectDip.bottom * 2.0f)));
        }
        h = HashMix(h, m_lastHasSearchPill ? 1ULL : 0ULL);
        if (m_lastHasSearchPill)
        {
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_lastSearchPillRectDip.left * 2.0f)));
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_lastSearchPillRectDip.top * 2.0f)));
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_lastSearchPillRectDip.right * 2.0f)));
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_lastSearchPillRectDip.bottom * 2.0f)));
        }
        h = HashMix(h, hasArcTrack ? 1ULL : 0ULL);
        if (hasArcTrack)
        {
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_submenuArcLayout.arcRadius * 4.0)));
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_submenuArcLayout.startAngleRad * 1000.0)));
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_submenuArcLayout.endAngleRad * 1000.0)));
            h = HashMix(h, static_cast<uint64_t>(std::llround(m_submenuArcLayout.trackWidthDip * 4.0)));
        }
        else
        {
            for (const auto& cardRect : m_submenuCardRects)
            {
                h = HashMix(h, static_cast<uint64_t>(std::llround(cardRect.left * 2.0)));
                h = HashMix(h, static_cast<uint64_t>(std::llround(cardRect.top * 2.0)));
                h = HashMix(h, static_cast<uint64_t>(std::llround(cardRect.width * 2.0)));
                h = HashMix(h, static_cast<uint64_t>(std::llround(cardRect.height * 2.0)));
            }
        }
        if (h == 0ULL || h == 1ULL)
            h = 2ULL;

        if (m_overlayRegionClipped && h == m_lastOverlayRegionHash)
        {
            SyncOverlayClickThrough();
            return;
        }

        const double cxPx = kCenterDip * scale;
        const double cyPx = kCenterDip * scale;
        const double activeOuterDip = m_reorderActive
            ? (std::min)(kCenterDip, geom.outerRadius + 24.0 + geom.iconSize * 0.72 + 12.0)
            : (m_dragActive ? (geom.outerRadius + 4.0) : outerHitDip);
        const double outerPx = activeOuterDip * scale;
        HRGN combined = CreateEllipticRgn(
            static_cast<int>(std::lround(cxPx - outerPx)),
            static_cast<int>(std::lround(cyPx - outerPx)),
            static_cast<int>(std::lround(cxPx + outerPx)) + 1,
            static_cast<int>(std::lround(cyPx + outerPx)) + 1);
        if (!combined)
            return;

        // Keep the interior hole clickable in m_hwnd's hit region so highlighted inner sector wedges
        // click their slot (and the center deadzone dismisses / opens the control menu), while cutting
        // away everything outside the ring perimeter.

        auto unionTightRect = [&](double lDip, double tDip, double rDip, double bDip, double padDip) {
            if (rDip <= lDip + 1.0 || bDip <= tDip + 1.0)
                return;
            const int l = static_cast<int>(std::lround((std::max)(0.0, lDip - padDip) * scale));
            const int t = static_cast<int>(std::lround((std::max)(0.0, tDip - padDip) * scale));
            const int r = static_cast<int>(std::lround((std::min)(kOverlayDip, rDip + padDip) * scale)) + 1;
            const int b = static_cast<int>(std::lround((std::min)(kOverlayDip, bDip + padDip) * scale)) + 1;
            if (r > l && b > t)
            {
                if (HRGN rr = CreateRectRgn(l, t, r, b))
                {
                    CombineRgn(combined, combined, rr, RGN_OR);
                    DeleteObject(rr);
                }
            }
        };

        if (m_lastHasCenterPill)
            unionTightRect(m_lastCenterPillRectDip.left, m_lastCenterPillRectDip.top,
                m_lastCenterPillRectDip.right, m_lastCenterPillRectDip.bottom, 1.5);
        if (m_lastHasSearchPill)
            unionTightRect(m_lastSearchPillRectDip.left, m_lastSearchPillRectDip.top,
                m_lastSearchPillRectDip.right, m_lastSearchPillRectDip.bottom, 1.5);

        if (hasArcTrack && m_submenuArcLayout.trackWidthDip > 2.0)
        {
            const double arcR = m_submenuArcLayout.arcRadius * scale;
            const double halfW = (m_submenuArcLayout.trackWidthDip * 0.5 + 2.0) * scale;
            const double a0 = m_submenuArcLayout.startAngleRad;
            const double a1 = m_submenuArcLayout.endAngleRad;
            if (std::abs(a1 - a0) < 0.01)
            {
                const double ex = cxPx + arcR * std::cos(a0);
                const double ey = cyPx + arcR * std::sin(a0);
                if (HRGN cap = CreateEllipticRgn(
                    static_cast<int>(std::lround(ex - halfW)),
                    static_cast<int>(std::lround(ey - halfW)),
                    static_cast<int>(std::lround(ex + halfW)) + 1,
                    static_cast<int>(std::lround(ey + halfW)) + 1))
                {
                    CombineRgn(combined, combined, cap, RGN_OR);
                    DeleteObject(cap);
                }
            }
            else
            {
                constexpr int kArcSteps = 72;
                constexpr int kCapSteps = 24;
                std::vector<POINT> pts;
                pts.reserve(static_cast<size_t>((kArcSteps + 1) * 2 + (kCapSteps + 1) * 2));
                const double rOut = arcR + halfW;
                const double rIn = (std::max)(1.0, arcR - halfW);
                const double dir = (a1 >= a0) ? 1.0 : -1.0;

                for (int i = 0; i <= kArcSteps; ++i)
                {
                    const double ang = a0 + (a1 - a0) * (static_cast<double>(i) / kArcSteps);
                    pts.push_back(POINT{
                        static_cast<LONG>(std::lround(cxPx + rOut * std::cos(ang))),
                        static_cast<LONG>(std::lround(cyPx + rOut * std::sin(ang)))
                    });
                }
                const double c1x = cxPx + arcR * std::cos(a1);
                const double c1y = cyPx + arcR * std::sin(a1);
                for (int i = 1; i < kCapSteps; ++i)
                {
                    const double ang = a1 + dir * kPi * (static_cast<double>(i) / kCapSteps);
                    pts.push_back(POINT{
                        static_cast<LONG>(std::lround(c1x + halfW * std::cos(ang))),
                        static_cast<LONG>(std::lround(c1y + halfW * std::sin(ang)))
                    });
                }
                for (int i = kArcSteps; i >= 0; --i)
                {
                    const double ang = a0 + (a1 - a0) * (static_cast<double>(i) / kArcSteps);
                    pts.push_back(POINT{
                        static_cast<LONG>(std::lround(cxPx + rIn * std::cos(ang))),
                        static_cast<LONG>(std::lround(cyPx + rIn * std::sin(ang)))
                    });
                }
                const double c0x = cxPx + arcR * std::cos(a0);
                const double c0y = cyPx + arcR * std::sin(a0);
                for (int i = 1; i < kCapSteps; ++i)
                {
                    const double ang = a0 + dir * kPi + dir * kPi * (static_cast<double>(i) / kCapSteps);
                    pts.push_back(POINT{
                        static_cast<LONG>(std::lround(c0x + halfW * std::cos(ang))),
                        static_cast<LONG>(std::lround(c0y + halfW * std::sin(ang)))
                    });
                }
                if (HRGN arcRgn = CreatePolygonRgn(pts.data(), static_cast<int>(pts.size()), WINDING))
                {
                    CombineRgn(combined, combined, arcRgn, RGN_OR);
                    DeleteObject(arcRgn);
                }
            }
        }
        else
        {
            for (const auto& cardRect : m_submenuCardRects)
                unionTightRect(cardRect.left, cardRect.top, cardRect.Right(), cardRect.Bottom(), 3.0);
        }

        if (m_orbitalOpen)
        {
            const double oCxPx = m_orbitalGeom.centerDip.x * scale;
            const double oCyPx = m_orbitalGeom.centerDip.y * scale;
            const double oRPx = (m_orbitalGeom.haloOuterRadiusDip + kOrbitalHoverOuterPadDip) * scale;
            if (HRGN orbRgn = CreateEllipticRgn(
                static_cast<int>(std::lround(oCxPx - oRPx)),
                static_cast<int>(std::lround(oCyPx - oRPx)),
                static_cast<int>(std::lround(oCxPx + oRPx)) + 1,
                static_cast<int>(std::lround(oCyPx + oRPx)) + 1))
            {
                CombineRgn(combined, combined, orbRgn, RGN_OR);
                DeleteObject(orbRgn);
            }
        }

        if (SetWindowRgn(m_hwnd, combined, TRUE))
        {
            m_overlayRegionClipped = true;
            m_lastOverlayRegionHash = h;
        }
        else
        {
            DeleteObject(combined);
        }
        SyncOverlayClickThrough();
    }

    void RingOverlay::RepositionTo(int physicalX, int physicalY)
    {
        if (!m_isOpen || !m_hwnd)
            return;
        const double prevDpi = m_dpiScale;
        const PointD prevCenter = m_centerScreenPhysical;
        UpdateDpiAndPosition(physicalX, physicalY);
        const bool moved =
            std::abs(m_centerScreenPhysical.x - prevCenter.x) > 0.5 ||
            std::abs(m_centerScreenPhysical.y - prevCenter.y) > 0.5;
        if (moved)
            SyncOverlayClickThrough();
        if (std::abs(m_dpiScale - prevDpi) > 0.01)
        {
            UpdateOverlayHitRegion();
            Render();
        }
    }

    bool RingOverlay::IsPointInActiveBounds(POINT screenPt) const noexcept
    {
        if (!m_isOpen || !m_hwnd)
            return false;
        const RingGeometry geom = ActiveGeometry();
        const double scale = (std::max)(0.5, m_dpiScale);
        const double dx = (screenPt.x - m_centerScreenPhysical.x) / scale;
        const double dy = (screenPt.y - m_centerScreenPhysical.y) / scale;
        if (m_orbitalOpen && IsPointInOrbitalMenuBounds(PointD{ kCenterDip + dx, kCenterDip + dy }, m_orbitalGeom))
            return true;
        const RectD centerPill{
            m_lastCenterPillRectDip.left,
            m_lastCenterPillRectDip.top,
            m_lastCenterPillRectDip.right - m_lastCenterPillRectDip.left,
            m_lastCenterPillRectDip.bottom - m_lastCenterPillRectDip.top
        };
        const RectD searchPill{
            m_lastSearchPillRectDip.left,
            m_lastSearchPillRectDip.top,
            m_lastSearchPillRectDip.right - m_lastSearchPillRectDip.left,
            m_lastSearchPillRectDip.bottom - m_lastSearchPillRectDip.top
        };
        const bool hasArcTrack = (m_expandedSlotIndex >= 0 || m_searchArcActive) &&
            !m_submenuCards.empty() && m_submenuHasArcTrack && !m_submenuArcLayout.rects.empty();
        return IsPointStrictlyOnRingSurface(
            dx, dy, kCenterDip, kCenterDip,
            geom.outerRadius, geom.holeRadius,
            m_dragActive,
            m_lastHasCenterPill, centerPill,
            m_lastHasSearchPill, searchPill,
            hasArcTrack, m_submenuArcLayout,
            m_submenuCardRects,
            (std::max)(6.0, m_config.deadzoneDip));
    }

    void RingOverlay::EnsureNoiseBrush()
    {
        if (m_noiseBrush || !m_d2dContext)
            return;

        const std::vector<uint8_t> noise = GenerateAcrylicNoiseBgra256();
        D2D1_BITMAP_PROPERTIES1 bp{};
        bp.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        bp.dpiX = 96.0f;
        bp.dpiY = 96.0f;
        if (FAILED(m_d2dContext->CreateBitmap(
            D2D1::SizeU(256, 256), noise.data(), 256u * 4u, &bp, m_noiseBitmap.ReleaseAndGetAddressOf())) || !m_noiseBitmap)
            return;

        D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
            D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        m_d2dContext->CreateBitmapBrush(m_noiseBitmap.Get(), bbp, m_noiseBrush.ReleaseAndGetAddressOf());
    }

    AcrylicMaterialParams RingOverlay::BuildAcrylicMaterial() const noexcept
    {
        const SwitcherConfig effCfg = ResolveEffectiveConfigForSystem(m_config);
        AcrylicMaterialParams p = AcrylicParamsFromMaterial(ComputeRingMaterial(effCfg, m_dpiScale));
        p.blurSigma *= static_cast<float>((std::max)(1.0, m_dpiScale));
        return p;
    }

    RingOverlay::ThemeColors RingOverlay::BuildThemeColors() const noexcept
    {
        return ComputeRingMaterial(ResolveEffectiveConfigForSystem(m_config), m_dpiScale);
    }

    void RingOverlay::OpenAt(int physicalX, int physicalY, std::vector<RingSlot> slots, bool lockOpen,
        const std::wstring& profileId)
    {
        if (!m_hwnd)
            return;

        if (!profileId.empty())
            SetActiveProfileId(profileId);

        if (m_appIndex)
            m_appIndex->EnsureFreshAsync();

        m_allSlots = std::move(slots);
        m_visibleSlots = m_allSlots;
        m_slotSearchMatched.assign(m_visibleSlots.size(), true);
        m_slotScales.assign(m_visibleSlots.size(), kIdleSlotScale);
        m_searchResultSlots.clear();
        m_rankedMatches.clear();
        m_rankedMatchCursor = -1;
        m_filterQuery.clear();
        m_selectedIndex = -1;
        ClearSubmenu();
        m_corridorOriginDip = { kCenterDip, kCenterDip };
        m_hasLastPointer = false;
        m_lastPointerPhysical = {};
        m_searchMouseLocked = false;
        m_searchMouseAnchorDip = {};
        m_isLockedOpen = lockOpen;
        m_contextMenuOpen = false;
        m_pendingContextMenu = false;
        m_modalDialogOpen = false;
        CloseOrbitalMenu(true);
        m_dragActive = false;
        m_dragOverCenter = false;
        m_pressKind = PressKind::None;
        m_pressSlotIndex = -1;
        m_pressSubIndex = -1;
        m_pressScreenPt = {};
        m_pressStartTick = 0;
        m_reorderActive = false;
        m_reorderWasUnpinned = false;
        m_reorderFromIndex = -1;
        m_reorderCurrentIndex = -1;
        m_reorderCursorDip = {};
        ResetDragSpringState();
        m_isOpen = true;

        UpdateDpiAndPosition(physicalX, physicalY);

        const bool staticOpen = m_config.disableOpeningAnimation || !IsClientAreaAnimationEnabled();
        if (staticOpen)
        {
            m_openProgress = 1.0;
        }
        else
        {
            m_openProgress = 0.0;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            m_openStartQpc = now.QuadPart;
            if (!m_animTimerRunning)
            {
                SetTimer(m_hwnd, kAnimTimerId, kAnimIntervalMs, nullptr);
                m_animTimerRunning = true;
            }
        }

        const bool prevFgElevated = IsWindowElevated(GetForegroundWindow());

        m_lastHasCenterPill = false;
        m_lastHasSearchPill = false;

        Render();
        UpdateOverlayHitRegion();
        ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
        if (prevFgElevated && !m_openedForTrayPreview)
            SetForegroundWindow(m_hwnd);
    }

    void RingOverlay::HandleEscapeKey()
    {
        if (!m_isOpen)
            return;
        if (m_orbitalOpen)
        {
            CloseOrbitalMenu(false);
            return;
        }
        if (!m_filterQuery.empty())
        {
            m_filterQuery.clear();
            RebuildLayoutAfterFilter();
            return;
        }
        Dismiss();
    }

    void RingOverlay::Dismiss()
    {
        if (!m_isOpen && !m_animTimerRunning)
            return;
        m_isOpen = false;
        m_isLockedOpen = false;
        m_openedForTrayPreview = false;
        CloseOrbitalMenu(true);
        UpdateOverlayHitRegion();
        m_contextMenuOpen = false;
        m_pendingContextMenu = false;
        DismissActiveContextFlyout();
        m_dragActive = false;
        m_dragOverCenter = false;
        m_pressKind = PressKind::None;
        m_pressSlotIndex = -1;
        m_pressSubIndex = -1;
        m_pressStartTick = 0;
        m_reorderActive = false;
        m_reorderWasUnpinned = false;
        m_reorderFromIndex = -1;
        m_reorderCurrentIndex = -1;
        ResetDragSpringState();
        m_selectedIndex = -1;
        m_filterQuery.clear();
        m_rankedMatches.clear();
        m_rankedMatchCursor = -1;
        m_searchMouseLocked = false;

        if (m_hwnd && GetCapture() == m_hwnd)
            ReleaseCapture();

        if (m_animTimerRunning && m_hwnd)
        {
            KillTimer(m_hwnd, kAnimTimerId);
            m_animTimerRunning = false;
        }
        m_lastHasCenterPill = false;
        m_lastHasSearchPill = false;
        ClearSubmenu();
        if (m_hwnd && IsWindow(m_hwnd))
            ShowWindow(m_hwnd, SW_HIDE);
        if (m_callbacks.onOverlayClosed)
            m_callbacks.onOverlayClosed();
    }

    bool RingOverlay::SlotHasSubmenuItems(const RingSlot& slot) const noexcept
    {
        return slot.ShowsWindowPreview(m_config.fanOutSingleWindow) || !slot.subItems.empty();
    }

    void RingOverlay::ClearSubmenu()
    {
        m_thumbPool.HideAll();
        m_submenuCards.clear();
        m_submenuBaseCardRects.clear();
        m_submenuCardRects.clear();
        m_searchResultSlots.clear();
        m_expandedSlotIndex = -1;
        m_folderScrollOffset = 0;
        m_selectedSubIndex = -1;
        m_hoveredCloseSubIndex = -1;
        m_pressOnCloseButton = false;
        m_searchArcActive = false;
        m_submenuHasArcTrack = false;
        m_submenuArcLayout = {};
        m_submenuBoundsDip = {};
        m_submenuIsTitleColumn = false;
        if (m_isOpen)
            UpdateOverlayHitRegion();
    }

    RectD RingOverlay::ComputeWorkAreaLocalDip() const noexcept
    {
        const double scale = (std::max)(0.5, m_dpiScale);
        POINT centerPt{
            static_cast<LONG>(std::llround(m_centerScreenPhysical.x)),
            static_cast<LONG>(std::llround(m_centerScreenPhysical.y))
        };
        HMONITOR mon = MonitorFromPoint(centerPt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (!GetMonitorInfoW(mon, &mi))
            return RectD{ 0.0, 0.0, kOverlayDip, kOverlayDip };

        RECT winRc{};
        const double winLeftPx = (m_hwnd && GetWindowRect(m_hwnd, &winRc))
            ? static_cast<double>(winRc.left)
            : (m_centerScreenPhysical.x - kCenterDip * scale);
        const double winTopPx = (m_hwnd && winRc.right > winRc.left)
            ? static_cast<double>(winRc.top)
            : (m_centerScreenPhysical.y - kCenterDip * scale);

        return RectD{
            (static_cast<double>(mi.rcWork.left) - winLeftPx) / scale,
            (static_cast<double>(mi.rcWork.top) - winTopPx) / scale,
            static_cast<double>(mi.rcWork.right - mi.rcWork.left) / scale,
            static_cast<double>(mi.rcWork.bottom - mi.rcWork.top) / scale
        };
    }

    void RingOverlay::OpenSubmenuForSlot(int slotIndex, PointD originDip)
    {
        ClearSubmenu();
        if (slotIndex < 0 || slotIndex >= static_cast<int>(m_visibleSlots.size()))
            return;

        const RingSlot& slot = m_visibleSlots[static_cast<size_t>(slotIndex)];
        if (!SlotHasSubmenuItems(slot))
            return;

        const RingGeometry geom = ActiveGeometry();
        m_expandedSlotIndex = slotIndex;
        const int slotCount = static_cast<int>(m_visibleSlots.size());
        const double originDist = std::hypot(originDip.x - kCenterDip, originDip.y - kCenterDip);
        m_corridorOriginDip = (originDist <= geom.outerRadius)
            ? originDip
            : GetSlotCenter(kCenterDip, kCenterDip, geom.ringRadius, slotIndex, slotCount);
        const double baseAngle = GetSlotAngle(slotIndex, slotCount);

        if (slot.ShowsWindowPreview(m_config.fanOutSingleWindow))
        {
            const int count = (std::min)(static_cast<int>(slot.windows.size()), 9);
            m_submenuHasArcTrack = false;
            if (m_config.windowViewMode == WindowViewMode::TitleColumn)
            {
                m_submenuIsTitleColumn = true;
                m_submenuCardRects = ComputeTitleColumnRects(
                    kCenterDip, kCenterDip, kOverlayDip, baseAngle,
                    geom.ringRadius, geom.iconSize, count);
            }
            else
            {
                m_submenuIsTitleColumn = false;
                const RectD workLocalDip = ComputeWorkAreaLocalDip();
                m_submenuCardRects = ComputePipPreviewCardRects(
                    kCenterDip, kCenterDip, kOverlayDip, baseAngle,
                    geom.outerRadius, m_config.thumbnailScale, count, workLocalDip);
            }

            m_submenuCards.reserve(m_submenuCardRects.size());
            for (size_t i = 0; i < m_submenuCardRects.size(); ++i)
            {
                m_submenuCards.push_back(SubmenuCard{
                    m_submenuCardRects[i], &slot.windows[i], nullptr, 1.0, 1.0, false
                });
            }
        }
        else if (!slot.subItems.empty())
        {
            RingSlot& mutableSlot = m_visibleSlots[static_cast<size_t>(slotIndex)];
            const bool isFolderArc = (slot.kind == SlotKind::Folder);
            const int visibleCount = isFolderArc
                ? (std::min)(static_cast<int>(mutableSlot.subItems.size()), 6)
                : (std::min)(static_cast<int>(mutableSlot.subItems.size()), 12);
            m_folderScrollOffset = 0;
            m_submenuIsTitleColumn = false;
            m_submenuHasArcTrack = true;
            m_submenuArcLayout = ComputeIconArcLayout(
                kCenterDip, kCenterDip, baseAngle, geom.outerRadius,
                visibleCount, geom.iconSize, 12.0, 4.01426, false, isFolderArc);
            m_submenuBaseCardRects = m_submenuArcLayout.rects;
            m_submenuCardRects = m_submenuBaseCardRects;

            m_submenuCards.reserve(m_submenuCardRects.size());
            for (size_t i = 0; i < m_submenuCardRects.size(); ++i)
            {
                RingSlot& sub = mutableSlot.subItems[static_cast<size_t>(m_folderScrollOffset) + i];
                if (!sub.iconBitmap && m_tracker && !sub.pathOrUrl.empty())
                    sub.iconBitmap = m_tracker->GetShellIconBitmap(sub.pathOrUrl);
                m_submenuCards.push_back(SubmenuCard{
                    m_submenuCardRects[i], nullptr, &sub, 1.0, 1.0, false
                });
            }
        }

        if (m_submenuCards.empty())
        {
            ClearSubmenu();
            return;
        }

        m_submenuBaseCardRects = m_submenuCardRects;
        RefreshActiveSubmenuCardRects();
        SyncDwmThumbnails();
        UpdateOverlayHitRegion();
    }

    void RingOverlay::RefreshActiveSubmenuCardRects()
    {
        if (m_submenuBaseCardRects.empty())
            return;
        if (!m_submenuHasArcTrack && !m_submenuIsTitleColumn &&
            !m_submenuCards.empty() && m_submenuCards[0].window != nullptr)
        {
            std::vector<double> scales;
            scales.reserve(m_submenuCards.size());
            for (const auto& c : m_submenuCards)
                scales.push_back(c.currentScale);
            const RingGeometry geom = ActiveGeometry();
            const RectD workLocalDip = ComputeWorkAreaLocalDip();
            m_submenuCardRects = ComputeExpandedPipCardRects(
                m_submenuBaseCardRects, scales, m_selectedSubIndex,
                kCenterDip, kCenterDip, kOverlayDip, geom.outerRadius, workLocalDip);
        }
        else
        {
            m_submenuCardRects = m_submenuBaseCardRects;
        }
        m_submenuBoundsDip = ComputeUnionBounds(m_submenuCardRects);
    }

    void RingOverlay::SyncDwmThumbnails()
    {
        if (!m_isOpen || m_expandedSlotIndex < 0 ||
            m_config.windowViewMode != WindowViewMode::OuterArc ||
            m_submenuIsTitleColumn || m_submenuHasArcTrack)
        {
            m_thumbPool.HideAll();
            for (auto& card : m_submenuCards)
                card.hasLiveThumb = false;
            return;
        }

        const ThemeColors tc = BuildThemeColors();
        const COLORREF thumbBackdrop = tc.isLightText ? RGB(22, 22, 26) : RGB(234, 236, 240);
        const double scale = (std::max)(0.5, m_dpiScale);

        RECT winRc{};
        const int overlayLeftPx = (m_hwnd && GetWindowRect(m_hwnd, &winRc))
            ? winRc.left
            : static_cast<int>(std::llround(m_centerScreenPhysical.x - kCenterDip * scale));
        const int overlayTopPx = (m_hwnd && winRc.right > winRc.left)
            ? winRc.top
            : static_cast<int>(std::llround(m_centerScreenPhysical.y - kCenterDip * scale));

        auto syncOne = [&](size_t i, bool bringToTop) {
            if (i >= m_submenuCards.size() || !m_submenuCards[i].window)
            {
                m_thumbPool.HideCard(i);
                return;
            }
            auto& card = m_submenuCards[i];
            const RectD scaledCard = (i < m_submenuCardRects.size()) ? m_submenuCardRects[i] : card.boundsDip;

            // Place the live DWM thumbnail strictly inside the inset preview viewport
            // below the header bar so it NEVER covers the title, app icon, or top-right X button.
            const PipCardAnatomy anatomy = ComputePipCardAnatomy(scaledCard, false);
            const int pxLeft = overlayLeftPx + static_cast<int>(std::llround(anatomy.thumbViewportRect.left * scale));
            const int pxTop = overlayTopPx + static_cast<int>(std::llround(anatomy.thumbViewportRect.top * scale));
            const int pxW = (std::max)(1, static_cast<int>(std::llround(anatomy.thumbViewportRect.width * scale)));
            const int pxH = (std::max)(1, static_cast<int>(std::llround(anatomy.thumbViewportRect.height * scale)));
            const BYTE alpha = card.window->isMinimized ? static_cast<BYTE>(210) : static_cast<BYTE>(255);

            card.hasLiveThumb = m_thumbPool.ShowCard(
                i, card.window->hwnd, pxLeft, pxTop, pxW, pxH, thumbBackdrop, alpha, bringToTop);
        };

        // Sync non-hovered thumbnails first, then bring the hovered enlarged thumbnail to the front.
        for (size_t i = 0; i < DwmThumbPool::kPoolSize; ++i)
        {
            if (static_cast<int>(i) == m_selectedSubIndex)
                continue;
            syncOne(i, false);
        }
        if (m_selectedSubIndex >= 0 && static_cast<size_t>(m_selectedSubIndex) < DwmThumbPool::kPoolSize)
            syncOne(static_cast<size_t>(m_selectedSubIndex), true);
    }

    void RingOverlay::CloseSubmenuWindowAt(int subIndex)
    {
        if (m_expandedSlotIndex < 0 || m_expandedSlotIndex >= static_cast<int>(m_visibleSlots.size()) ||
            subIndex < 0 || subIndex >= static_cast<int>(m_submenuCards.size()))
        {
            return;
        }
        const WindowEntry* win = m_submenuCards[static_cast<size_t>(subIndex)].window;
        if (!win || !win->hwnd)
            return;

        const HWND targetHwnd = win->hwnd;
        if (IsWindow(targetHwnd))
            PostMessageW(targetHwnd, WM_CLOSE, 0, 0);

        const int slotIdx = m_expandedSlotIndex;
        const std::wstring slotId = m_visibleSlots[static_cast<size_t>(slotIdx)].id;
        auto removeHwndFromSlot = [&](RingSlot& s) {
            s.windows.erase(
                std::remove_if(s.windows.begin(), s.windows.end(),
                    [targetHwnd](const WindowEntry& w) { return w.hwnd == targetHwnd; }),
                s.windows.end());
            if (s.windows.empty())
                s.isFrontmost = false;
        };

        removeHwndFromSlot(m_visibleSlots[static_cast<size_t>(slotIdx)]);
        for (auto& s : m_allSlots)
        {
            if (s.id == slotId)
                removeHwndFromSlot(s);
        }

        const PointD savedOrigin = m_corridorOriginDip;
        ClearSubmenu();

        if (slotIdx < static_cast<int>(m_visibleSlots.size()))
        {
            const RingSlot& updated = m_visibleSlots[static_cast<size_t>(slotIdx)];
            if (updated.ShowsWindowPreview(m_config.fanOutSingleWindow))
            {
                OpenSubmenuForSlot(slotIdx, savedOrigin);
                Render();
                return;
            }
            if (!updated.isPinned && updated.windows.empty())
            {
                m_visibleSlots.erase(m_visibleSlots.begin() + slotIdx);
                if (slotIdx < static_cast<int>(m_slotScales.size()))
                    m_slotScales.erase(m_slotScales.begin() + slotIdx);
                if (slotIdx < static_cast<int>(m_slotSearchMatched.size()))
                    m_slotSearchMatched.erase(m_slotSearchMatched.begin() + slotIdx);
                m_allSlots.erase(
                    std::remove_if(m_allSlots.begin(), m_allSlots.end(),
                        [&slotId](const RingSlot& s) { return !s.isPinned && s.id == slotId && s.windows.empty(); }),
                    m_allSlots.end());
                m_selectedIndex = -1;
            }
        }
        UpdateOverlayHitRegion();
        Render();
    }

    int RingOverlay::HitTestSubmenu(PointD localDip) const noexcept
    {
        if (m_selectedSubIndex >= 0 && static_cast<size_t>(m_selectedSubIndex) < m_submenuCardRects.size())
        {
            if (m_submenuCardRects[static_cast<size_t>(m_selectedSubIndex)].Contains(localDip))
                return m_selectedSubIndex;
        }
        return HitTestRects(localDip, m_submenuCardRects);
    }

    void RingOverlay::UpdatePointer(int physicalX, int physicalY)
    {
        if (!m_isOpen)
            return;
        if ((m_visibleSlots.empty() && m_searchResultSlots.empty()) ||
            m_contextMenuOpen || m_dragActive || m_reorderActive || m_pressKind != PressKind::None)
            return;

        m_hasLastPointer = true;
        m_lastPointerPhysical = POINT{ physicalX, physicalY };
        SyncOverlayClickThrough(&m_lastPointerPhysical);

        const double dx = (physicalX - m_centerScreenPhysical.x) / m_dpiScale;
        const double dy = (physicalY - m_centerScreenPhysical.y) / m_dpiScale;
        const PointD localPt{ kCenterDip + dx, kCenterDip + dy };
        const PointD centerPt{ kCenterDip, kCenterDip };
        const int slotCount = static_cast<int>(m_visibleSlots.size());

        if (m_orbitalOpen)
        {
            const int hitOrb = HitTestOrbitalMenu(localPt, m_orbitalGeom, static_cast<int>(m_orbitalItems.size()));
            const int nextHover = (hitOrb >= 0) ? hitOrb : -1;
            if (nextHover != m_orbitalHoveredIndex)
            {
                m_orbitalHoveredIndex = nextHover;
                Render();
            }
            return;
        }

        if (m_searchMouseLocked)
        {
            if (std::hypot(localPt.x - m_searchMouseAnchorDip.x, localPt.y - m_searchMouseAnchorDip.y) <= kSearchMouseUnlockDip)
                return;
            m_searchMouseLocked = false;
        }

        const RingGeometry geom = ActiveGeometry();
        const double outerReach = m_isLockedOpen ? 12.0 : 48.0;
        RingHoverResult next = ResolveRingHover(
            localPt,
            centerPt,
            slotCount,
            m_config.deadzoneDip,
            geom.ringRadius,
            geom.iconSize,
            m_selectedIndex,
            m_expandedSlotIndex,
            m_corridorOriginDip,
            m_submenuCardRects,
            m_submenuBoundsDip,
            m_submenuIsTitleColumn,
            outerReach);

        int earlyCloseHit = -1;
        if (m_expandedSlotIndex >= 0 && !m_searchArcActive && m_filterQuery.empty())
        {
            for (size_t i = 0; i < m_submenuCards.size(); ++i)
            {
                if (!m_submenuCards[i].window)
                    continue;
                const RectD scaled = (i < m_submenuCardRects.size())
                    ? m_submenuCardRects[i]
                    : m_submenuCards[i].boundsDip;
                if (HitTestPipCloseButton(localPt, scaled, m_submenuIsTitleColumn))
                {
                    earlyCloseHit = static_cast<int>(i);
                    break;
                }
            }
        }
        if (earlyCloseHit >= 0)
        {
            next.selectedSlot = m_expandedSlotIndex;
            next.selectedSubIndex = earlyCloseHit;
            next.keepExistingSubmenu = true;
        }

        const bool allowHoverAnim = IsClientAreaAnimationEnabled();
        auto ensureAnimRunning = [&]() {
            if (allowHoverAnim && !m_animTimerRunning && m_hwnd)
            {
                SetTimer(m_hwnd, kAnimTimerId, kAnimIntervalMs, nullptr);
                m_animTimerRunning = true;
            }
        };

        bool needsRender = false;
        bool needsThumbSync = false;

        if (m_searchArcActive || !m_filterQuery.empty())
        {
            int nextRingIdx = -1;
            int nextSubIdx = -1;
            if (next.selectedSlot == -2 && next.selectedSubIndex >= 0)
            {
                nextSubIdx = next.selectedSubIndex;
            }
            else if (next.selectedSlot >= 0 &&
                     next.selectedSlot < static_cast<int>(m_slotSearchMatched.size()) &&
                     m_slotSearchMatched[static_cast<size_t>(next.selectedSlot)])
            {
                nextRingIdx = next.selectedSlot;
            }

            if (ShouldKeepSearchSelectionOnPointer(nextRingIdx, nextSubIdx))
            {
                if (next.updateCorridorOrigin)
                    m_corridorOriginDip = localPt;
                return;
            }

            if (nextRingIdx != m_selectedIndex || nextSubIdx != m_selectedSubIndex)
            {
                m_selectedIndex = nextRingIdx;
                m_selectedSubIndex = nextSubIdx;
                for (size_t i = 0; i < m_submenuCards.size(); ++i)
                    m_submenuCards[i].targetScale = (static_cast<int>(i) == m_selectedSubIndex) ? 1.18 : 1.0;

                if (!allowHoverAnim)
                {
                    for (size_t i = 0; i < m_slotScales.size(); ++i)
                        m_slotScales[i] = (static_cast<int>(i) == m_selectedIndex) ? kSelectedSlotScale : kIdleSlotScale;
                    for (auto& card : m_submenuCards)
                        card.currentScale = card.targetScale;
                }
                else
                {
                    ensureAnimRunning();
                }
                needsRender = true;
            }
            if (next.updateCorridorOrigin)
                m_corridorOriginDip = localPt;
            m_hoveredCloseSubIndex = -1;
            if (needsRender)
                Render();
            return;
        }

        if (next.selectedSlot != m_selectedIndex)
        {
            m_selectedIndex = next.selectedSlot;
            m_selectedSubIndex = -1;
            m_hoveredCloseSubIndex = -1;

            if (m_selectedIndex >= 0 && SlotHasSubmenuItems(m_visibleSlots[static_cast<size_t>(m_selectedIndex)]))
                OpenSubmenuForSlot(m_selectedIndex, localPt);
            else
                ClearSubmenu();

            if (!allowHoverAnim)
            {
                for (size_t i = 0; i < m_slotScales.size(); ++i)
                    m_slotScales[i] = (static_cast<int>(i) == m_selectedIndex) ? kSelectedSlotScale : kIdleSlotScale;
            }
            else
            {
                ensureAnimRunning();
            }
            needsRender = true;
        }
        else
        {
            if (m_selectedIndex >= 0)
            {
                if (!next.keepExistingSubmenu && m_expandedSlotIndex >= 0)
                {
                    ClearSubmenu();
                    needsRender = true;
                }
                else if (m_expandedSlotIndex != m_selectedIndex &&
                    SlotHasSubmenuItems(m_visibleSlots[static_cast<size_t>(m_selectedIndex)]))
                {
                    OpenSubmenuForSlot(m_selectedIndex, localPt);
                    needsRender = true;
                }
            }
            else if (m_expandedSlotIndex >= 0)
            {
                ClearSubmenu();
                needsRender = true;
            }

            if (next.updateCorridorOrigin)
                m_corridorOriginDip = localPt;

            if (next.selectedSubIndex != m_selectedSubIndex)
            {
                m_selectedSubIndex = next.selectedSubIndex;
                const double pipHoverTarget = ResolveTargetPipHoverScale(
                    m_config.pipHoverZoomEnabled && !m_submenuIsTitleColumn,
                    m_config.pipHoverZoomScale);
                for (size_t i = 0; i < m_submenuCards.size(); ++i)
                {
                    const double hoverScale = m_submenuCards[i].window ? pipHoverTarget : 1.12;
                    m_submenuCards[i].targetScale = (static_cast<int>(i) == m_selectedSubIndex) ? hoverScale : 1.0;
                }
                if (!allowHoverAnim)
                {
                    for (auto& card : m_submenuCards)
                        card.currentScale = card.targetScale;
                    RefreshActiveSubmenuCardRects();
                    UpdateOverlayHitRegion();
                }
                else
                {
                    ensureAnimRunning();
                }
                needsThumbSync = true;
                needsRender = true;
            }
        }

        int nextCloseHover = -1;
        if (m_selectedSubIndex >= 0 && m_selectedSubIndex < static_cast<int>(m_submenuCards.size()))
        {
            const auto& card = m_submenuCards[static_cast<size_t>(m_selectedSubIndex)];
            if (card.window)
            {
                const RectD scaled = (static_cast<size_t>(m_selectedSubIndex) < m_submenuCardRects.size())
                    ? m_submenuCardRects[static_cast<size_t>(m_selectedSubIndex)]
                    : card.boundsDip;
                if (HitTestPipCloseButton(localPt, scaled, m_submenuIsTitleColumn))
                    nextCloseHover = m_selectedSubIndex;
            }
        }
        if (nextCloseHover != m_hoveredCloseSubIndex)
        {
            m_hoveredCloseSubIndex = nextCloseHover;
            needsRender = true;
        }

        if (needsThumbSync)
            SyncDwmThumbnails();
        if (needsRender)
            Render();
    }

    void RingOverlay::HandleScrollWheel(int wheelDelta)
    {
        if (!m_isOpen || (m_visibleSlots.empty() && m_rankedMatches.empty()) || m_contextMenuOpen ||
            m_config.scrollWheelMode == ScrollWheelBehavior::Disabled)
            return;

        if (!m_filterQuery.empty())
        {
            if (m_rankedMatches.empty())
                return;
            const int cnt = static_cast<int>(m_rankedMatches.size());
            m_rankedMatchCursor = StepIndex(m_rankedMatchCursor, cnt, wheelDelta);
            const RankedMatch& m = m_rankedMatches[static_cast<size_t>(m_rankedMatchCursor)];
            if (m.isRingSlot)
            {
                m_selectedIndex = m.index;
                m_selectedSubIndex = -1;
            }
            else
            {
                m_selectedIndex = -1;
                m_selectedSubIndex = m.index;
            }
            for (size_t i = 0; i < m_slotScales.size(); ++i)
                m_slotScales[i] = (static_cast<int>(i) == m_selectedIndex) ? kSelectedSlotScale : kIdleSlotScale;
            for (size_t i = 0; i < m_submenuCards.size(); ++i)
                m_submenuCards[i].currentScale = m_submenuCards[i].targetScale =
                    (static_cast<int>(i) == m_selectedSubIndex) ? 1.18 : 1.0;
            Render();
            return;
        }

        const RingGeometry geom = ActiveGeometry();
        const int slotCount = static_cast<int>(m_visibleSlots.size());

        if (m_expandedSlotIndex >= 0 && !m_submenuCards.empty())
        {
            if (m_expandedSlotIndex < slotCount && m_submenuHasArcTrack && !m_searchArcActive)
            {
                RingSlot& slot = m_visibleSlots[static_cast<size_t>(m_expandedSlotIndex)];
                const int visibleCount = static_cast<int>(m_submenuCards.size());
                if (slot.kind == SlotKind::Folder && static_cast<int>(slot.subItems.size()) > visibleCount)
                {
                    const int nextOffset = StepScrollWindowOffset(
                        m_folderScrollOffset, static_cast<int>(slot.subItems.size()), visibleCount, wheelDelta);
                    if (nextOffset != m_folderScrollOffset)
                    {
                        m_folderScrollOffset = nextOffset;
                        for (int j = 0; j < visibleCount; ++j)
                        {
                            RingSlot& sub = slot.subItems[static_cast<size_t>(m_folderScrollOffset + j)];
                            if (!sub.iconBitmap && m_tracker && !sub.pathOrUrl.empty())
                                sub.iconBitmap = m_tracker->GetShellIconBitmap(sub.pathOrUrl);
                            m_submenuCards[static_cast<size_t>(j)].subSlot = &sub;
                        }
                        Render();
                    }
                    return;
                }
            }
            m_selectedSubIndex = StepIndex(m_selectedSubIndex, static_cast<int>(m_submenuCards.size()), wheelDelta);
            const double pipHoverTarget = ResolveTargetPipHoverScale(
                m_config.pipHoverZoomEnabled && !m_submenuIsTitleColumn,
                m_config.pipHoverZoomScale);
            for (size_t i = 0; i < m_submenuCards.size(); ++i)
            {
                const double hoverScale = m_submenuCards[i].window ? pipHoverTarget : 1.12;
                m_submenuCards[i].currentScale = m_submenuCards[i].targetScale =
                    (static_cast<int>(i) == m_selectedSubIndex) ? hoverScale : 1.0;
            }
            RefreshActiveSubmenuCardRects();
            UpdateOverlayHitRegion();
            SyncDwmThumbnails();
            Render();
            return;
        }

        if (m_config.scrollWheelMode == ScrollWheelBehavior::CycleSubmenuOnly)
        {
            if (m_selectedIndex >= 0 && m_selectedIndex < slotCount &&
                SlotHasSubmenuItems(m_visibleSlots[static_cast<size_t>(m_selectedIndex)]))
            {
                const PointD slotOrigin = GetSlotCenter(kCenterDip, kCenterDip, geom.ringRadius, m_selectedIndex, slotCount);
                OpenSubmenuForSlot(m_selectedIndex, slotOrigin);
                if (!m_submenuCards.empty())
                {
                    m_selectedSubIndex = 0;
                    const double pipHoverTarget = ResolveTargetPipHoverScale(
                        m_config.pipHoverZoomEnabled && !m_submenuIsTitleColumn,
                        m_config.pipHoverZoomScale);
                    m_submenuCards[0].currentScale = m_submenuCards[0].targetScale =
                        m_submenuCards[0].window ? pipHoverTarget : 1.12;
                    RefreshActiveSubmenuCardRects();
                    UpdateOverlayHitRegion();
                    SyncDwmThumbnails();
                }
                Render();
            }
            return;
        }

        m_selectedIndex = StepIndex(m_selectedIndex, slotCount, wheelDelta);
        m_selectedSubIndex = -1;
        for (size_t i = 0; i < m_slotScales.size(); ++i)
            m_slotScales[i] = (static_cast<int>(i) == m_selectedIndex) ? kSelectedSlotScale : kIdleSlotScale;

        if (m_selectedIndex >= 0 && SlotHasSubmenuItems(m_visibleSlots[static_cast<size_t>(m_selectedIndex)]))
        {
            const PointD slotOrigin = GetSlotCenter(kCenterDip, kCenterDip, geom.ringRadius, m_selectedIndex, slotCount);
            OpenSubmenuForSlot(m_selectedIndex, slotOrigin);
        }
        else
            ClearSubmenu();

        Render();
    }

    void RingOverlay::CommitSelectionAndClose()
    {
        const bool shiftHeld = m_config.shiftCenterOnActiveMonitor &&
            ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);

        RingSlot chosenSlotCopy;
        WindowEntry chosenWindowCopy;
        bool hasSlot = false;
        bool hasWindow = false;

        if ((m_expandedSlotIndex >= 0 || m_searchArcActive) && m_selectedSubIndex >= 0 &&
            m_selectedSubIndex < static_cast<int>(m_submenuCards.size()))
        {
            const auto& card = m_submenuCards[static_cast<size_t>(m_selectedSubIndex)];
            if (card.subSlot)
            {
                chosenSlotCopy = *card.subSlot;
                hasSlot = true;
                if (m_searchArcActive && !chosenSlotCopy.windows.empty())
                {
                    chosenWindowCopy = chosenSlotCopy.windows.front();
                    hasWindow = true;
                }
            }
            else if (card.window && m_expandedSlotIndex >= 0)
            {
                chosenSlotCopy = m_visibleSlots[static_cast<size_t>(m_expandedSlotIndex)];
                chosenWindowCopy = *card.window;
                hasSlot = true;
                hasWindow = true;
            }
        }
        else if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_visibleSlots.size()))
        {
            chosenSlotCopy = m_visibleSlots[static_cast<size_t>(m_selectedIndex)];
            hasSlot = true;
            if (!chosenSlotCopy.windows.empty())
            {
                chosenWindowCopy = chosenSlotCopy.windows.front();
                hasWindow = true;
            }
        }

        Dismiss();
        if (hasSlot)
            ActivateSlotOrWindow(&chosenSlotCopy, hasWindow ? &chosenWindowCopy : nullptr, shiftHeld);
    }

    void RingOverlay::ActivateSlotOrWindow(const RingSlot* slot, const WindowEntry* win, bool shiftHeld)
    {
        if (win && win->hwnd && m_tracker)
        {
            const bool isMinimized = IsIconic(win->hwnd) != FALSE;
            const bool isVisible = IsWindowVisible(win->hwnd) != FALSE;
            const bool onTopLayer = (m_config.clickActiveAppToMinimize && !shiftHeld && !isMinimized && isVisible)
                ? m_tracker->IsWindowOnTopLayer(win->hwnd)
                : false;
            if (ResolveRunningWindowClickAction(
                    m_config.clickActiveAppToMinimize, shiftHeld, isMinimized, isVisible, onTopLayer) == SlotClickAction::Minimize)
            {
                WindowTracker::MinimizeWindow(win->hwnd);
                return;
            }
            m_tracker->ActivateWindow(win->hwnd, shiftHeld, m_config.pointerFollow);
            return;
        }
        if (!slot)
            return;
        if (slot->kind == SlotKind::RecycleBin)
        {
            if (m_tracker)
                m_tracker->ArmLaunchForegroundPromotion(3500);
            SlotModel::LaunchPathOrUrl(L"shell:RecycleBinFolder");
            return;
        }
        if (IsWinRingsHostExecutablePath(slot->pathOrUrl) && slot->arguments.empty() && !slot->runAsAdmin &&
            m_callbacks.openSettings)
        {
            if (m_tracker)
                m_tracker->ArmLaunchForegroundPromotion(3500);
            m_callbacks.openSettings();
            return;
        }
        if (!slot->pathOrUrl.empty())
        {
            if (m_tracker)
                m_tracker->ArmLaunchForegroundPromotion(3500);
            SlotModel::LaunchPathOrUrl(slot->pathOrUrl, slot->arguments, slot->runAsAdmin);
        }
    }

    void RingOverlay::AppendFilterChar(wchar_t ch)
    {
        if (!m_isOpen)
            return;
        if (ch == L' ' && m_filterQuery.empty())
            return;
        m_filterQuery.push_back(ch);
        RebuildLayoutAfterFilter();
    }

    void RingOverlay::BackspaceFilter()
    {
        if (!m_isOpen || m_filterQuery.empty())
            return;
        m_filterQuery.pop_back();
        RebuildLayoutAfterFilter();
    }

    void RingOverlay::RebuildLayoutAfterFilter()
    {
        ClearSubmenu();
        m_visibleSlots = m_allSlots;
        m_slotSearchMatched.assign(m_visibleSlots.size(), true);
        m_slotScales.assign(m_visibleSlots.size(), kIdleSlotScale);
        m_rankedMatches.clear();
        m_rankedMatchCursor = -1;

        const std::wstring trimmed = TrimCopyW(m_filterQuery);
        if (trimmed.empty())
        {
            m_searchMouseLocked = false;
            m_selectedIndex = -1;
            m_selectedSubIndex = -1;
            for (size_t i = 0; i < m_slotScales.size(); ++i)
                m_slotScales[i] = kIdleSlotScale;
            Render();
            return;
        }

        std::unordered_set<std::wstring> excludeTargets;
        std::unordered_set<std::wstring> excludeNames;
        auto addExcludeKey = [&](const std::wstring& rawTarget) {
            if (rawTarget.empty())
                return;
            const std::wstring k1 = AppIndex::CanonicalPathKey(rawTarget);
            if (!k1.empty())
                excludeTargets.insert(k1);
            const std::wstring k2 = CanonicalSearchKey(rawTarget);
            if (!k2.empty())
                excludeTargets.insert(k2);
            const std::wstring aumid = ExtractShellAppsFolderAumid(rawTarget);
            if (!aumid.empty())
                excludeTargets.insert(ToLowerFold(aumid));
        };
        auto isTargetExcluded = [&](const std::wstring& rawTarget) -> bool {
            if (rawTarget.empty())
                return false;
            const std::wstring k1 = AppIndex::CanonicalPathKey(rawTarget);
            if (!k1.empty() && excludeTargets.count(k1))
                return true;
            const std::wstring k2 = CanonicalSearchKey(rawTarget);
            return !k2.empty() && excludeTargets.count(k2) != 0;
        };

        for (size_t i = 0; i < m_visibleSlots.size(); ++i)
        {
            const auto& slot = m_visibleSlots[i];
            addExcludeKey(slot.pathOrUrl);
            if (!slot.label.empty())
                excludeNames.insert(ToLowerFold(slot.label));
            for (const auto& alias : slot.searchAliases)
                excludeNames.insert(ToLowerFold(alias));

            const int tier = ScoreSlotAliases(slot.searchAliases, slot.secondarySearchAliases, trimmed);
            const bool matched = (tier >= 0);
            m_slotSearchMatched[i] = matched;
            if (matched)
            {
                m_rankedMatches.push_back(RankedMatch{
                    true, static_cast<int>(i), tier, 0, slot.label.size()
                });
            }
        }

        struct SearchArcCandidate
        {
            RingSlot slot;
            int tier = 99;
            int sourcePriority = 2;
        };
        std::vector<SearchArcCandidate> arcCandidates;
        IWICImagingFactory* wic = m_tracker ? m_tracker->WicFactory() : nullptr;

        {
            struct HiddenPinRef
            {
                const RingProfileConfig* prof = nullptr;
                const PinnedSlotConfig* pin = nullptr;
            };
            std::vector<HiddenPinRef> matchedHidden;
            std::unordered_set<std::wstring> seenHiddenKeys;

            auto scanProfileHiddenPins = [&](const RingProfileConfig* prof) {
                if (!prof)
                    return;
                for (const auto& item : prof->pinnedSlots)
                {
                    if (!item.hiddenFromRing)
                        continue;
                    const std::wstring expanded = SlotModel::ExpandEnv(item.pathOrUrl);
                    const std::wstring k = CanonicalSearchKey(expanded);
                    if (isTargetExcluded(expanded))
                        continue;
                    if (!k.empty() && seenHiddenKeys.count(k))
                        continue;
                    if (!item.label.empty() && excludeNames.count(ToLowerFold(item.label)))
                        continue;

                    std::vector<std::wstring> aliases = BuildBasicSearchAliases(item.label, expanded);
                    if (item.kind == SlotKind::App && m_appIndex && !expanded.empty())
                    {
                        const std::wstring friendly = m_appIndex->FindFriendlyNameForExe(expanded);
                        if (!friendly.empty())
                            aliases.push_back(friendly);
                    }
                    if (ScoreAliases(aliases, trimmed) >= 0)
                    {
                        if (!k.empty())
                            seenHiddenKeys.insert(k);
                        matchedHidden.push_back(HiddenPinRef{ prof, &item });
                    }
                }
            };

            if (const RingProfileConfig* activeProf = m_config.FindProfile(m_activeProfileId))
                scanProfileHiddenPins(activeProf);
            for (const auto& prof : m_config.profiles)
            {
                if (_wcsicmp(prof.id.c_str(), m_activeProfileId.c_str()) != 0)
                    scanProfileHiddenPins(&prof);
            }

            if (!matchedHidden.empty() && m_tracker)
            {
                const auto running = m_tracker->EnumerateGroupedWindows(m_hwnd);
                for (const auto& ref : matchedHidden)
                {
                    RingSlot s = SlotModel::BuildSearchSlot(
                        *ref.pin, running, *m_tracker, wic, m_appIndex, ref.prof->id);
                    const int tier = ScoreSlotAliases(s.searchAliases, s.secondarySearchAliases, trimmed);
                    if (tier < 0)
                        continue;
                    addExcludeKey(s.pathOrUrl);
                    if (!s.label.empty())
                        excludeNames.insert(ToLowerFold(s.label));
                    arcCandidates.push_back(SearchArcCandidate{ std::move(s), tier, 1 });
                }
            }
        }

        if (m_appIndex)
        {
            const auto foundApps = m_appIndex->Search(trimmed, excludeTargets, excludeNames, 9, wic);
            arcCandidates.reserve(arcCandidates.size() + foundApps.size());
            for (size_t j = 0; j < foundApps.size(); ++j)
            {
                const auto& app = foundApps[j];
                RingSlot s;
                s.id = L"sys-" + std::to_wstring(j);
                s.kind = SlotKind::App;
                s.label = app.name;
                s.pathOrUrl = app.launchTarget;
                s.iconBitmap = app.iconBitmap;
                s.isPinned = false;
                s.isHiddenPin = false;

                const int sysTier = ScoreAliases(app.aliases, trimmed);
                arcCandidates.push_back(SearchArcCandidate{
                    std::move(s), (sysTier >= 0 ? sysTier : 3), 2
                });
            }
        }

        std::sort(arcCandidates.begin(), arcCandidates.end(), [](const SearchArcCandidate& a, const SearchArcCandidate& b) {
            const SearchRankKey ka{ a.tier, a.sourcePriority, a.slot.label.size() };
            const SearchRankKey kb{ b.tier, b.sourcePriority, b.slot.label.size() };
            if (CompareSearchRankKey(ka, kb)) return true;
            if (CompareSearchRankKey(kb, ka)) return false;
            return _wcsicmp(a.slot.label.c_str(), b.slot.label.c_str()) < 0;
        });

        const size_t arcLimit = (std::min)(size_t{ 9 }, arcCandidates.size());
        m_searchResultSlots.reserve(arcLimit);
        for (size_t j = 0; j < arcLimit; ++j)
        {
            const size_t idx = m_searchResultSlots.size();
            m_searchResultSlots.push_back(std::move(arcCandidates[j].slot));
            m_rankedMatches.push_back(RankedMatch{
                false, static_cast<int>(idx), arcCandidates[j].tier, arcCandidates[j].sourcePriority,
                m_searchResultSlots[idx].label.size()
            });
        }

        std::sort(m_rankedMatches.begin(), m_rankedMatches.end(), [](const RankedMatch& a, const RankedMatch& b) {
            const SearchRankKey ka{ a.tier, a.sourcePriority, a.nameLen };
            const SearchRankKey kb{ b.tier, b.sourcePriority, b.nameLen };
            if (CompareSearchRankKey(ka, kb)) return true;
            if (CompareSearchRankKey(kb, ka)) return false;
            return false;
        });

        if (!m_searchResultSlots.empty())
        {
            const RingGeometry geom = ActiveGeometry();
            const int sysCount = static_cast<int>(m_searchResultSlots.size());
            m_searchArcActive = true;
            m_expandedSlotIndex = -2;
            m_submenuIsTitleColumn = false;
            m_submenuHasArcTrack = true;
            m_submenuArcLayout = ComputeIconArcLayout(
                kCenterDip, kCenterDip, -kPi * 0.5, geom.outerRadius,
                sysCount, geom.iconSize, 12.0, 4.01426, false);
            m_submenuBaseCardRects = m_submenuArcLayout.rects;
            m_submenuCardRects = m_submenuBaseCardRects;
            m_submenuCards.reserve(m_submenuCardRects.size());
            for (size_t j = 0; j < m_submenuCardRects.size(); ++j)
            {
                m_submenuCards.push_back(SubmenuCard{
                    m_submenuCardRects[j], nullptr, &m_searchResultSlots[j], 1.0, 1.0
                });
            }
            m_submenuBoundsDip = ComputeUnionBounds(m_submenuCardRects);
        }

        if (!m_rankedMatches.empty())
        {
            m_rankedMatchCursor = 0;
            const RankedMatch& best = m_rankedMatches[0];
            if (best.isRingSlot)
            {
                m_selectedIndex = best.index;
                m_selectedSubIndex = -1;
            }
            else
            {
                m_selectedIndex = -1;
                m_selectedSubIndex = best.index;
                if (m_selectedSubIndex >= 0 && m_selectedSubIndex < static_cast<int>(m_submenuCards.size()))
                    m_submenuCards[static_cast<size_t>(m_selectedSubIndex)].targetScale = 1.18;
            }
        }
        else
        {
            m_selectedIndex = -1;
            m_selectedSubIndex = -1;
        }

        m_searchMouseLocked = true;
        POINT anchorScreen{};
        if (m_hasLastPointer)
        {
            anchorScreen = m_lastPointerPhysical;
        }
        else if (GetCursorPos(&anchorScreen))
        {
            m_lastPointerPhysical = anchorScreen;
            m_hasLastPointer = true;
        }
        if (m_hasLastPointer)
        {
            m_searchMouseAnchorDip = {
                kCenterDip + (anchorScreen.x - m_centerScreenPhysical.x) / m_dpiScale,
                kCenterDip + (anchorScreen.y - m_centerScreenPhysical.y) / m_dpiScale
            };
        }
        else
        {
            m_searchMouseAnchorDip = { kCenterDip, kCenterDip };
        }

        if (IsClientAreaAnimationEnabled())
        {
            if (!m_animTimerRunning && m_hwnd)
            {
                SetTimer(m_hwnd, kAnimTimerId, kAnimIntervalMs, nullptr);
                m_animTimerRunning = true;
            }
        }
        else
        {
            for (size_t i = 0; i < m_slotScales.size(); ++i)
                m_slotScales[i] = (static_cast<int>(i) == m_selectedIndex) ? kSelectedSlotScale : kIdleSlotScale;
            for (auto& card : m_submenuCards)
                card.currentScale = card.targetScale;
        }

        Render();
        UpdateOverlayHitRegion();
    }

    void RingOverlay::StepAnimations()
    {
        if (!m_isOpen)
            return;

        bool anyActive = false;
        if (m_openProgress < 1.0)
        {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const double elapsedMs = static_cast<double>(now.QuadPart - m_openStartQpc) * 1000.0 /
                static_cast<double>(m_qpcFreq);
            m_openProgress = (std::min)(1.0, elapsedMs / kOpenDurationMs);
            if (m_openProgress < 1.0)
                anyActive = true;
        }

        for (size_t i = 0; i < m_slotScales.size(); ++i)
        {
            const double target = (static_cast<int>(i) == m_selectedIndex) ? kSelectedSlotScale : kIdleSlotScale;
            const double diff = target - m_slotScales[i];
            if (std::abs(diff) > 0.005)
            {
                m_slotScales[i] += diff * 0.35;
                anyActive = true;
            }
            else
            {
                m_slotScales[i] = target;
            }
        }

        bool subChanged = false;
        for (auto& card : m_submenuCards)
        {
            const double diff = card.targetScale - card.currentScale;
            if (std::abs(diff) > 0.005)
            {
                card.currentScale += diff * 0.35;
                anyActive = true;
                subChanged = true;
            }
            else if (std::abs(diff) > 1e-6)
            {
                card.currentScale = card.targetScale;
                subChanged = true;
            }
        }

        const double orbitalTarget = m_orbitalOpen ? 1.0 : 0.0;
        const double orbitalDiff = orbitalTarget - m_orbitalProgress;
        if (std::abs(orbitalDiff) > 0.005)
        {
            m_orbitalProgress += orbitalDiff * 0.42;
            anyActive = true;
        }
        else if (std::abs(orbitalDiff) > 1e-6)
        {
            m_orbitalProgress = orbitalTarget;
            if (!m_orbitalOpen)
            {
                m_orbitalSlotIndex = -1;
                m_orbitalClosingSlotIndex = -1;
                m_orbitalItems.clear();
            }
        }

        if (subChanged)
        {
            RefreshActiveSubmenuCardRects();
            SyncDwmThumbnails();
            UpdateOverlayHitRegion();
        }

        if (m_dragActive && m_springSlotIndex >= 0 && !m_springTriggered &&
            m_springSlotIndex < static_cast<int>(m_visibleSlots.size()))
        {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const double elapsedMs = static_cast<double>(now.QuadPart - m_springHoverStartQpc) * 1000.0 /
                static_cast<double>(m_qpcFreq);
            const SpringHoverEval ev = EvaluateSpringHover(elapsedMs);
            m_springPulseScale = ev.scaleMultiplier;
            anyActive = true;
            if (ev.shouldActivate)
            {
                m_springTriggered = true;
                TriggerSpringLoadForSlot(m_springSlotIndex);
                return;
            }
        }
        else
        {
            m_springPulseScale = 1.0;
        }

        Render();

        if (!anyActive && m_animTimerRunning)
        {
            KillTimer(m_hwnd, kAnimTimerId);
            m_animTimerRunning = false;
        }
    }

    std::wstring RingOverlay::BuildFilterSummary() const
    {
        if (m_orbitalOpen)
        {
            if (m_orbitalHoveredIndex >= 0 && m_orbitalHoveredIndex < static_cast<int>(m_orbitalItems.size()))
                return m_orbitalItems[static_cast<size_t>(m_orbitalHoveredIndex)].label;
            return m_orbitalTargetSlot.label;
        }
        if (m_reorderActive && m_reorderCurrentIndex >= 0 &&
            m_reorderCurrentIndex < static_cast<int>(m_visibleSlots.size()))
        {
            return (m_reorderWasUnpinned ? L"Pin & Move: " : L"Move: ") +
                m_visibleSlots[static_cast<size_t>(m_reorderCurrentIndex)].label;
        }
        if (m_dragActive)
        {
            if (m_dragOverCenter)
                return L"Pin to Ring";
            if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_visibleSlots.size()))
            {
                const auto& slot = m_visibleSlots[static_cast<size_t>(m_selectedIndex)];
                if (slot.kind == SlotKind::RecycleBin)
                    return L"Delete";
                return slot.label;
            }
            return {};
        }
        if (m_selectedSubIndex >= 0 && m_selectedSubIndex < static_cast<int>(m_submenuCards.size()))
        {
            const auto& card = m_submenuCards[static_cast<size_t>(m_selectedSubIndex)];
            if (card.window) return card.window->title;
            if (card.subSlot) return card.subSlot->label;
        }
        if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_visibleSlots.size()))
            return m_visibleSlots[static_cast<size_t>(m_selectedIndex)].label;
        if (!m_filterQuery.empty() && m_rankedMatches.empty())
            return L"No matches";
        return {};
    }

    Microsoft::WRL::ComPtr<ID2D1Geometry> RingOverlay::BuildAnnulusGeometry(float outerR, float holeR) const
    {
        if (!m_d2dFactory)
            return nullptr;

        const D2D1_POINT_2F centerPt = D2D1::Point2F(static_cast<float>(kCenterDip), static_cast<float>(kCenterDip));
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> annulus;
        if (FAILED(m_d2dFactory->CreatePathGeometry(annulus.GetAddressOf())) || !annulus)
            return nullptr;
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(annulus->Open(sink.GetAddressOf())) || !sink)
            return nullptr;

        sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
        sink->BeginFigure(D2D1::Point2F(centerPt.x + outerR, centerPt.y), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(centerPt.x - outerR, centerPt.y),
            D2D1::SizeF(outerR, outerR), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(centerPt.x + outerR, centerPt.y),
            D2D1::SizeF(outerR, outerR), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);

        sink->BeginFigure(D2D1::Point2F(centerPt.x + holeR, centerPt.y), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(centerPt.x - holeR, centerPt.y),
            D2D1::SizeF(holeR, holeR), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(centerPt.x + holeR, centerPt.y),
            D2D1::SizeF(holeR, holeR), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        return annulus;
    }

    Microsoft::WRL::ComPtr<ID2D1Geometry> RingOverlay::BuildCurvedArcGeometry(
        const IconArcLayout& arc, float radialOffsetDip) const
    {
        if (!m_d2dFactory || arc.rects.empty())
            return nullptr;

        const float halfW = (std::max)(1.0f, static_cast<float>(arc.trackWidthDip * 0.5) + radialOffsetDip);

        if (arc.rects.size() == 1)
        {
            const float cx = static_cast<float>(arc.rects[0].left + arc.rects[0].width * 0.5);
            const float cy = static_cast<float>(arc.rects[0].top + arc.rects[0].height * 0.5);
            Microsoft::WRL::ComPtr<ID2D1EllipseGeometry> eg;
            if (SUCCEEDED(m_d2dFactory->CreateEllipseGeometry(
                D2D1::Ellipse(D2D1::Point2F(cx, cy), halfW, halfW), eg.GetAddressOf())))
                return eg;
            return nullptr;
        }

        double span = arc.endAngleRad - arc.startAngleRad;
        if (span <= 0.001)
            return nullptr;
        if (span >= kTwoPi - 0.05)
            span = kTwoPi - 0.05;

        // Exact analytical concentric capsule-arc (4 true circular ArcSegments, zero Widen() faceting):
        // outer arc (rOut) -> semicircular end cap (halfW) -> inner arc (rIn) -> semicircular start cap (halfW).
        const float centerXY = static_cast<float>(kCenterDip);
        const float rCenter = static_cast<float>(arc.arcRadius);
        const float rOut = rCenter + halfW;
        const float rIn = (std::max)(1.0f, rCenter - halfW);
        const double a0 = arc.startAngleRad;
        const double a1 = a0 + span;

        const float c0 = static_cast<float>(std::cos(a0));
        const float s0 = static_cast<float>(std::sin(a0));
        const float c1 = static_cast<float>(std::cos(a1));
        const float s1 = static_cast<float>(std::sin(a1));

        const D2D1_POINT_2F pOut0{ centerXY + rOut * c0, centerXY + rOut * s0 };
        const D2D1_POINT_2F pOut1{ centerXY + rOut * c1, centerXY + rOut * s1 };
        const D2D1_POINT_2F pIn1{ centerXY + rIn * c1, centerXY + rIn * s1 };
        const D2D1_POINT_2F pIn0{ centerXY + rIn * c0, centerXY + rIn * s0 };
        const D2D1_ARC_SIZE mainArcSize = (span > kPi) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;

        Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
        if (FAILED(m_d2dFactory->CreatePathGeometry(geo.GetAddressOf())) || !geo)
            return nullptr;
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geo->Open(sink.GetAddressOf())) || !sink)
            return nullptr;

        sink->BeginFigure(pOut0, D2D1_FIGURE_BEGIN_FILLED);
        // 1. Outer concentric circular arc (parallel to main ring)
        sink->AddArc(D2D1::ArcSegment(
            pOut1, D2D1::SizeF(rOut, rOut), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, mainArcSize));
        // 2. Exact semicircular end cap at a1 (sweeps outward clockwise)
        sink->AddArc(D2D1::ArcSegment(
            pIn1, D2D1::SizeF(halfW, halfW), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        // 3. Inner concentric circular arc (parallel to main ring)
        sink->AddArc(D2D1::ArcSegment(
            pIn0, D2D1::SizeF(rIn, rIn), 0.0f, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, mainArcSize));
        // 4. Exact semicircular start cap at a0 (sweeps outward clockwise)
        sink->AddArc(D2D1::ArcSegment(
            pOut0, D2D1::SizeF(halfW, halfW), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        if (FAILED(sink->Close()))
            return nullptr;
        return geo;
    }

    void RingOverlay::DrawCurvedArcTrack(
        ID2D1Geometry* arcGeo, const IconArcLayout& arc, const ThemeColors& tc,
        float dpiScale, bool paintFill, bool paintNoise)
    {
        if (!m_d2dContext || !arcGeo || arc.rects.empty())
            return;

        const float safeDpi = (std::max)(0.5f, dpiScale);
        const float onePx = 1.0f / safeDpi;

        auto mkBrush = [&](D2D1_COLOR_F col) {
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> b;
            m_d2dContext->CreateSolidColorBrush(col, b.GetAddressOf());
            return b;
        };

        if (paintFill)
        {
            if (auto b = mkBrush(tc.ringFill))
                m_d2dContext->FillGeometry(arcGeo, b.Get());
        }
        if (paintNoise && m_noiseBrush && tc.noiseOpacity > 0.002f)
            m_d2dContext->FillGeometry(arcGeo, m_noiseBrush.Get());

        // Flush 3D glass bevel centered directly on the exact arc boundary.
        D2D1_RECT_F bounds{};
        if (SUCCEEDED(arcGeo->GetBounds(nullptr, &bounds)) && bounds.bottom > bounds.top + 1.0f)
        {
            D2D1_GRADIENT_STOP stops[3] = {
                { 0.0f, tc.outerBezelTop },
                { 0.52f, tc.outerBezelMid },
                { 1.0f, tc.outerBezelBot }
            };
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> gsc;
            Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> lgb;
            const float midX = (bounds.left + bounds.right) * 0.5f;
            if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(stops, 3, gsc.GetAddressOf())) &&
                SUCCEEDED(m_d2dContext->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(midX, bounds.top), D2D1::Point2F(midX, bounds.bottom)),
                    gsc.Get(), lgb.GetAddressOf())) && lgb)
            {
                m_d2dContext->DrawGeometry(arcGeo, lgb.Get(), onePx);
            }
        }
    }

    void RingOverlay::Render()
    {
        if (!m_d2dContext || !m_targetBitmap || !m_swapChain)
            return;

        const SwitcherConfig effCfg = ResolveEffectiveConfigForSystem(m_config);
        SyncBackdropBackend(effCfg.surfaceTexture, effCfg);
        const ThemeColors tc = ComputeRingMaterial(effCfg, m_dpiScale);
        const bool acrylicActive = !effCfg.disableRingBlur &&
            (m_activeBackend == ActiveBackdropBackend::TaskbarComposition) &&
            m_acrylicBackdrop.IsActive() && m_maskSwapChain && m_maskTargetBitmap;
        const bool hasLiveBackdrop = acrylicActive;
        if (acrylicActive)
        {
            AcrylicMaterialParams p = AcrylicParamsFromMaterial(tc);
            p.blurSigma *= static_cast<float>((std::max)(1.0, m_dpiScale));
            m_acrylicBackdrop.UpdateMaterial(p);
        }

        const RingGeometry geom = ActiveGeometry();
        const float dpiScale = static_cast<float>(m_dpiScale);
        const double easedOpen = EaseOutCubic(m_openProgress);
        const float openScale = static_cast<float>(0.86 + 0.14 * easedOpen);

        D2D1::Matrix3x2F transform = D2D1::Matrix3x2F::Scale(dpiScale, dpiScale);
        if (openScale < 0.999f)
        {
            transform = D2D1::Matrix3x2F::Scale(openScale, openScale,
                D2D1::Point2F(static_cast<float>(kCenterDip), static_cast<float>(kCenterDip))) * transform;
        }

        const float outerR = static_cast<float>(geom.outerRadius);
        const float holeR = static_cast<float>(geom.holeRadius);
        const D2D1_POINT_2F centerPt = D2D1::Point2F(static_cast<float>(kCenterDip), static_cast<float>(kCenterDip));

        Microsoft::WRL::ComPtr<ID2D1Geometry> annulusGeo = BuildAnnulusGeometry(outerR, holeR);
        Microsoft::WRL::ComPtr<ID2D1Geometry> curvedArcGeo;
        if ((m_expandedSlotIndex >= 0 || m_searchArcActive) && !m_submenuCards.empty() && m_submenuHasArcTrack)
            curvedArcGeo = BuildCurvedArcGeometry(m_submenuArcLayout);

        auto measureTextWidth = [&](const std::wstring& txt, IDWriteTextFormat* fmt, float maxW) -> float {
            if (txt.empty() || !fmt || !m_dwriteFactory)
                return 0.0f;
            Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(
                txt.c_str(), static_cast<UINT32>(txt.size()), fmt, maxW, 32.0f, layout.GetAddressOf())) && layout)
            {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(layout->GetMetrics(&tm)))
                    return tm.widthIncludingTrailingWhitespace;
            }
            return static_cast<float>(txt.size()) * 7.5f;
        };

        const bool hasQuery = !m_filterQuery.empty();
        D2D1_ROUNDED_RECT searchPill{};
        if (hasQuery)
        {
            constexpr float kSearchH = 26.0f;
            constexpr float kSearchR = 13.0f;
            const float maxSearchW = (std::max)(110.0f, holeR * 1.78f);
            const float queryW = measureTextWidth(m_filterQuery, m_searchFormat.Get(), maxSearchW - 44.0f);
            const float searchW = (std::clamp)(queryW + 46.0f, 96.0f, maxSearchW);
            const float searchBottom = (std::min)(centerPt.y - holeR * 0.42f, centerPt.y - 6.0f);
            const float searchTop = searchBottom - kSearchH;
            searchPill = D2D1::RoundedRect(
                D2D1::RectF(centerPt.x - searchW * 0.5f, searchTop, centerPt.x + searchW * 0.5f, searchBottom),
                kSearchR, kSearchR);
        }

        const std::wstring summary = BuildFilterSummary();
        const bool hasSummary = !summary.empty();
        D2D1_ROUNDED_RECT centerPill{};
        if (hasSummary)
        {
            const float maxPillW = (std::max)(110.0f, holeR * 1.72f);
            const float textW = measureTextWidth(summary, m_titleFormat.Get(), maxPillW - 26.0f);
            const float cw = (std::clamp)(textW + 28.0f, 68.0f, maxPillW);
            const float ch = 28.0f;
            const float cy = centerPt.y + (hasQuery ? 15.0f : 0.0f);
            centerPill = D2D1::RoundedRect(
                D2D1::RectF(centerPt.x - cw * 0.5f, cy - ch * 0.5f, centerPt.x + cw * 0.5f, cy + ch * 0.5f),
                14.0f, 14.0f);
        }
        m_lastHasSearchPill = hasQuery;
        m_lastSearchPillRectDip = hasQuery ? searchPill.rect : D2D1::RectF();
        m_lastHasCenterPill = hasSummary;
        m_lastCenterPillRectDip = hasSummary ? centerPill.rect : D2D1::RectF();
        if (m_isOpen)
            UpdateOverlayHitRegion();

        // Pass A (when Windows::UI::Composition HostBackdrop acrylic is active): render antialiased alpha mask.
        if (acrylicActive)
        {
            m_d2dContext->SetTarget(m_maskTargetBitmap.Get());
            m_d2dContext->BeginDraw();
            m_d2dContext->Clear(D2D1::ColorF(0, 0, 0, 0));
            m_d2dContext->SetTransform(transform);

            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> maskBrush;
            m_d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), maskBrush.GetAddressOf());
            if (maskBrush)
            {
                if (annulusGeo)
                    m_d2dContext->FillGeometry(annulusGeo.Get(), maskBrush.Get());
                if (curvedArcGeo)
                    m_d2dContext->FillGeometry(curvedArcGeo.Get(), maskBrush.Get());

                if ((m_expandedSlotIndex >= 0 || m_searchArcActive) && !m_submenuCards.empty())
                {
                    for (size_t i = 0; i < m_submenuCards.size(); ++i)
                    {
                        if (!m_submenuCards[i].window)
                            continue;
                        const RectD& rc = (i < m_submenuCardRects.size()) ? m_submenuCardRects[i] : m_submenuCards[i].boundsDip;
                        const float cr = m_submenuIsTitleColumn ? 8.0f : 10.0f;
                        m_d2dContext->FillRoundedRectangle(
                            D2D1::RoundedRect(D2D1::RectF(
                                static_cast<float>(rc.left), static_cast<float>(rc.top),
                                static_cast<float>(rc.Right()), static_cast<float>(rc.Bottom())), cr, cr),
                            maskBrush.Get());
                    }
                }

                if (hasQuery)
                    m_d2dContext->FillRoundedRectangle(searchPill, maskBrush.Get());
                if (hasSummary)
                    m_d2dContext->FillRoundedRectangle(centerPill, maskBrush.Get());
                if (m_orbitalOpen && !m_orbitalItems.empty())
                {
                    const D2D1_POINT_2F orbCenter{
                        static_cast<float>(m_orbitalGeom.centerDip.x),
                        static_cast<float>(m_orbitalGeom.centerDip.y)
                    };
                    const float orbInnerR = static_cast<float>(m_orbitalGeom.haloInnerRadiusDip);
                    const float orbOuterR = static_cast<float>(m_orbitalGeom.haloOuterRadiusDip);
                    const float orbMidR = (orbInnerR + orbOuterR) * 0.5f;
                    const float orbBandW = orbOuterR - orbInnerR;
                    m_d2dContext->DrawEllipse(D2D1::Ellipse(orbCenter, orbMidR, orbMidR), maskBrush.Get(), orbBandW);
                }
            }

            const HRESULT maskEndHr = m_d2dContext->EndDraw();
            m_d2dContext->SetTarget(nullptr);
            if (maskEndHr == D2DERR_RECREATE_TARGET)
            {
                ReleaseGraphicsDevices();
                CreateGraphicsDevices();
                return;
            }
            m_maskSwapChain->Present(0, 0);
        }

        // Pass B: Foreground content (hairline rims, icons, running dots, hover reveal, magnifier, typography).
        EnsureNoiseBrush();
        const bool useNoise = (!effCfg.disableRingBlur && m_noiseBrush != nullptr && tc.noiseOpacity > 0.002f);
        if (useNoise)
            m_noiseBrush->SetOpacity(tc.noiseOpacity);

        m_d2dContext->SetTarget(m_targetBitmap.Get());
        m_d2dContext->BeginDraw();
        m_d2dContext->Clear(D2D1::ColorF(0, 0, 0, 0));
        m_d2dContext->SetTransform(transform);

        auto mkBrush = [&](D2D1_COLOR_F col) {
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> b;
            m_d2dContext->CreateSolidColorBrush(col, b.GetAddressOf());
            return b;
        };

        // 1. Single Hollow Annulus Backdrop (in fallback/matte mode) + silky antialiased 3D glass rims
        if (!hasLiveBackdrop && annulusGeo)
        {
            if (auto b = mkBrush(tc.ringFill))
                m_d2dContext->FillGeometry(annulusGeo.Get(), b.Get());
        }
        if (useNoise && annulusGeo)
            m_d2dContext->FillGeometry(annulusGeo.Get(), m_noiseBrush.Get());

        // Antialiased 1-physical-pixel 3D glass bevels centered flush on outerR and holeR
        const float onePx = 1.0f / (std::max)(0.5f, dpiScale);

        auto makeRimGradient = [&](float yTop, float yBot, D2D1_COLOR_F cTop, D2D1_COLOR_F cMid, D2D1_COLOR_F cBot) {
            Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> lgb;
            D2D1_GRADIENT_STOP stops[3] = {
                { 0.0f, cTop },
                { 0.52f, cMid },
                { 1.0f, cBot }
            };
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> gsc;
            if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(stops, 3, gsc.GetAddressOf())))
            {
                m_d2dContext->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(centerPt.x, yTop), D2D1::Point2F(centerPt.x, yBot)),
                    gsc.Get(), lgb.GetAddressOf());
            }
            return lgb;
        };

        if (auto outerGrad = makeRimGradient(centerPt.y - outerR, centerPt.y + outerR,
            tc.outerBezelTop, tc.outerBezelMid, tc.outerBezelBot))
        {
            m_d2dContext->DrawEllipse(
                D2D1::Ellipse(centerPt, outerR, outerR),
                outerGrad.Get(), onePx);
        }

        // Optically recessed inner bevel centered flush on holeR
        if (auto innerGrad = makeRimGradient(centerPt.y - holeR, centerPt.y + holeR,
            tc.innerBezelTop, tc.innerBezelMid, tc.innerBezelBot))
        {
            m_d2dContext->DrawEllipse(
                D2D1::Ellipse(centerPt, holeR, holeR),
                innerGrad.Get(), onePx);
        }

        // 1b. Selection Indicator (SectorWedge / PointerLine) styled with tc.accent
        const int slotCount = static_cast<int>(m_visibleSlots.size());
        if (m_selectedIndex >= 0 && m_selectedIndex < slotCount &&
            effCfg.selectionIndicator != SelectionIndicatorStyle::GlowOnly)
        {
            const double selAngle = GetSlotAngle(m_selectedIndex, slotCount);
            const double halfAngle = kPi / static_cast<double>((std::max)(slotCount, 4));
            if (effCfg.selectionIndicator == SelectionIndicatorStyle::SectorWedge && m_d2dFactory)
            {
                const double a0 = selAngle - halfAngle;
                const double a1 = selAngle + halfAngle;
                const double span = a1 - a0;
                const float rOut = outerR - 1.0f;
                const float rIn = holeR + 1.0f;
                auto ptAt = [&](float r, double ang) -> D2D1_POINT_2F {
                    return D2D1::Point2F(
                        centerPt.x + r * static_cast<float>(std::cos(ang)),
                        centerPt.y + r * static_cast<float>(std::sin(ang)));
                };

                Microsoft::WRL::ComPtr<ID2D1PathGeometry> wedgeGeo;
                if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(wedgeGeo.GetAddressOf())) && wedgeGeo)
                {
                    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(wedgeGeo->Open(sink.GetAddressOf())) && sink)
                    {
                        const D2D1_ARC_SIZE arcSz = (span > kPi) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
                        sink->BeginFigure(ptAt(rOut, a0), D2D1_FIGURE_BEGIN_FILLED);
                        sink->AddArc(D2D1::ArcSegment(ptAt(rOut, a1), D2D1::SizeF(rOut, rOut),
                            0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, arcSz));
                        sink->AddLine(ptAt(rIn, a1));
                        sink->AddArc(D2D1::ArcSegment(ptAt(rIn, a0), D2D1::SizeF(rIn, rIn),
                            0.0f, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, arcSz));
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sink->Close();

                        D2D1_COLOR_F fillCol = tc.accent;
                        fillCol.a = 0.24f;
                        if (auto fb = mkBrush(fillCol))
                            m_d2dContext->FillGeometry(wedgeGeo.Get(), fb.Get());
                    }
                }

                auto strokeArc = [&](float r, double startAng, double endAng, float width, float alpha) {
                    Microsoft::WRL::ComPtr<ID2D1PathGeometry> arcGeo;
                    if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(arcGeo.GetAddressOf())) && arcGeo)
                    {
                        Microsoft::WRL::ComPtr<ID2D1GeometrySink> arcSink;
                        if (SUCCEEDED(arcGeo->Open(arcSink.GetAddressOf())) && arcSink)
                        {
                            const D2D1_ARC_SIZE arcSz = ((endAng - startAng) > kPi) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
                            arcSink->BeginFigure(ptAt(r, startAng), D2D1_FIGURE_BEGIN_HOLLOW);
                            arcSink->AddArc(D2D1::ArcSegment(ptAt(r, endAng), D2D1::SizeF(r, r),
                                0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, arcSz));
                            arcSink->EndFigure(D2D1_FIGURE_END_OPEN);
                            arcSink->Close();

                            D2D1_COLOR_F scCol = tc.accent;
                            scCol.a = alpha;
                            if (auto sb = mkBrush(scCol))
                                m_d2dContext->DrawGeometry(arcGeo.Get(), sb.Get(), width);
                        }
                    }
                };
                strokeArc(rOut, a0, a1, 1.8f, 0.92f);
                strokeArc(rIn, a0, a1, 1.2f, 0.65f);
            }
            else if (effCfg.selectionIndicator == SelectionIndicatorStyle::PointerLine && m_d2dFactory)
            {
                const float c = static_cast<float>(std::cos(selAngle));
                const float s = static_cast<float>(std::sin(selAngle));
                const float rLineStart = holeR + 2.0f;
                const float rLineEnd = (std::max)(rLineStart + 4.0f, static_cast<float>(geom.ringRadius - geom.iconSize * 0.56));
                D2D1_COLOR_F lineCol = tc.accent;
                lineCol.a = 0.92f;
                if (auto lb = mkBrush(lineCol))
                {
                    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> capStyle;
                    D2D1_STROKE_STYLE_PROPERTIES ssp = D2D1::StrokeStyleProperties(
                        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND);
                    m_d2dFactory->CreateStrokeStyle(ssp, nullptr, 0, capStyle.GetAddressOf());
                    m_d2dContext->DrawLine(
                        D2D1::Point2F(centerPt.x + rLineStart * c, centerPt.y + rLineStart * s),
                        D2D1::Point2F(centerPt.x + rLineEnd * c, centerPt.y + rLineEnd * s),
                        lb.Get(), 2.2f, capStyle.Get());
                }
            }
        }

        // 2. Slot icons, running dots, selection circle & count badge
        const bool searchFiltering = !m_filterQuery.empty();
        const int animOrbitalIdx = m_orbitalOpen ? m_orbitalSlotIndex : m_orbitalClosingSlotIndex;
        const bool hasOrbitalShift = (animOrbitalIdx >= 0 && m_orbitalProgress > 0.001);
        for (int pass = 0; pass < 2; ++pass)
        {
            for (int i = 0; i < slotCount; ++i)
            {
                const bool selected = (i == m_selectedIndex);
                if ((pass == 0 && selected) || (pass == 1 && !selected))
                    continue;

                const RingSlot& slot = m_visibleSlots[static_cast<size_t>(i)];
                const bool matchedInSearch = !searchFiltering ||
                    (i < static_cast<int>(m_slotSearchMatched.size()) && m_slotSearchMatched[static_cast<size_t>(i)]);
                float dimAlpha = matchedInSearch ? 1.0f : 0.22f;

                double angle = GetSlotAngle(i, slotCount);
                if (hasOrbitalShift)
                {
                    angle += ComputeOrbitalSlotAngleOffsetRad(i, animOrbitalIdx, slotCount, m_orbitalProgress);
                    if (i != animOrbitalIdx)
                        dimAlpha *= (1.0f - 0.35f * static_cast<float>(m_orbitalProgress));
                }
                const PointD pos{
                    kCenterDip + geom.ringRadius * std::cos(angle),
                    kCenterDip + geom.ringRadius * std::sin(angle)
                };
                float scale = static_cast<float>(i < static_cast<int>(m_slotScales.size())
                    ? m_slotScales[static_cast<size_t>(i)] : kIdleSlotScale);
                if (hasOrbitalShift && i == animOrbitalIdx)
                    scale = static_cast<float>(ComputeOrbitalTargetIconScale(scale, m_orbitalProgress));
                if (m_dragActive && i == m_springSlotIndex)
                    scale *= static_cast<float>(m_springPulseScale);
                float haloR = static_cast<float>(geom.iconSize * 0.72) * (scale / static_cast<float>(kSelectedSlotScale));
                if (hasOrbitalShift && i == animOrbitalIdx)
                {
                    const float targetHaloR = static_cast<float>(m_orbitalGeom.haloInnerRadiusDip);
                    haloR = haloR + (targetHaloR - haloR) * static_cast<float>(m_orbitalProgress);
                }
                const D2D1_POINT_2F sc{ static_cast<float>(pos.x), static_cast<float>(pos.y) };

                if (m_reorderActive && i == m_reorderCurrentIndex)
                {
                    const float slotR = static_cast<float>(geom.iconSize * 0.56);
                    D2D1_COLOR_F slotFill = tc.accent;
                    slotFill.a = 0.14f;
                    if (auto fb = mkBrush(slotFill))
                        m_d2dContext->FillEllipse(D2D1::Ellipse(sc, slotR, slotR), fb.Get());
                    if (auto sb = mkBrush(tc.accent))
                        m_d2dContext->DrawEllipse(D2D1::Ellipse(sc, slotR, slotR), sb.Get(), 1.4f);
                    continue;
                }

                if (slot.IsRunning())
                {
                    const D2D1_POINT_2F dotPt{
                        centerPt.x + static_cast<float>(geom.runningDotRadius * std::cos(angle)),
                        centerPt.y + static_cast<float>(geom.runningDotRadius * std::sin(angle))
                    };
                    const float dotR = slot.isFrontmost ? 2.4f : 1.7f;
                    D2D1_COLOR_F dotCol = tc.textColor;
                    dotCol.a = (slot.isFrontmost ? 1.0f : 0.60f) * dimAlpha;
                    if (auto b = mkBrush(dotCol))
                        m_d2dContext->FillEllipse(D2D1::Ellipse(dotPt, dotR, dotR), b.Get());
                }

                // Selection circle + subtle Fluent radial glow strictly on the hovered/selected icon
                if (selected)
                {
                    D2D1_COLOR_F g0 = tc.hoverRevealColor; g0.a = 0.32f;
                    D2D1_COLOR_F g1 = tc.hoverRevealColor; g1.a = 0.0f;
                    D2D1_GRADIENT_STOP stops[2] = { { 0.0f, g0 }, { 1.0f, g1 } };
                    Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> gsc;
                    if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(stops, 2, gsc.GetAddressOf())))
                    {
                        Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> glow;
                        const float gr = haloR * 1.48f;
                        if (SUCCEEDED(m_d2dContext->CreateRadialGradientBrush(
                            D2D1::RadialGradientBrushProperties(sc, D2D1::Point2F(0, 0), gr, gr), gsc.Get(), glow.GetAddressOf())))
                        {
                            m_d2dContext->FillEllipse(D2D1::Ellipse(sc, gr, gr), glow.Get());
                        }
                    }

                    if (auto b = mkBrush(tc.slotSelectedFill))
                        m_d2dContext->FillEllipse(D2D1::Ellipse(sc, haloR, haloR), b.Get());
                    if (auto b = mkBrush(tc.hoverRim))
                        m_d2dContext->DrawEllipse(D2D1::Ellipse(sc, haloR, haloR), b.Get(), tc.hairlineWidth);
                }

                const float iconAlpha = selected ? 1.0f : dimAlpha;
                if (slot.iconBitmap)
                {
                    if (auto bmp = GetOrCreateD2DBitmap(slot.iconBitmap.Get()))
                    {
                        const float targetScale = static_cast<float>(selected ? kSelectedSlotScale : kIdleSlotScale);
                        const bool settled = (openScale >= 0.999f) &&
                            (std::abs(scale - targetScale) < 0.006f) &&
                            !(m_dragActive && i == m_springSlotIndex);
                        const float iconSizeDip = static_cast<float>(geom.iconSize * 0.92) * scale;
                        const IconRectF ir = ComputeCrispIconDestRectDip(sc.x, sc.y, iconSizeDip, dpiScale, settled);
                        const D2D1_RECT_F dst = D2D1::RectF(ir.left, ir.top, ir.right, ir.bottom);
                        m_d2dContext->DrawBitmap(
                            bmp.Get(), &dst, iconAlpha, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr);
                    }
                }
                else if (m_glyphFormat)
                {
                    std::wstring glyph = L"?";
                    if (slot.kind == SlotKind::RecycleBin) glyph = L"RB";
                    else if (slot.kind == SlotKind::Collection) glyph = L"COL";
                    else if (slot.kind == SlotKind::Website) glyph = L"WEB";
                    else if (!slot.label.empty()) glyph = std::wstring(1, static_cast<wchar_t>(towupper(slot.label[0])));

                    D2D1_COLOR_F gc = tc.textColor;
                    gc.a *= iconAlpha;
                    if (auto b = mkBrush(gc))
                    {
                        const D2D1_RECT_F tr = D2D1::RectF(sc.x - haloR, sc.y - haloR, sc.x + haloR, sc.y + haloR);
                        m_d2dContext->DrawTextW(glyph.c_str(), static_cast<UINT32>(glyph.size()), m_glyphFormat.Get(), tr, b.Get());
                    }
                }

                if (slot.kind == SlotKind::App && slot.windows.size() > 1 && m_smallFormat)
                {
                    const float badgeDist = static_cast<float>(geom.iconSize * 0.46) * scale;
                    const D2D1_POINT_2F bc{ sc.x + badgeDist, sc.y - badgeDist };
                    D2D1_COLOR_F badgeBg = tc.accent;
                    badgeBg.a *= dimAlpha;
                    if (auto b = mkBrush(badgeBg))
                        m_d2dContext->FillEllipse(D2D1::Ellipse(bc, 8.5f, 8.5f), b.Get());
                    D2D1_COLOR_F countCol = Argb(255, 255, 255, 255);
                    countCol.a *= dimAlpha;
                    const std::wstring countTxt = slot.windows.size() > 9 ? L"9+" : std::to_wstring(slot.windows.size());
                    if (auto wb = mkBrush(countCol))
                    {
                        m_d2dContext->DrawTextW(countTxt.c_str(), static_cast<UINT32>(countTxt.size()),
                            m_smallFormat.Get(), D2D1::RectF(bc.x - 10, bc.y - 9, bc.x + 10, bc.y + 9), wb.Get());
                    }
                }
            }
        }

        // Draw actively dragged slot icon on top during ring reorder
        if (m_reorderActive && m_reorderCurrentIndex >= 0 && m_reorderCurrentIndex < slotCount)
        {
            const RingSlot& dragSlot = m_visibleSlots[static_cast<size_t>(m_reorderCurrentIndex)];
            double ddx = m_reorderCursorDip.x - kCenterDip;
            double ddy = m_reorderCursorDip.y - kCenterDip;
            const double maxDragR = geom.outerRadius + 24.0;
            const double curDist = std::hypot(ddx, ddy);
            if (curDist > maxDragR && curDist > 0.001)
            {
                ddx *= (maxDragR / curDist);
                ddy *= (maxDragR / curDist);
            }
            const D2D1_POINT_2F dc{ static_cast<float>(kCenterDip + ddx), static_cast<float>(kCenterDip + ddy) };
            constexpr float kDragScale = 1.18f;
            const float dragHaloR = static_cast<float>(geom.iconSize * 0.72) * (kDragScale / static_cast<float>(kSelectedSlotScale));

            if (auto b = mkBrush(tc.slotSelectedFill))
                m_d2dContext->FillEllipse(D2D1::Ellipse(dc, dragHaloR, dragHaloR), b.Get());
            if (auto b = mkBrush(tc.accent))
                m_d2dContext->DrawEllipse(D2D1::Ellipse(dc, dragHaloR, dragHaloR), b.Get(), 1.25f);

            if (dragSlot.iconBitmap)
            {
                if (auto bmp = GetOrCreateD2DBitmap(dragSlot.iconBitmap.Get()))
                {
                    const float ih = static_cast<float>(geom.iconSize * 0.46) * kDragScale;
                    m_d2dContext->DrawBitmap(bmp.Get(), D2D1::RectF(dc.x - ih, dc.y - ih, dc.x + ih, dc.y + ih), 1.0f);
                }
            }
            else if (m_glyphFormat && !dragSlot.label.empty())
            {
                const std::wstring glyph(1, static_cast<wchar_t>(towupper(dragSlot.label[0])));
                if (auto b = mkBrush(tc.textColor))
                {
                    m_d2dContext->DrawTextW(glyph.c_str(), 1, m_glyphFormat.Get(),
                        D2D1::RectF(dc.x - dragHaloR, dc.y - dragHaloR, dc.x + dragHaloR, dc.y + dragHaloR), b.Get());
                }
            }
        }

        // 3. Submenu cards (Downloads/Folders/Collections/Search continuous curved half-ring + PIP window previews)
        if ((m_expandedSlotIndex >= 0 || m_searchArcActive) && !m_submenuCards.empty())
        {
            if (curvedArcGeo)
                DrawCurvedArcTrack(curvedArcGeo.Get(), m_submenuArcLayout, tc, dpiScale, !hasLiveBackdrop, useNoise);

            const float arcHalfW = (m_submenuHasArcTrack && m_submenuArcLayout.trackWidthDip > 4.0)
                ? static_cast<float>(m_submenuArcLayout.trackWidthDip * 0.5)
                : 28.0f;

            auto drawSubmenuCard = [&](size_t i)
            {
                const auto& card = m_submenuCards[i];
                const bool sel = (static_cast<int>(i) == m_selectedSubIndex);
                const float s = static_cast<float>(card.currentScale);
                D2D1_RECT_F rect{};
                float cx = 0.0f, cy = 0.0f, hw = 0.0f, hh = 0.0f;
                if (card.window && i < m_submenuCardRects.size())
                {
                    const RectD& rc = m_submenuCardRects[i];
                    rect = D2D1::RectF(
                        static_cast<float>(rc.left), static_cast<float>(rc.top),
                        static_cast<float>(rc.Right()), static_cast<float>(rc.Bottom()));
                    cx = (rect.left + rect.right) * 0.5f;
                    cy = (rect.top + rect.bottom) * 0.5f;
                    hw = (rect.right - rect.left) * 0.5f;
                    hh = (rect.bottom - rect.top) * 0.5f;
                }
                else
                {
                    cx = static_cast<float>(card.boundsDip.left + card.boundsDip.width * 0.5);
                    cy = static_cast<float>(card.boundsDip.top + card.boundsDip.height * 0.5);
                    hw = static_cast<float>(card.boundsDip.width * 0.5) * s;
                    hh = static_cast<float>(card.boundsDip.height * 0.5) * s;
                    rect = D2D1::RectF(cx - hw, cy - hh, cx + hw, cy + hh);
                }

                if (card.subSlot)
                {
                    if (sel)
                    {
                        const D2D1_POINT_2F cc{ cx, cy };
                        const float hoverR = (std::min)(arcHalfW - 4.5f, (std::max)(hw, hh) + 1.5f);
                        D2D1_COLOR_F g0 = tc.hoverRevealColor; g0.a = 0.30f;
                        D2D1_COLOR_F g1 = tc.hoverRevealColor; g1.a = 0.0f;
                        D2D1_GRADIENT_STOP stops[2] = { { 0.0f, g0 }, { 1.0f, g1 } };
                        Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> gsc;
                        if (SUCCEEDED(m_d2dContext->CreateGradientStopCollection(stops, 2, gsc.GetAddressOf())))
                        {
                            Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> glow;
                            const float gr = (std::min)(arcHalfW - 1.5f, hoverR * 1.25f);
                            if (SUCCEEDED(m_d2dContext->CreateRadialGradientBrush(
                                D2D1::RadialGradientBrushProperties(cc, D2D1::Point2F(0, 0), gr, gr), gsc.Get(), glow.GetAddressOf())))
                            {
                                m_d2dContext->FillEllipse(D2D1::Ellipse(cc, gr, gr), glow.Get());
                            }
                        }
                        if (auto b = mkBrush(tc.slotSelectedFill))
                            m_d2dContext->FillEllipse(D2D1::Ellipse(cc, hoverR, hoverR), b.Get());
                        if (auto b = mkBrush(tc.hoverRim))
                            m_d2dContext->DrawEllipse(D2D1::Ellipse(cc, hoverR, hoverR), b.Get(), 1.15f);
                    }
                    if (card.subSlot->iconBitmap)
                    {
                        if (auto bmp = GetOrCreateD2DBitmap(card.subSlot->iconBitmap.Get()))
                        {
                            const bool settled = (openScale >= 0.999f) &&
                                (std::abs(card.currentScale - card.targetScale) < 0.006);
                            const float subSizeDip = static_cast<float>(geom.iconSize * 0.92 * kIdleSlotScale) * s;
                            const IconRectF ir = ComputeCrispIconDestRectDip(cx, cy, subSizeDip, dpiScale, settled);
                            const D2D1_RECT_F dst = D2D1::RectF(ir.left, ir.top, ir.right, ir.bottom);
                            m_d2dContext->DrawBitmap(
                                bmp.Get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr);
                        }
                    }
                    else if (m_titleFormat && !card.subSlot->label.empty())
                    {
                        const std::wstring ch(1, static_cast<wchar_t>(towupper(card.subSlot->label[0])));
                        if (auto b = mkBrush(tc.textColor))
                            m_d2dContext->DrawTextW(ch.c_str(), 1, m_titleFormat.Get(), rect, b.Get());
                    }
                }
                else if (card.window)
                {
                    const float cornerR = m_submenuIsTitleColumn ? 8.0f : 10.0f;
                    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, cornerR, cornerR);
                    const RectD scaledRectDip{ rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top };
                    const PipCardAnatomy anatomy = ComputePipCardAnatomy(scaledRectDip, m_submenuIsTitleColumn);
                    const bool closeHot = (static_cast<int>(i) == m_hoveredCloseSubIndex);

                    // Elevated outer depth glow on hovered/expanded PIP card (stays crisp inside hit region)
                    if (sel && !m_submenuIsTitleColumn)
                    {
                        const D2D1_ROUNDED_RECT glowRr = D2D1::RoundedRect(
                            D2D1::RectF(rect.left - 1.5f, rect.top - 1.5f, rect.right + 1.5f, rect.bottom + 1.5f),
                            cornerR + 1.5f, cornerR + 1.5f);
                        D2D1_COLOR_F glowCol = tc.accent;
                        glowCol.a = (card.currentScale > 1.01) ? 0.24f : 0.16f;
                        if (auto gb = mkBrush(glowCol))
                            m_d2dContext->DrawRoundedRectangle(glowRr, gb.Get(), 2.5f);
                    }

                    // Clean glass surface + elevation border
                    if (!hasLiveBackdrop)
                    {
                        D2D1_COLOR_F fill = tc.centerFill;
                        if (card.window->isMinimized)
                            fill.a *= 0.88f;
                        if (auto b = mkBrush(fill))
                            m_d2dContext->FillRoundedRectangle(rr, b.Get());
                    }
                    else
                    {
                        // Subtle uniform surface wash so header & close button stay crisp over any wallpaper
                        D2D1_COLOR_F wash = tc.isLightText
                            ? D2D1::ColorF(18.0f / 255.0f, 18.0f / 255.0f, 22.0f / 255.0f, sel ? 0.34f : 0.24f)
                            : D2D1::ColorF(1.0f, 1.0f, 1.0f, sel ? 0.34f : 0.22f);
                        if (auto wb = mkBrush(wash))
                            m_d2dContext->FillRoundedRectangle(rr, wb.Get());
                    }
                    if (useNoise)
                        m_d2dContext->FillRoundedRectangle(rr, m_noiseBrush.Get());

                    if (auto b = mkBrush(sel ? tc.accent : tc.centerBorder))
                        m_d2dContext->DrawRoundedRectangle(rr, b.Get(), sel ? 1.55f : (std::max)(1.0f / dpiScale, 1.0f));

                    // App icon in header (or row)
                    IWICBitmapSource* slotIconWic = (m_expandedSlotIndex >= 0 &&
                        m_expandedSlotIndex < static_cast<int>(m_visibleSlots.size()))
                        ? m_visibleSlots[static_cast<size_t>(m_expandedSlotIndex)].iconBitmap.Get()
                        : nullptr;
                    Microsoft::WRL::ComPtr<ID2D1Bitmap1> slotIconD2d = slotIconWic
                        ? GetOrCreateD2DBitmap(slotIconWic)
                        : nullptr;

                    if (slotIconD2d && anatomy.iconRect.width > 4.0)
                    {
                        const IconRectF ir = ComputeCrispIconDestRectDip(
                            static_cast<float>(anatomy.iconRect.left + anatomy.iconRect.width * 0.5),
                            static_cast<float>(anatomy.iconRect.top + anatomy.iconRect.height * 0.5),
                            static_cast<float>(anatomy.iconRect.width), dpiScale, true);
                        const D2D1_RECT_F iconDst = D2D1::RectF(ir.left, ir.top, ir.right, ir.bottom);
                        m_d2dContext->DrawBitmap(
                            slotIconD2d.Get(), &iconDst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr);
                    }

                    // Window title (left-aligned with ellipsis, clear of icon and top-right X button)
                    if (IDWriteTextFormat* titleFmt = m_pipTitleFormat ? m_pipTitleFormat.Get() : m_smallFormat.Get())
                    {
                        const D2D1_RECT_F textRect = D2D1::RectF(
                            static_cast<float>(anatomy.titleRect.left),
                            static_cast<float>(anatomy.titleRect.top),
                            static_cast<float>(anatomy.titleRect.Right()),
                            static_cast<float>(anatomy.titleRect.Bottom()));
                        const std::wstring txt = card.window->isMinimized
                            ? (card.window->title + L" \u00B7 Minimized")
                            : card.window->title;
                        D2D1_COLOR_F txtCol = tc.textColor;
                        if (card.window->isMinimized)
                            txtCol.a *= 0.82f;
                        if (auto b = mkBrush(txtCol))
                            m_d2dContext->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), titleFmt, textRect, b.Get());
                    }

                    // Top-right close (X) button to close this specific window/tab
                    const D2D1_RECT_F closeRc = D2D1::RectF(
                        static_cast<float>(anatomy.closeBtnRect.left),
                        static_cast<float>(anatomy.closeBtnRect.top),
                        static_cast<float>(anatomy.closeBtnRect.Right()),
                        static_cast<float>(anatomy.closeBtnRect.Bottom()));
                    if (closeHot)
                    {
                        if (auto redBr = mkBrush(D2D1::ColorF(232.0f / 255.0f, 17.0f / 255.0f, 35.0f / 255.0f, 0.94f)))
                            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(closeRc, 4.5f, 4.5f), redBr.Get());
                    }
                    else if (sel)
                    {
                        D2D1_COLOR_F subtleBg = tc.isLightText
                            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f)
                            : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f);
                        if (auto bgBr = mkBrush(subtleBg))
                            m_d2dContext->FillRoundedRectangle(D2D1::RoundedRect(closeRc, 4.5f, 4.5f), bgBr.Get());
                    }
                    const D2D1_COLOR_F xCol = closeHot
                        ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)
                        : D2D1::ColorF(tc.textColor.r, tc.textColor.g, tc.textColor.b, sel ? 0.78f : 0.48f);
                    if (auto xBr = mkBrush(xCol))
                    {
                        const float xCx = (closeRc.left + closeRc.right) * 0.5f;
                        const float xCy = (closeRc.top + closeRc.bottom) * 0.5f;
                        constexpr float kArm = 3.6f;
                        m_d2dContext->DrawLine(
                            D2D1::Point2F(xCx - kArm, xCy - kArm),
                            D2D1::Point2F(xCx + kArm, xCy + kArm), xBr.Get(), 1.35f);
                        m_d2dContext->DrawLine(
                            D2D1::Point2F(xCx + kArm, xCy - kArm),
                            D2D1::Point2F(xCx - kArm, xCy + kArm), xBr.Get(), 1.35f);
                    }

                    // Inset preview viewport frame (live DWM thumbnail sits inside this rect;
                    // if unavailable/minimized without DWM surface, show crisp icon fallback instead of blank box)
                    if (!m_submenuIsTitleColumn && anatomy.thumbViewportRect.width > 12.0 && anatomy.thumbViewportRect.height > 12.0)
                    {
                        const D2D1_RECT_F vpRc = D2D1::RectF(
                            static_cast<float>(anatomy.thumbViewportRect.left),
                            static_cast<float>(anatomy.thumbViewportRect.top),
                            static_cast<float>(anatomy.thumbViewportRect.Right()),
                            static_cast<float>(anatomy.thumbViewportRect.Bottom()));
                        const D2D1_ROUNDED_RECT vpRR = D2D1::RoundedRect(vpRc, 6.0f, 6.0f);

                        D2D1_COLOR_F vpBg = tc.isLightText
                            ? D2D1::ColorF(16.0f / 255.0f, 16.0f / 255.0f, 20.0f / 255.0f, card.hasLiveThumb ? 0.45f : 0.62f)
                            : D2D1::ColorF(232.0f / 255.0f, 234.0f / 255.0f, 240.0f / 255.0f, card.hasLiveThumb ? 0.45f : 0.68f);
                        if (auto b = mkBrush(vpBg))
                            m_d2dContext->FillRoundedRectangle(vpRR, b.Get());

                        D2D1_COLOR_F vpStroke = tc.isLightText
                            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f)
                            : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f);
                        if (auto b = mkBrush(vpStroke))
                            m_d2dContext->DrawRoundedRectangle(vpRR, b.Get(), 1.0f / dpiScale);

                        if (!card.hasLiveThumb)
                        {
                            const float vpCx = (vpRc.left + vpRc.right) * 0.5f;
                            const float vpCy = (vpRc.top + vpRc.bottom) * 0.5f;
                            if (slotIconD2d)
                            {
                                const float fbSz = (std::min)(36.0f, (vpRc.bottom - vpRc.top) * 0.46f);
                                const IconRectF ir = ComputeCrispIconDestRectDip(vpCx, vpCy - 8.0f, fbSz, dpiScale, true);
                                const D2D1_RECT_F fbDst = D2D1::RectF(ir.left, ir.top, ir.right, ir.bottom);
                                m_d2dContext->DrawBitmap(
                                    slotIconD2d.Get(), &fbDst, 0.92f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr);
                            }
                            if (m_smallFormat)
                            {
                                const wchar_t* statusTxt = card.window->isMinimized ? L"Minimized" : L"Preview unavailable";
                                if (auto b = mkBrush(tc.mutedTextColor))
                                {
                                    m_d2dContext->DrawTextW(statusTxt, static_cast<UINT32>(wcslen(statusTxt)),
                                        m_smallFormat.Get(),
                                        D2D1::RectF(vpRc.left + 8.0f, vpCy + 14.0f, vpRc.right - 8.0f, vpRc.bottom - 4.0f),
                                        b.Get());
                                }
                            }
                        }
                    }
                }
            };

            // Paint non-hovered submenu cards first, then paint the hovered/expanded card on top.
            for (size_t i = 0; i < m_submenuCards.size(); ++i)
            {
                if (static_cast<int>(i) == m_selectedSubIndex)
                    continue;
                drawSubmenuCard(i);
            }
            if (m_selectedSubIndex >= 0 && static_cast<size_t>(m_selectedSubIndex) < m_submenuCards.size())
                drawSubmenuCard(static_cast<size_t>(m_selectedSubIndex));
        }

        // 4. Center label / Search Stadium Pill
        if (m_dragActive && m_dragOverCenter)
        {
            D2D1_COLOR_F ringCol = tc.accent;
            ringCol.a = 0.72f;
            if (auto b = mkBrush(ringCol))
                m_d2dContext->DrawEllipse(D2D1::Ellipse(centerPt, (std::max)(8.0f, holeR - 4.0f), (std::max)(8.0f, holeR - 4.0f)), b.Get(), 1.5f);
        }

        if (hasQuery)
        {
            if (!hasLiveBackdrop)
            {
                if (auto b = mkBrush(tc.searchFill))
                    m_d2dContext->FillRoundedRectangle(searchPill, b.Get());
            }
            if (useNoise)
                m_d2dContext->FillRoundedRectangle(searchPill, m_noiseBrush.Get());
            if (auto b = mkBrush(tc.searchBorder))
                m_d2dContext->DrawRoundedRectangle(searchPill, b.Get(), tc.hairlineWidth);

            // Monochrome #909090 vector magnifier on the left of the search pill
            if (auto mb = mkBrush(Argb(255, 144, 144, 144)))
            {
                const float iconX = searchPill.rect.left + 11.0f;
                const float iconY = searchPill.rect.top + 6.0f;
                m_d2dContext->DrawEllipse(
                    D2D1::Ellipse(D2D1::Point2F(iconX + 5.2f, iconY + 5.2f), 4.6f, 4.6f), mb.Get(), 1.15f);
                m_d2dContext->DrawLine(
                    D2D1::Point2F(iconX + 8.6f, iconY + 8.6f),
                    D2D1::Point2F(iconX + 12.6f, iconY + 12.6f), mb.Get(), 1.25f);
            }

            if (m_searchFormat)
            {
                const D2D1_RECT_F tr = D2D1::RectF(
                    searchPill.rect.left + 28.0f, searchPill.rect.top, searchPill.rect.right - 10.0f, searchPill.rect.bottom);
                const D2D1_COLOR_F qCol = m_rankedMatches.empty() ? tc.mutedTextColor : tc.textColor;
                if (auto b = mkBrush(qCol))
                    m_d2dContext->DrawTextW(m_filterQuery.c_str(), static_cast<UINT32>(m_filterQuery.size()),
                        m_searchFormat.Get(), tr, b.Get());
            }
        }

        if (hasSummary)
        {
            if (!hasLiveBackdrop)
            {
                if (auto b = mkBrush(tc.centerFill))
                    m_d2dContext->FillRoundedRectangle(centerPill, b.Get());
            }
            if (useNoise)
                m_d2dContext->FillRoundedRectangle(centerPill, m_noiseBrush.Get());
            const bool pinHot = (m_dragActive && m_dragOverCenter);
            if (auto b = mkBrush(pinHot ? tc.accent : tc.centerBorder))
                m_d2dContext->DrawRoundedRectangle(centerPill, b.Get(), pinHot ? 1.4f : tc.hairlineWidth);

            if (m_titleFormat)
            {
                const D2D1_COLOR_F lblCol = (hasQuery && m_rankedMatches.empty()) ? tc.mutedTextColor : tc.textColor;
                if (auto b = mkBrush(lblCol))
                {
                    const D2D1_RECT_F tr = D2D1::RectF(
                        centerPill.rect.left + 10.0f, centerPill.rect.top,
                        centerPill.rect.right - 10.0f, centerPill.rect.bottom);
                    m_d2dContext->DrawTextW(summary.c_str(), static_cast<UINT32>(summary.size()),
                        m_titleFormat.Get(), tr, b.Get());
                }
            }
        }
        else if (!hasQuery)
        {
            if (auto b = mkBrush(tc.idleDotColor))
                m_d2dContext->FillEllipse(D2D1::Ellipse(centerPt, 3.0f, 3.0f), b.Get());
        }

        // 4b. Native in-overlay Orbital Mini-Ring context menu (instant frame-1 display & clicks)
        if (m_orbitalOpen && !m_orbitalItems.empty())
        {
            const D2D1_POINT_2F orbCenter{
                static_cast<float>(m_orbitalGeom.centerDip.x),
                static_cast<float>(m_orbitalGeom.centerDip.y)
            };
            const float orbInnerR = static_cast<float>(m_orbitalGeom.haloInnerRadiusDip);
            const float orbOuterR = static_cast<float>(m_orbitalGeom.haloOuterRadiusDip);
            const float orbMidR = (orbInnerR + orbOuterR) * 0.5f;
            const float orbBandW = orbOuterR - orbInnerR;

            // Subtle outer elevation shadow ring so the Orbital Mini-Ring floats above the main ring.
            if (auto sb = mkBrush(Argb(64, 0, 0, 0)))
                m_d2dContext->DrawEllipse(D2D1::Ellipse(orbCenter, orbOuterR + 1.75f, orbOuterR + 1.75f), sb.Get(), 3.5f);

            // Rich, high-opacity theme-matched fill so the old main ring's outer/inner lines never bleed through.
            const D2D1_COLOR_F orbFill{
                tc.tintR,
                tc.tintG,
                tc.tintB,
                std::clamp(tc.tintAlpha + 0.38f, 0.90f, 0.96f)
            };
            if (auto hb = mkBrush(orbFill))
                m_d2dContext->DrawEllipse(D2D1::Ellipse(orbCenter, orbMidR, orbMidR), hb.Get(), orbBandW);

            if (useNoise)
                m_d2dContext->DrawEllipse(D2D1::Ellipse(orbCenter, orbMidR, orbMidR), m_noiseBrush.Get(), orbBandW);

            const float orbRimW = tc.hairlineWidth;
            if (auto rbOut = mkBrush(tc.ringStroke))
                m_d2dContext->DrawEllipse(D2D1::Ellipse(orbCenter, orbOuterR, orbOuterR), rbOut.Get(), orbRimW);
            if (auto rbIn = mkBrush(tc.innerRimStroke))
                m_d2dContext->DrawEllipse(D2D1::Ellipse(orbCenter, orbInnerR, orbInnerR), rbIn.Get(), orbRimW);

            auto drawOrbIcon = [&](ContextIcon icon, D2D1_POINT_2F c, D2D1_COLOR_F col) {
                auto ib = mkBrush(col);
                if (!ib)
                    return;
                const float s = 1.4f;
                switch (icon)
                {
                case ContextIcon::NewWindow:
                    m_d2dContext->DrawRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(c.x - 6.0f, c.y - 5.0f, c.x + 6.0f, c.y + 5.0f), 1.6f, 1.6f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 6.0f, c.y - 1.5f), D2D1::Point2F(c.x + 6.0f, c.y - 1.5f), ib.Get(), 1.1f);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x, c.y + 0.5f), D2D1::Point2F(c.x, c.y + 3.5f), ib.Get(), 1.15f);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 1.5f, c.y + 2.0f), D2D1::Point2F(c.x + 1.5f, c.y + 2.0f), ib.Get(), 1.15f);
                    break;
                case ContextIcon::WindowDot:
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 5.0f, c.y + 2.5f), D2D1::Point2F(c.x + 5.0f, c.y + 2.5f), ib.Get(), 1.8f);
                    break;
                case ContextIcon::CloseWindow:
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 4.5f, c.y - 4.5f), D2D1::Point2F(c.x + 4.5f, c.y + 4.5f), ib.Get(), 1.65f);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x + 4.5f, c.y - 4.5f), D2D1::Point2F(c.x - 4.5f, c.y + 4.5f), ib.Get(), 1.65f);
                    break;
                case ContextIcon::EndTask:
                    m_d2dContext->DrawEllipse(D2D1::Ellipse(c, 5.5f, 5.5f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 3.6f, c.y - 3.6f), D2D1::Point2F(c.x + 3.6f, c.y + 3.6f), ib.Get(), s);
                    break;
                case ContextIcon::Folder:
                {
                    D2D1_RECT_F fr = D2D1::RectF(c.x - 6.0f, c.y - 3.0f, c.x + 6.0f, c.y + 5.0f);
                    m_d2dContext->DrawRoundedRectangle(D2D1::RoundedRect(fr, 1.3f, 1.3f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 6.0f, c.y - 3.0f), D2D1::Point2F(c.x - 4.0f, c.y - 5.2f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 4.0f, c.y - 5.2f), D2D1::Point2F(c.x - 0.5f, c.y - 5.2f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 0.5f, c.y - 5.2f), D2D1::Point2F(c.x + 1.0f, c.y - 3.0f), ib.Get(), s);
                    break;
                }
                case ContextIcon::Pin:
                case ContextIcon::Unpin:
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 3.5f, c.y - 4.5f), D2D1::Point2F(c.x + 3.5f, c.y - 4.5f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 2.5f, c.y - 4.5f), D2D1::Point2F(c.x - 2.5f, c.y + 0.5f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x + 2.5f, c.y - 4.5f), D2D1::Point2F(c.x + 2.5f, c.y + 0.5f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 4.5f, c.y + 0.5f), D2D1::Point2F(c.x + 4.5f, c.y + 0.5f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x, c.y + 0.5f), D2D1::Point2F(c.x, c.y + 5.5f), ib.Get(), s);
                    if (icon == ContextIcon::Unpin)
                        m_d2dContext->DrawLine(D2D1::Point2F(c.x - 5.5f, c.y - 5.5f), D2D1::Point2F(c.x + 5.5f, c.y + 5.5f), ib.Get(), 1.55f);
                    break;
                case ContextIcon::Search:
                    m_d2dContext->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(c.x - 1.2f, c.y - 1.2f), 4.0f, 4.0f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x + 1.8f, c.y + 1.8f), D2D1::Point2F(c.x + 5.2f, c.y + 5.2f), ib.Get(), 1.6f);
                    break;
                case ContextIcon::Trash:
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 5.0f, c.y - 3.5f), D2D1::Point2F(c.x + 5.0f, c.y - 3.5f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x - 2.0f, c.y - 5.5f), D2D1::Point2F(c.x + 2.0f, c.y - 5.5f), ib.Get(), s);
                    m_d2dContext->DrawRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(c.x - 3.8f, c.y - 3.5f, c.x + 3.8f, c.y + 5.5f), 1.0f, 1.0f), ib.Get(), s);
                    break;
                case ContextIcon::AdminShield:
                    m_d2dContext->DrawRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(c.x - 4.5f, c.y - 5.0f, c.x + 4.5f, c.y + 3.2f), 2.8f, 2.8f), ib.Get(), s);
                    m_d2dContext->DrawLine(D2D1::Point2F(c.x, c.y + 3.2f), D2D1::Point2F(c.x, c.y + 5.5f), ib.Get(), s);
                    break;
                default:
                    m_d2dContext->FillEllipse(D2D1::Ellipse(c, 3.0f, 3.0f), ib.Get());
                    break;
                }
            };

            const int orbCount = static_cast<int>(m_orbitalItems.size());
            const float btnR = static_cast<float>(m_orbitalGeom.buttonRadiusDip);
            const D2D1_COLOR_F dangerCol = tc.isLightText ? Argb(255, 248, 130, 130) : Argb(255, 200, 38, 38);
            for (int k = 0; k < orbCount; ++k)
            {
                const auto& item = m_orbitalItems[static_cast<size_t>(k)];
                const PointD bcDip = ComputeOrbitalButtonCenter(m_orbitalGeom, k, orbCount);
                const D2D1_POINT_2F bc{ static_cast<float>(bcDip.x), static_cast<float>(bcDip.y) };
                const bool hov = (k == m_orbitalHoveredIndex);
                const D2D1_COLOR_F btnFill = hov
                    ? (item.isDanger ? Argb(240, 220, 38, 38) : tc.accent)
                    : (tc.isLightText ? Argb(135, 42, 44, 54) : Argb(145, 212, 216, 224));
                if (auto bb = mkBrush(btnFill))
                    m_d2dContext->FillEllipse(D2D1::Ellipse(bc, hov ? btnR + 1.5f : btnR, hov ? btnR + 1.5f : btnR), bb.Get());
                if (hov)
                {
                    if (auto br = mkBrush(tc.hoverRim))
                        m_d2dContext->DrawEllipse(D2D1::Ellipse(bc, btnR + 1.5f, btnR + 1.5f), br.Get(), 1.15f);
                }
                const D2D1_COLOR_F iconCol = hov
                    ? Argb(255, 255, 255, 255)
                    : (item.isDanger ? dangerCol : tc.textColor);
                drawOrbIcon(item.icon, bc, iconCol);
            }
        }

        // 5. Actively dragged slot icon drawn LAST on top of both the ring and center pill (zero clipping/occlusion)
        if (m_reorderActive && m_reorderCurrentIndex >= 0 && m_reorderCurrentIndex < slotCount)
        {
            const RingSlot& dragSlot = m_visibleSlots[static_cast<size_t>(m_reorderCurrentIndex)];
            double ddx = m_reorderCursorDip.x - kCenterDip;
            double ddy = m_reorderCursorDip.y - kCenterDip;
            const double maxDragR = geom.outerRadius + 24.0;
            const double curDist = std::hypot(ddx, ddy);
            if (curDist > maxDragR && curDist > 0.001)
            {
                ddx *= (maxDragR / curDist);
                ddy *= (maxDragR / curDist);
            }
            const D2D1_POINT_2F dc{ static_cast<float>(kCenterDip + ddx), static_cast<float>(kCenterDip + ddy) };
            constexpr float kDragScale = 1.18f;
            const float dragHaloR = static_cast<float>(geom.iconSize * 0.72) * (kDragScale / static_cast<float>(kSelectedSlotScale));

            if (auto b = mkBrush(tc.slotSelectedFill))
                m_d2dContext->FillEllipse(D2D1::Ellipse(dc, dragHaloR, dragHaloR), b.Get());
            if (auto b = mkBrush(tc.accent))
                m_d2dContext->DrawEllipse(D2D1::Ellipse(dc, dragHaloR, dragHaloR), b.Get(), 1.25f);

            if (dragSlot.iconBitmap)
            {
                if (auto bmp = GetOrCreateD2DBitmap(dragSlot.iconBitmap.Get()))
                {
                    const float iconSizeDip = static_cast<float>(geom.iconSize * 0.92) * kDragScale;
                    const IconRectF ir = ComputeCrispIconDestRectDip(dc.x, dc.y, iconSizeDip, dpiScale, false);
                    const D2D1_RECT_F dst = D2D1::RectF(ir.left, ir.top, ir.right, ir.bottom);
                    m_d2dContext->DrawBitmap(
                        bmp.Get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr);
                }
            }
            else if (m_glyphFormat && !dragSlot.label.empty())
            {
                const std::wstring glyph(1, static_cast<wchar_t>(towupper(dragSlot.label[0])));
                if (auto b = mkBrush(tc.textColor))
                {
                    m_d2dContext->DrawTextW(glyph.c_str(), 1, m_glyphFormat.Get(),
                        D2D1::RectF(dc.x - dragHaloR, dc.y - dragHaloR, dc.x + dragHaloR, dc.y + dragHaloR), b.Get());
                }
            }
        }

        const HRESULT endHr = m_d2dContext->EndDraw();
        m_d2dContext->SetTarget(nullptr);
        if (endHr == D2DERR_RECREATE_TARGET)
        {
            ReleaseGraphicsDevices();
            CreateGraphicsDevices();
            return;
        }
        m_swapChain->Present(0, 0);
        if (!acrylicActive && m_dcompDevice)
            m_dcompDevice->Commit();
    }

    std::vector<PinnedSlotConfig>& RingOverlay::ActiveProfilePins() noexcept
    {
        if (RingProfileConfig* p = m_config.FindProfile(m_activeProfileId))
            return p->pinnedSlots;
        return m_config.pinnedSlots;
    }

    namespace
    {
        enum MenuCmd : UINT
        {
            CmdNewWindow = 200,
            CmdMinAll = 201,
            CmdEndTask = 202,
            CmdCloseAll = 203,
            CmdOpenLocation = 204,
            CmdShowInExplorer = 205,
            CmdTogglePin = 206,
            CmdEmptyRecycleBin = 207,
            CmdRunAsAdmin = 209,
            CmdToggleRunAsAdmin = 211,
            CmdMoveToSearchOnly = 212,
            CmdAddToSearchOnly = 213,
            CmdPinFromSearch = 214,
            CmdRemoveFromSearch = 215,
            CmdSearchOpen = 216,
            CmdSearchRunAsAdmin = 217,
            CmdSearchOpenLocation = 218,
            CmdSearchTogglePin = 219,
            CmdNewCollection = 300,
            CmdToggleTopBar = 301,
            CmdSettings = 302,
            CmdExit = 303,
            CmdToggleMediaIsland = 304
        };

        void BuildSlotContextItems(
            const RingSlot& targetSlot,
            const PinnedSlotConfig* pinnedCfg,
            bool includeSeparators,
            std::vector<ContextFlyoutItem>& items)
        {
            auto addSep = [&]() {
                if (includeSeparators && !items.empty() && !items.back().isSeparator)
                    items.push_back(ContextFlyoutItem{ 0, L"", ContextIcon::None, true, false });
            };

            if (targetSlot.kind == SlotKind::App)
            {
                items.push_back(ContextFlyoutItem{ CmdNewWindow, L"New window", ContextIcon::NewWindow, false, false });
                if (CanRunAsAdminTarget(targetSlot.kind, targetSlot.pathOrUrl) &&
                    targetSlot.pathOrUrl.rfind(L"shell:", 0) != 0)
                {
                    items.push_back(ContextFlyoutItem{ CmdRunAsAdmin, L"Run as administrator", ContextIcon::AdminShield, false, false });
                }
                if (!targetSlot.windows.empty())
                {
                    items.push_back(ContextFlyoutItem{ CmdMinAll, targetSlot.windows.size() > 1 ? L"Minimize all" : L"Minimize window", ContextIcon::WindowDot, false, false });
                    items.push_back(ContextFlyoutItem{ CmdEndTask, L"End task", ContextIcon::EndTask, false, true });
                    items.push_back(ContextFlyoutItem{ CmdCloseAll, targetSlot.windows.size() > 1 ? L"Close all windows" : L"Close window", ContextIcon::CloseWindow, false, false });
                }
                if (!targetSlot.pathOrUrl.empty())
                {
                    addSep();
                    const std::wstring lowTgt = ToLowerFold(targetSlot.pathOrUrl);
                    const bool isLocalTarget =
                        lowTgt.rfind(L"http://", 0) != 0 &&
                        lowTgt.rfind(L"https://", 0) != 0 &&
                        lowTgt.rfind(L"shell:", 0) != 0 &&
                        lowTgt.rfind(L"ms-settings:", 0) != 0 &&
                        lowTgt.rfind(L"winrings://", 0) != 0;
                    if (isLocalTarget)
                        items.push_back(ContextFlyoutItem{ CmdOpenLocation, L"Open file location", ContextIcon::Folder, false, false });
                    items.push_back(ContextFlyoutItem{
                        CmdTogglePin,
                        targetSlot.isPinned ? L"Unpin from ring" : L"Pin to ring",
                        targetSlot.isPinned ? ContextIcon::Unpin : ContextIcon::Pin,
                        false, false
                    });
                    items.push_back(ContextFlyoutItem{
                        targetSlot.isPinned ? CmdMoveToSearchOnly : CmdAddToSearchOnly,
                        targetSlot.isPinned ? L"Hide from ring (search only)" : L"Add to search only",
                        ContextIcon::Search,
                        false, false
                    });
                }
            }
            else if (targetSlot.kind == SlotKind::File || targetSlot.kind == SlotKind::Folder || targetSlot.kind == SlotKind::Script)
            {
                if (!targetSlot.windows.empty())
                {
                    items.push_back(ContextFlyoutItem{ CmdCloseAll, targetSlot.windows.size() > 1 ? L"Close all windows" : L"Close window", ContextIcon::CloseWindow, false, false });
                    addSep();
                }
                items.push_back(ContextFlyoutItem{ CmdShowInExplorer, L"Show in Explorer", ContextIcon::Folder, false, false });
                if (targetSlot.isPinned)
                {
                    items.push_back(ContextFlyoutItem{ CmdTogglePin, L"Unpin from ring", ContextIcon::Unpin, false, false });
                    items.push_back(ContextFlyoutItem{ CmdMoveToSearchOnly, L"Hide from ring (search only)", ContextIcon::Search, false, false });
                }
            }
            else if (targetSlot.kind == SlotKind::RecycleBin)
            {
                items.push_back(ContextFlyoutItem{ CmdEmptyRecycleBin, L"Empty Recycle Bin", ContextIcon::Trash, false, false });
            }
            else if (targetSlot.isPinned)
            {
                items.push_back(ContextFlyoutItem{ CmdTogglePin, L"Unpin from ring", ContextIcon::Unpin, false, false });
                if (targetSlot.kind != SlotKind::Collection)
                    items.push_back(ContextFlyoutItem{ CmdMoveToSearchOnly, L"Hide from ring (search only)", ContextIcon::Search, false, false });
            }

            if (targetSlot.isPinned && pinnedCfg && CanSlotToggleRunAsAdmin(pinnedCfg->kind, pinnedCfg->pathOrUrl))
            {
                addSep();
                items.push_back(ContextFlyoutItem{
                    CmdToggleRunAsAdmin,
                    pinnedCfg->runAsAdmin ? L"Run normally (remove Admin)" : L"Run as administrator",
                    ContextIcon::AdminShield,
                    false, false
                });
            }
        }
    } // namespace

    void RingOverlay::OpenOrbitalMenuForSlot(int slotIndex)
    {
        if (!m_isOpen || slotIndex < 0 || slotIndex >= static_cast<int>(m_visibleSlots.size()))
            return;

        ClearSubmenu();
        m_orbitalTargetSlot = m_visibleSlots[static_cast<size_t>(slotIndex)];
        const PinnedSlotConfig* pinnedCfg = nullptr;
        if (m_orbitalTargetSlot.isPinned)
        {
            for (const auto& p : ActiveProfilePins())
            {
                if (p.id == m_orbitalTargetSlot.id)
                {
                    pinnedCfg = &p;
                    break;
                }
            }
        }

        m_orbitalItems.clear();
        BuildSlotContextItems(m_orbitalTargetSlot, pinnedCfg, false, m_orbitalItems);
        if (m_orbitalItems.empty())
            return;

        const RingGeometry geom = ActiveGeometry();
        const int slotCount = static_cast<int>(m_visibleSlots.size());
        const double slotAngle = GetSlotAngle(slotIndex, slotCount);
        const PointD slotCenter = GetSlotCenter(kCenterDip, kCenterDip, geom.ringRadius, slotIndex, slotCount);
        m_orbitalGeom = ComputeOrbitalMenuGeometry(
            slotCenter, slotAngle, geom.iconSize, static_cast<int>(m_orbitalItems.size()));

        const bool wasAlreadyOpen = m_orbitalOpen;
        m_orbitalOpen = true;
        m_orbitalSlotIndex = slotIndex;
        m_orbitalClosingSlotIndex = slotIndex;
        if (!wasAlreadyOpen)
            m_orbitalProgress = 0.0;
        m_orbitalHoveredIndex = -1;
        m_orbitalPressedIndex = -1;
        m_selectedIndex = slotIndex;
        if (slotIndex < static_cast<int>(m_slotScales.size()))
            m_slotScales[static_cast<size_t>(slotIndex)] = kSelectedSlotScale;

        EnsureAnimTimerRunning();
        UpdateOverlayHitRegion();
        Render();
    }

    void RingOverlay::CloseOrbitalMenu(bool immediate)
    {
        const bool wasActive = m_orbitalOpen || m_orbitalProgress > 0.001 || m_orbitalClosingSlotIndex >= 0;
        m_orbitalOpen = false;
        m_orbitalHoveredIndex = -1;
        m_orbitalPressedIndex = -1;

        if (immediate)
        {
            m_orbitalProgress = 0.0;
            m_orbitalSlotIndex = -1;
            m_orbitalClosingSlotIndex = -1;
            m_orbitalItems.clear();
        }
        else if (m_orbitalProgress > 0.001 && m_isOpen)
        {
            EnsureAnimTimerRunning();
        }
        else
        {
            m_orbitalProgress = 0.0;
            m_orbitalSlotIndex = -1;
            m_orbitalClosingSlotIndex = -1;
            m_orbitalItems.clear();
        }

        if (wasActive && m_isOpen)
        {
            UpdateOverlayHitRegion();
            Render();
        }
    }

    void RingOverlay::ExecuteSlotContextCommand(UINT cmd, const RingSlot& actionSlot, bool isSearchSlot)
    {
        auto findPinnedConfig = [&](const std::wstring& slotId) -> PinnedSlotConfig* {
            for (auto& p : ActiveProfilePins())
            {
                if (p.id == slotId)
                    return &p;
            }
            return nullptr;
        };
        auto findHiddenPinConfig = [&](const std::wstring& slotId, const std::wstring& profileId, RingProfileConfig** outProfile = nullptr) -> PinnedSlotConfig* {
            if (!profileId.empty())
            {
                if (RingProfileConfig* prof = m_config.FindProfile(profileId))
                {
                    for (auto& p : prof->pinnedSlots)
                    {
                        if (p.id == slotId)
                        {
                            if (outProfile)
                                *outProfile = prof;
                            return &p;
                        }
                    }
                }
            }
            for (auto& prof : m_config.profiles)
            {
                for (auto& p : prof.pinnedSlots)
                {
                    if (p.id == slotId)
                    {
                        if (outProfile)
                            *outProfile = &prof;
                        return &p;
                    }
                }
            }
            return nullptr;
        };
        auto saveAndReload = [&]() {
            m_config.PullFromDefaultProfileMirror();
            if (m_callbacks.saveAndReloadConfig)
                m_callbacks.saveAndReloadConfig(m_config);
        };
        auto addHiddenPinUnique = [&](PinnedSlotConfig entry) {
            entry.hiddenFromRing = true;
            const std::wstring newKey = CanonicalSearchKey(SlotModel::ExpandEnv(entry.pathOrUrl));
            if (!newKey.empty())
            {
                for (auto& existing : ActiveProfilePins())
                {
                    if (CanonicalSearchKey(SlotModel::ExpandEnv(existing.pathOrUrl)) == newKey)
                    {
                        existing.hiddenFromRing = true;
                        return;
                    }
                }
            }
            ActiveProfilePins().push_back(std::move(entry));
        };

        PinnedSlotConfig* editableCfg = (isSearchSlot && actionSlot.isHiddenPin)
            ? findHiddenPinConfig(actionSlot.id, actionSlot.sourceProfileId)
            : findPinnedConfig(actionSlot.id);

        switch (cmd)
        {
        case CmdNewWindow:
            Dismiss();
            if (m_tracker)
                m_tracker->ArmLaunchForegroundPromotion(3500);
            SlotModel::LaunchPathOrUrl(actionSlot.pathOrUrl, actionSlot.arguments, actionSlot.runAsAdmin);
            break;
        case CmdRunAsAdmin:
            Dismiss();
            if (!actionSlot.pathOrUrl.empty())
                SlotModel::LaunchRunAsAdmin(actionSlot.pathOrUrl);
            break;
        case CmdMinAll:
            for (const auto& w : actionSlot.windows) WindowTracker::MinimizeWindow(w.hwnd);
            Dismiss();
            break;
        case CmdEndTask:
            Dismiss();
            WindowTracker::EndTaskForWindows(actionSlot.windows);
            break;
        case CmdCloseAll:
            for (const auto& w : actionSlot.windows) WindowTracker::CloseWindow(w.hwnd);
            Dismiss();
            break;
        case CmdOpenLocation:
        case CmdShowInExplorer:
            Dismiss();
            SlotModel::RevealInExplorer(actionSlot.pathOrUrl);
            break;
        case CmdEmptyRecycleBin:
            Dismiss();
            SlotModel::EmptyRecycleBin(nullptr);
            break;
        case CmdTogglePin:
        {
            auto& pins = ActiveProfilePins();
            if (actionSlot.isPinned)
            {
                pins.erase(
                    std::remove_if(pins.begin(), pins.end(),
                        [&](const PinnedSlotConfig& p) { return p.id == actionSlot.id; }),
                    pins.end());
            }
            else if (!actionSlot.pathOrUrl.empty())
            {
                PinnedSlotConfig p;
                p.id = L"pin-" + std::to_wstring(GetTickCount64());
                p.kind = SlotKind::App;
                p.label = actionSlot.label;
                p.pathOrUrl = actionSlot.pathOrUrl;
                pins.push_back(std::move(p));
            }
            saveAndReload();
            break;
        }
        case CmdMoveToSearchOnly:
            if (PinnedSlotConfig* pCfg = findPinnedConfig(actionSlot.id))
            {
                pCfg->hiddenFromRing = true;
                saveAndReload();
            }
            break;
        case CmdAddToSearchOnly:
            if (!actionSlot.pathOrUrl.empty())
            {
                PinnedSlotConfig s;
                s.id = L"pin-" + std::to_wstring(GetTickCount64());
                s.kind = actionSlot.kind;
                s.label = actionSlot.label;
                s.pathOrUrl = actionSlot.pathOrUrl;
                s.runAsAdmin = actionSlot.runAsAdmin;
                s.arguments = actionSlot.arguments;
                s.hiddenFromRing = true;
                addHiddenPinUnique(std::move(s));
                saveAndReload();
            }
            break;
        case CmdPinFromSearch:
            if (actionSlot.isHiddenPin)
            {
                RingProfileConfig* ownerProf = nullptr;
                if (PinnedSlotConfig* sCfg = findHiddenPinConfig(actionSlot.id, actionSlot.sourceProfileId, &ownerProf))
                {
                    sCfg->hiddenFromRing = false;
                    auto& activePins = ActiveProfilePins();
                    if (ownerProf && &ownerProf->pinnedSlots != &activePins)
                    {
                        PinnedSlotConfig moved = *sCfg;
                        auto& ownerPins = ownerProf->pinnedSlots;
                        ownerPins.erase(
                            std::remove_if(ownerPins.begin(), ownerPins.end(),
                                [&](const PinnedSlotConfig& p) { return p.id == actionSlot.id; }),
                            ownerPins.end());
                        activePins.push_back(std::move(moved));
                    }
                    saveAndReload();
                }
            }
            else if (!actionSlot.pathOrUrl.empty())
            {
                PinnedSlotConfig p;
                p.id = L"pin-" + std::to_wstring(GetTickCount64());
                p.kind = actionSlot.kind;
                p.label = actionSlot.label;
                p.pathOrUrl = actionSlot.pathOrUrl;
                p.runAsAdmin = actionSlot.runAsAdmin;
                p.hiddenFromRing = false;
                ActiveProfilePins().push_back(std::move(p));
                saveAndReload();
            }
            break;
        case CmdRemoveFromSearch:
            if (actionSlot.isHiddenPin)
            {
                RingProfileConfig* ownerProf = nullptr;
                if (findHiddenPinConfig(actionSlot.id, actionSlot.sourceProfileId, &ownerProf) && ownerProf)
                {
                    auto& pins = ownerProf->pinnedSlots;
                    pins.erase(
                        std::remove_if(pins.begin(), pins.end(),
                            [&](const PinnedSlotConfig& s) { return s.id == actionSlot.id; }),
                        pins.end());
                    saveAndReload();
                }
            }
            break;
        case CmdToggleRunAsAdmin:
            if (editableCfg)
            {
                editableCfg->runAsAdmin = !editableCfg->runAsAdmin;
                saveAndReload();
            }
            break;
        case CmdSettings:
            Dismiss();
            if (m_tracker)
                m_tracker->ArmLaunchForegroundPromotion(3500);
            if (m_callbacks.openSettings) m_callbacks.openSettings();
            break;
        case CmdExit:
            Dismiss();
            if (m_callbacks.onExitRequested) m_callbacks.onExitRequested();
            break;
        }
    }

    void RingOverlay::ShowContextMenuAt(POINT initialScreenPt)
    {
        if (!m_hwnd || m_contextMenuOpen)
            return;

        POINT screenPt = initialScreenPt;
        for (;;)
        {
            m_pendingContextMenu = false;
            m_contextMenuOpen = true;
            UpdateOverlayHitRegion();

            POINT clientPt = screenPt;
            ScreenToClient(m_hwnd, &clientPt);
            const PointD localDip{ clientPt.x / m_dpiScale, clientPt.y / m_dpiScale };

            RingSlot targetSearchSlot;
            bool hasSearchSlot = false;
            if (m_searchArcActive)
            {
                const int hitSub = HitTestSubmenu(localDip);
                if (hitSub >= 0 && hitSub < static_cast<int>(m_submenuCards.size()) &&
                    m_submenuCards[static_cast<size_t>(hitSub)].subSlot &&
                    !m_submenuCards[static_cast<size_t>(hitSub)].subSlot->pathOrUrl.empty())
                {
                    targetSearchSlot = *m_submenuCards[static_cast<size_t>(hitSub)].subSlot;
                    hasSearchSlot = true;
                }
            }

            HWND hoveredWinHwnd = nullptr;
            if (!hasSearchSlot)
            {
                const int hitSub = HitTestSubmenu(localDip);
                const int subIdx = (hitSub >= 0) ? hitSub : m_selectedSubIndex;
                if (subIdx >= 0 && subIdx < static_cast<int>(m_submenuCards.size()))
                {
                    const auto& card = m_submenuCards[static_cast<size_t>(subIdx)];
                    if (card.window && card.window->hwnd && IsWindow(card.window->hwnd))
                        hoveredWinHwnd = card.window->hwnd;
                }
                if (!m_searchArcActive)
                    ClearSubmenu();
            }

            std::vector<ContextFlyoutItem> items;
            auto addSep = [&]() {
                if (!items.empty() && !items.back().isSeparator)
                    items.push_back(ContextFlyoutItem{ 0, L"", ContextIcon::None, true, false });
            };

            auto findHiddenPinConfig = [&](const std::wstring& slotId, const std::wstring& profileId) -> PinnedSlotConfig* {
                if (!profileId.empty())
                {
                    if (RingProfileConfig* prof = m_config.FindProfile(profileId))
                    {
                        for (auto& p : prof->pinnedSlots)
                        {
                            if (p.id == slotId)
                                return &p;
                        }
                    }
                }
                for (auto& prof : m_config.profiles)
                {
                    for (auto& p : prof.pinnedSlots)
                    {
                        if (p.id == slotId)
                            return &p;
                    }
                }
                return nullptr;
            };

            int clickedSlotIdx = -1;
            if (!hasSearchSlot && !m_visibleSlots.empty())
            {
                if (hoveredWinHwnd != nullptr && m_expandedSlotIndex >= 0 &&
                    m_expandedSlotIndex < static_cast<int>(m_visibleSlots.size()))
                {
                    clickedSlotIdx = m_expandedSlotIndex;
                }
                else
                {
                    const double distFromCenter = std::hypot(localDip.x - kCenterDip, localDip.y - kCenterDip);
                    if (distFromCenter <= ActiveGeometry().outerRadius + 24.0)
                    {
                        clickedSlotIdx = CalculateSectorIndex(
                            localDip.x - kCenterDip, localDip.y - kCenterDip,
                            static_cast<int>(m_visibleSlots.size()), m_config.deadzoneDip);
                    }
                }
                if (clickedSlotIdx != m_selectedIndex)
                {
                    m_selectedIndex = clickedSlotIdx;
                    for (size_t i = 0; i < m_slotScales.size(); ++i)
                        m_slotScales[i] = (static_cast<int>(i) == m_selectedIndex) ? kSelectedSlotScale : kIdleSlotScale;
                    Render();
                }
            }

            std::wstring searchPinPath;
            int existingSearchPinIdx = -1;
            const bool hasSlot = !hasSearchSlot && (clickedSlotIdx >= 0 && clickedSlotIdx < static_cast<int>(m_visibleSlots.size()));
            if (hasSlot)
            {
                m_contextMenuOpen = false;
                m_pendingContextMenu = false;
                OpenOrbitalMenuForSlot(clickedSlotIdx);
                return;
            }

            if (hasSearchSlot)
            {
                std::wstring lnkTarget;
                std::wstring lnkArgs;
                std::wstring lnkWorkDir;
                if (HasSuffixInsensitiveW(targetSearchSlot.pathOrUrl, L".lnk"))
                    SlotModel::ResolveShortcutTarget(targetSearchSlot.pathOrUrl, lnkTarget, lnkArgs, lnkWorkDir);
                searchPinPath = ChooseSearchPinPath(targetSearchSlot.pathOrUrl, lnkTarget, lnkArgs);
                existingSearchPinIdx = FindPinnedSlotIndexByPath(ActiveProfilePins(), searchPinPath, targetSearchSlot.pathOrUrl);

                items.push_back(ContextFlyoutItem{ CmdSearchOpen, L"Open", ContextIcon::NewWindow, false, false });
                if (CanRunAsAdminTarget(targetSearchSlot.kind, targetSearchSlot.pathOrUrl))
                    items.push_back(ContextFlyoutItem{ CmdSearchRunAsAdmin, L"Run as Administrator", ContextIcon::AdminShield, false, false });
                if (IsLocalShellRevealTarget(targetSearchSlot.pathOrUrl))
                    items.push_back(ContextFlyoutItem{ CmdSearchOpenLocation, L"Open File Location", ContextIcon::Folder, false, false });
                addSep();

                if (targetSearchSlot.isHiddenPin)
                {
                    items.push_back(ContextFlyoutItem{ CmdPinFromSearch, L"Show on Ring (Unhide)", ContextIcon::Pin, false, false });
                    if (PinnedSlotConfig* cfg = findHiddenPinConfig(targetSearchSlot.id, targetSearchSlot.sourceProfileId))
                    {
                        if (CanSlotToggleRunAsAdmin(cfg->kind, cfg->pathOrUrl))
                        {
                            addSep();
                            items.push_back(ContextFlyoutItem{
                                CmdToggleRunAsAdmin,
                                L"Always Run as Administrator",
                                ContextIcon::AdminShield,
                                false, false, cfg->runAsAdmin
                            });
                        }
                    }
                    addSep();
                    items.push_back(ContextFlyoutItem{ CmdRemoveFromSearch, L"Remove from Profile", ContextIcon::Trash, false, true });
                }
                else
                {
                    const bool isAlreadyPinnedOnRing = (existingSearchPinIdx >= 0 &&
                        static_cast<size_t>(existingSearchPinIdx) < ActiveProfilePins().size() &&
                        !ActiveProfilePins()[static_cast<size_t>(existingSearchPinIdx)].hiddenFromRing);
                    items.push_back(ContextFlyoutItem{
                        CmdSearchTogglePin,
                        isAlreadyPinnedOnRing ? L"Unpin from Ring" : L"Pin to Ring",
                        isAlreadyPinnedOnRing ? ContextIcon::Unpin : ContextIcon::Pin,
                        false, false
                    });
                }
            }
            else
            {
                items.push_back(ContextFlyoutItem{ CmdNewCollection, L"New Collection...", ContextIcon::Folder, false, false });
                items.push_back(ContextFlyoutItem{ CmdToggleTopBar, L"Toggle Top Minimal Bar", ContextIcon::None, false, false, m_config.topBarEnabled });
                items.push_back(ContextFlyoutItem{ CmdToggleMediaIsland, L"Show Media Island", ContextIcon::None, false, false, m_config.mediaIslandEnabled });
                items.push_back(ContextFlyoutItem{ CmdSettings, L"Settings...", ContextIcon::Settings, false, false });
                addSep();
                items.push_back(ContextFlyoutItem{ CmdExit, L"Exit WinRings", ContextIcon::Exit, false, true });
            }

            ContextFlyoutPlacement placement{};
            if (hasSearchSlot)
            {
                POINT ringCenterScreen{
                    static_cast<LONG>(std::lround(kCenterDip * m_dpiScale)),
                    static_cast<LONG>(std::lround(kCenterDip * m_dpiScale))
                };
                ClientToScreen(m_hwnd, &ringCenterScreen);
                const RingGeometry geom = ActiveGeometry();
                placement.avoidRingCircle = true;
                placement.ringCenterScreenPx = ringCenterScreen;
                const double arcOuterDip = (m_submenuArcLayout.arcRadius > 0.0)
                    ? (m_submenuArcLayout.arcRadius + m_submenuArcLayout.trackWidthDip * 0.5)
                    : geom.outerRadius;
                placement.ringOuterRadiusPx = static_cast<int>(std::lround(arcOuterDip * m_dpiScale));
                placement.outwardAngleRad = std::atan2(localDip.y - kCenterDip, localDip.x - kCenterDip);
            }

            const UINT cmd = ShowContextFlyout(m_instance, m_hwnd, screenPt, items, &placement);
            if (!m_isOpen)
            {
                m_contextMenuOpen = false;
                m_pendingContextMenu = false;
                UpdateOverlayHitRegion();
                return;
            }
            if (cmd == 0)
            {
                if (m_pendingContextMenu)
                {
                    screenPt = m_pendingContextMenuPt;
                    continue;
                }
                m_contextMenuOpen = false;
                UpdateOverlayHitRegion();
                return;
            }

            m_contextMenuOpen = false;
            m_pendingContextMenu = false;
            UpdateOverlayHitRegion();
            if (cmd == CmdSearchOpen)
            {
                Dismiss();
                if (m_tracker) m_tracker->ArmLaunchForegroundPromotion(3500);
                if (!targetSearchSlot.pathOrUrl.empty())
                    SlotModel::LaunchPathOrUrl(targetSearchSlot.pathOrUrl, targetSearchSlot.arguments, targetSearchSlot.runAsAdmin);
            }
            else if (cmd == CmdSearchRunAsAdmin)
            {
                Dismiss();
                if (!targetSearchSlot.pathOrUrl.empty())
                    SlotModel::LaunchRunAsAdmin(targetSearchSlot.pathOrUrl);
            }
            else if (cmd == CmdSearchOpenLocation)
            {
                Dismiss();
                if (!targetSearchSlot.pathOrUrl.empty())
                    SlotModel::RevealInExplorer(targetSearchSlot.pathOrUrl);
            }
            else if (cmd == CmdSearchTogglePin)
            {
                auto& pins = ActiveProfilePins();
                const bool currentlyPinnedVisible = (existingSearchPinIdx >= 0 &&
                    static_cast<size_t>(existingSearchPinIdx) < pins.size() &&
                    !pins[static_cast<size_t>(existingSearchPinIdx)].hiddenFromRing);
                if (currentlyPinnedVisible)
                {
                    pins.erase(pins.begin() + static_cast<ptrdiff_t>(existingSearchPinIdx));
                }
                else if (existingSearchPinIdx >= 0 && static_cast<size_t>(existingSearchPinIdx) < pins.size())
                {
                    pins[static_cast<size_t>(existingSearchPinIdx)].hiddenFromRing = false;
                }
                else if (!searchPinPath.empty())
                {
                    PinnedSlotConfig p;
                    p.id = L"pin-" + std::to_wstring(GetTickCount64());
                    p.kind = SlotKind::App;
                    p.label = targetSearchSlot.label;
                    p.pathOrUrl = searchPinPath;
                    p.runAsAdmin = targetSearchSlot.runAsAdmin;
                    p.hiddenFromRing = false;
                    pins.push_back(std::move(p));
                }
                m_config.PullFromDefaultProfileMirror();
                if (m_callbacks.saveAndReloadConfig)
                    m_callbacks.saveAndReloadConfig(m_config);
            }
            else if (cmd == CmdNewCollection)
            {
                auto& pins = ActiveProfilePins();
                PinnedSlotConfig col;
                col.id = L"col-" + std::to_wstring(GetTickCount64());
                col.kind = SlotKind::Collection;
                col.label = L"Collection " + std::to_wstring(pins.size() + 1);
                pins.push_back(std::move(col));
                m_config.PullFromDefaultProfileMirror();
                if (m_callbacks.saveAndReloadConfig)
                    m_callbacks.saveAndReloadConfig(m_config);
            }
            else if (cmd == CmdToggleTopBar)
            {
                Dismiss();
                if (m_callbacks.onToggleTopBarRequested) m_callbacks.onToggleTopBarRequested();
            }
            else if (cmd == CmdToggleMediaIsland)
            {
                Dismiss();
                if (m_callbacks.onToggleMediaIslandRequested) m_callbacks.onToggleMediaIslandRequested();
            }
            else
            {
                ExecuteSlotContextCommand(cmd, targetSearchSlot, hasSearchSlot);
            }
            break;
        }
    }

    int RingOverlay::PinnedVisibleSlotCount() const noexcept
    {
        int count = 0;
        for (const auto& s : m_visibleSlots)
        {
            if (!s.isPinned)
                break;
            ++count;
        }
        return count;
    }

    void RingOverlay::ResetDragSpringState() noexcept
    {
        m_springSlotIndex = -1;
        m_springHoverStartQpc = 0;
        m_springTriggered = false;
        m_springPulseScale = 1.0;
    }

    void RingOverlay::EnsureAnimTimerRunning()
    {
        if (!m_animTimerRunning && m_hwnd)
        {
            SetTimer(m_hwnd, kAnimTimerId, kAnimIntervalMs, nullptr);
            m_animTimerRunning = true;
        }
    }

    bool RingOverlay::CanSlotSpringLoad(const RingSlot& slot) const noexcept
    {
        return slot.kind == SlotKind::App || slot.kind == SlotKind::Folder;
    }

    void RingOverlay::TriggerSpringLoadForSlot(int slotIndex)
    {
        if (slotIndex < 0 || slotIndex >= static_cast<int>(m_visibleSlots.size()))
            return;

        const RingSlot slotCopy = m_visibleSlots[static_cast<size_t>(slotIndex)];
        const bool hasWin = !slotCopy.windows.empty();
        const WindowEntry winCopy = hasWin ? slotCopy.windows.front() : WindowEntry{};
        Dismiss();
        if (hasWin && winCopy.hwnd && m_tracker)
        {
            m_tracker->ActivateWindow(winCopy.hwnd, false, false);
        }
        else if (!slotCopy.pathOrUrl.empty())
        {
            SlotModel::LaunchPathOrUrl(slotCopy.pathOrUrl, slotCopy.arguments, slotCopy.runAsAdmin);
        }
    }

    void RingOverlay::CancelPendingPressAndReorder(bool revertVisualOrder)
    {
        if (revertVisualOrder && m_reorderActive &&
            m_reorderFromIndex >= 0 && m_reorderCurrentIndex >= 0 &&
            m_reorderFromIndex != m_reorderCurrentIndex)
        {
            ReorderVectorElement(m_visibleSlots, static_cast<size_t>(m_reorderCurrentIndex), static_cast<size_t>(m_reorderFromIndex));
            ReorderVectorElement(m_allSlots, static_cast<size_t>(m_reorderCurrentIndex), static_cast<size_t>(m_reorderFromIndex));
            ReorderVectorElement(m_slotScales, static_cast<size_t>(m_reorderCurrentIndex), static_cast<size_t>(m_reorderFromIndex));
        }
        m_pressKind = PressKind::None;
        m_pressSlotIndex = -1;
        m_pressSubIndex = -1;
        m_pressStartTick = 0;
        m_orbitalPressedIndex = -1;
        m_pressOnCloseButton = false;
        m_reorderActive = false;
        m_reorderWasUnpinned = false;
        m_reorderFromIndex = -1;
        m_reorderCurrentIndex = -1;
        if (m_hwnd && GetCapture() == m_hwnd)
            ReleaseCapture();
        UpdateOverlayHitRegion();
        if (m_isOpen)
            Render();
    }

    void RingOverlay::OnDragEnterOverlay()
    {
        m_dragActive = true;
        m_dragOverCenter = false;
        ResetDragSpringState();
        ClearSubmenu();
        UpdateOverlayHitRegion();
        Render();
    }

    void RingOverlay::OnDragOverOverlay(POINT screenPt)
    {
        const double dx = (screenPt.x - m_centerScreenPhysical.x) / m_dpiScale;
        const double dy = (screenPt.y - m_centerScreenPhysical.y) / m_dpiScale;
        const double dist = std::hypot(dx, dy);
        const RingGeometry geom = ActiveGeometry();
        const double pinRadiusDip = (std::max)(m_config.deadzoneDip + 20.0, geom.holeRadius - 4.0);

        const bool overCenter = (dist <= pinRadiusDip);
        const int nextIndex = overCenter
            ? -1
            : CalculateSectorIndex(dx, dy, static_cast<int>(m_visibleSlots.size()), pinRadiusDip);

        const bool slotChanged = (overCenter != m_dragOverCenter || nextIndex != m_selectedIndex);
        m_dragOverCenter = overCenter;
        m_selectedIndex = nextIndex;

        if (nextIndex >= 0 && nextIndex < static_cast<int>(m_visibleSlots.size()) &&
            CanSlotSpringLoad(m_visibleSlots[static_cast<size_t>(nextIndex)]))
        {
            if (nextIndex != m_springSlotIndex)
            {
                m_springSlotIndex = nextIndex;
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                m_springHoverStartQpc = now.QuadPart;
                m_springTriggered = false;
                m_springPulseScale = 1.0;
            }
            EnsureAnimTimerRunning();
        }
        else
        {
            ResetDragSpringState();
        }

        if (slotChanged)
        {
            for (size_t i = 0; i < m_slotScales.size(); ++i)
                m_slotScales[i] = (static_cast<int>(i) == m_selectedIndex) ? kSelectedSlotScale : kIdleSlotScale;
            Render();
        }
    }

    void RingOverlay::OnDragLeaveOverlay()
    {
        m_dragActive = false;
        m_dragOverCenter = false;
        m_selectedIndex = -1;
        ResetDragSpringState();
        for (size_t i = 0; i < m_slotScales.size(); ++i)
            m_slotScales[i] = kIdleSlotScale;
        UpdateOverlayHitRegion();
        Render();
    }

    void RingOverlay::OnDropOverlay(POINT screenPt, std::vector<std::wstring> files, std::wstring text)
    {
        m_dragActive = false;
        m_dragOverCenter = false;
        ResetDragSpringState();
        UpdateOverlayHitRegion();

        const double dx = (screenPt.x - m_centerScreenPhysical.x) / m_dpiScale;
        const double dy = (screenPt.y - m_centerScreenPhysical.y) / m_dpiScale;
        const double distFromCenter = std::hypot(dx, dy);
        const double pinRadiusDip = (std::max)(m_config.deadzoneDip + 20.0, ActiveGeometry().holeRadius - 4.0);

        if (distFromCenter <= pinRadiusDip)
        {
            if (!files.empty())
            {
                auto& activePins = ActiveProfilePins();
                const ULONGLONG baseTick = GetTickCount64();
                for (size_t fi = 0; fi < files.size(); ++fi)
                {
                    const std::wstring& filePath = files[fi];
                    if (filePath.empty())
                        continue;
                    const DWORD attrs = GetFileAttributesW(filePath.c_str());
                    SlotKind kind = SlotKind::File;
                    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0)
                    {
                        kind = SlotKind::Folder;
                    }
                    else
                    {
                        const size_t dot = filePath.find_last_of(L'.');
                        const std::wstring ext = (dot != std::wstring::npos) ? filePath.substr(dot) : L"";
                        if (_wcsicmp(ext.c_str(), L".exe") == 0 || _wcsicmp(ext.c_str(), L".lnk") == 0)
                            kind = SlotKind::App;
                        else if (_wcsicmp(ext.c_str(), L".bat") == 0 || _wcsicmp(ext.c_str(), L".cmd") == 0 || _wcsicmp(ext.c_str(), L".ps1") == 0)
                            kind = SlotKind::Script;
                    }

                    const size_t slash = filePath.find_last_of(L"\\/");
                    std::wstring label = (slash != std::wstring::npos) ? filePath.substr(slash + 1) : filePath;
                    if (kind == SlotKind::App && IsExplorerExecutablePath(filePath))
                    {
                        label = L"File Explorer";
                    }
                    else if (kind != SlotKind::Folder)
                    {
                        const size_t dot = label.find_last_of(L'.');
                        if (dot != std::wstring::npos && dot > 0)
                            label.resize(dot);
                    }

                    PinnedSlotConfig pin;
                    pin.id = L"pin-" + std::to_wstring(baseTick + fi);
                    pin.kind = kind;
                    pin.label = label;
                    pin.pathOrUrl = filePath;
                    activePins.push_back(std::move(pin));
                }
                m_config.PullFromDefaultProfileMirror();
                if (m_callbacks.saveAndReloadConfig)
                    m_callbacks.saveAndReloadConfig(m_config);
            }
            else if (!text.empty() && (text.rfind(L"http://", 0) == 0 || text.rfind(L"https://", 0) == 0))
            {
                const std::wstring pinId = L"site-" + std::to_wstring(GetTickCount64());
                PinnedSlotConfig pin;
                pin.id = pinId;
                pin.kind = SlotKind::Website;
                pin.label = text;
                pin.pathOrUrl = text;
                ActiveProfilePins().push_back(pin);
                m_config.PullFromDefaultProfileMirror();
                if (m_callbacks.saveAndReloadConfig)
                    m_callbacks.saveAndReloadConfig(m_config);

                const HWND overlayHwnd = m_hwnd;
                const std::wstring activeProfId = m_activeProfileId;
                const std::wstring profPath = SwitcherConfig::ProfileFilePath(activeProfId);
                SlotModel::FetchFaviconAsync(text, [overlayHwnd, profPath, pinId, activeProfId](std::wstring relPath) {
                    if (relPath.empty())
                        return;
                    RingProfileConfig prof;
                    if (!RingProfileConfig::LoadFromFile(profPath, prof, activeProfId))
                        return;
                    bool updated = false;
                    for (auto& s : prof.pinnedSlots)
                    {
                        if (s.id == pinId)
                        {
                            s.iconCacheFile = relPath;
                            updated = true;
                            break;
                        }
                    }
                    if (updated && prof.SaveToFile(profPath) && overlayHwnd && IsWindow(overlayHwnd))
                        PostMessageW(overlayHwnd, WM_APP + 50, 0, 0);
                });
            }
            Render();
            return;
        }

        if (!files.empty())
        {
            const int dropIdx = CalculateSectorIndex(dx, dy, static_cast<int>(m_visibleSlots.size()), pinRadiusDip);
            if (dropIdx >= 0 && dropIdx < static_cast<int>(m_visibleSlots.size()))
            {
                const RingSlot target = m_visibleSlots[static_cast<size_t>(dropIdx)];
                Dismiss();
                if (target.kind == SlotKind::RecycleBin)
                {
                    SlotModel::SendToRecycleBin(files);
                }
                else if (target.kind == SlotKind::Folder && !target.pathOrUrl.empty())
                {
                    SlotModel::CopyFilesToFolder(files, target.pathOrUrl);
                }
                else if ((target.kind == SlotKind::App || target.kind == SlotKind::Script) && !target.pathOrUrl.empty())
                {
                    std::wstring args;
                    for (const auto& f : files)
                    {
                        if (!args.empty())
                            args.push_back(L' ');
                        args += L"\"" + f + L"\"";
                    }
                    SlotModel::LaunchPathOrUrl(target.pathOrUrl, args, target.runAsAdmin);
                }
                return;
            }
        }

        Dismiss();
    }

    LRESULT CALLBACK RingOverlay::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        auto* self = reinterpret_cast<RingOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE)
        {
            self = static_cast<RingOverlay*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->m_hwnd = hwnd;
        }
        if (self)
        {
            try { return self->HandleMessage(msg, wp, lp); }
            catch (...) {}
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT RingOverlay::HandleMessage(UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_NCHITTEST:
        {
            if (m_reorderActive)
                return HTCLIENT;
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            return IsPointInActiveBounds(pt) ? HTCLIENT : HTTRANSPARENT;
        }

        case WM_TIMER:
            if (wp == kAnimTimerId)
            {
                StepAnimations();
                return 0;
            }
            break;

        case WM_MOUSEMOVE:
        {
            if (GetCapture() == m_hwnd)
            {
                MSG queuedUp{};
                const bool hasQueuedLeftUp = PeekMessageW(&queuedUp, m_hwnd, WM_LBUTTONUP, WM_LBUTTONUP, PM_NOREMOVE) != FALSE;
                const bool leftDown = ((wp & MK_LBUTTON) != 0) || ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
                if (ShouldAutoReleaseOverlayCapture(true, leftDown, m_isOpen, m_isLockedOpen, hasQueuedLeftUp))
                    CancelPendingPressAndReorder(true);
            }
            if (!m_isOpen)
                return 0;

            POINT clientPt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            POINT screenPt = clientPt;
            ClientToScreen(m_hwnd, &screenPt);
            const PointD localDip{ clientPt.x / m_dpiScale, clientPt.y / m_dpiScale };

            if (m_pressKind == PressKind::SubmenuCard)
            {
                const double movedPx = std::hypot(
                    static_cast<double>(screenPt.x - m_pressScreenPt.x),
                    static_cast<double>(screenPt.y - m_pressScreenPt.y));
                if (movedPx >= 5.0 * m_dpiScale)
                {
                    std::wstring dragPath;
                    HWND snapWindowHwnd = nullptr;
                    if (m_expandedSlotIndex >= 0 && m_pressSubIndex >= 0 &&
                        m_pressSubIndex < static_cast<int>(m_submenuCards.size()))
                    {
                        const auto& card = m_submenuCards[static_cast<size_t>(m_pressSubIndex)];
                        if (card.subSlot &&
                            (card.subSlot->kind == SlotKind::File || card.subSlot->kind == SlotKind::Folder) &&
                            !card.subSlot->pathOrUrl.empty() &&
                            GetFileAttributesW(card.subSlot->pathOrUrl.c_str()) != INVALID_FILE_ATTRIBUTES)
                        {
                            dragPath = card.subSlot->pathOrUrl;
                        }
                        else if (card.window && card.window->hwnd && IsWindow(card.window->hwnd))
                        {
                            snapWindowHwnd = card.window->hwnd;
                        }
                    }

                    if (!dragPath.empty())
                    {
                        m_pressKind = PressKind::None;
                        m_pressSubIndex = -1;
                        m_pressStartTick = 0;
                        if (GetCapture() == m_hwnd)
                            ReleaseCapture();

                        ClearSubmenu();
                        m_selectedIndex = -1;
                        Render();
                        m_draggingOutFromRing = true;
                        UpdateOverlayHitRegion();
                        RingDropTarget::StartFileDragOut(nullptr, dragPath);
                        m_draggingOutFromRing = false;
                        UpdateOverlayHitRegion();
                        if (m_isOpen)
                            Dismiss();
                    }
                    else if (snapWindowHwnd && m_config.dragToSnapEnabled)
                    {
                        const ULONGLONG heldMs = GetTickCount64() - m_pressStartTick;
                        if (movedPx >= 10.0 * m_dpiScale &&
                            (heldMs >= static_cast<ULONGLONG>(m_config.dragToSnapHoldMs) || movedPx >= 24.0 * m_dpiScale))
                        {
                            m_pressKind = PressKind::None;
                            m_pressSubIndex = -1;
                            m_pressStartTick = 0;
                            if (GetCapture() == m_hwnd)
                                ReleaseCapture();
                            Dismiss();
                            if (m_callbacks.onStartOpenWindowSnapDrag)
                                m_callbacks.onStartOpenWindowSnapDrag(snapWindowHwnd, screenPt);
                        }
                    }
                }
                return 0;
            }

            if (m_pressKind == PressKind::RingSlot)
            {
                const int pinnedCount = PinnedVisibleSlotCount();
                const int totalSlots = static_cast<int>(m_visibleSlots.size());
                const double movedPx = std::hypot(
                    static_cast<double>(screenPt.x - m_pressScreenPt.x),
                    static_cast<double>(screenPt.y - m_pressScreenPt.y));
                const ULONGLONG heldMs = GetTickCount64() - m_pressStartTick;
                const RingGeometry geom = ActiveGeometry();
                const double distDip = std::hypot(localDip.x - kCenterDip, localDip.y - kCenterDip);

                // Unpinned running slots start Drag-to-Snap immediately when dragToSnapEnabled is active.
                if (m_config.dragToSnapEnabled && m_pressSlotIndex >= pinnedCount &&
                    m_pressSlotIndex < totalSlots)
                {
                    if (movedPx >= 10.0 * m_dpiScale &&
                        (heldMs >= static_cast<ULONGLONG>(m_config.dragToSnapHoldMs) || movedPx >= 24.0 * m_dpiScale))
                    {
                        HWND targetHwnd = nullptr;
                        const auto& slot = m_visibleSlots[static_cast<size_t>(m_pressSlotIndex)];
                        if (!slot.windows.empty() && IsWindow(slot.windows[0].hwnd))
                            targetHwnd = slot.windows[0].hwnd;
                        m_pressKind = PressKind::None;
                        m_pressSlotIndex = -1;
                        m_pressStartTick = 0;
                        if (GetCapture() == m_hwnd)
                            ReleaseCapture();
                        if (targetHwnd)
                        {
                            Dismiss();
                            if (m_callbacks.onStartOpenWindowSnapDrag)
                                m_callbacks.onStartOpenWindowSnapDrag(targetHwnd, screenPt);
                        }
                    }
                    return 0;
                }

                // Pinned slots: reorder inside ring; tear-off outside outerRadius + threshold transitions to Drag-to-Snap.
                const double tearOffRadiusDip = geom.outerRadius + static_cast<double>(m_config.dragToSnapTearOffDip);
                if (m_config.dragToSnapEnabled &&
                    m_pressSlotIndex >= 0 && m_pressSlotIndex < pinnedCount &&
                    m_filterQuery.empty() && !m_searchArcActive &&
                    movedPx >= 10.0 * m_dpiScale &&
                    distDip >= tearOffRadiusDip &&
                    heldMs >= static_cast<ULONGLONG>(m_config.dragToSnapHoldMs))
                {
                    const int activeIdx = m_reorderActive ? m_reorderCurrentIndex : m_pressSlotIndex;
                    if (activeIdx >= 0 && activeIdx < totalSlots)
                    {
                        const RingSlot slotCopy = m_visibleSlots[static_cast<size_t>(activeIdx)];
                        HWND openHwnd = (!slotCopy.windows.empty() && IsWindow(slotCopy.windows[0].hwnd))
                            ? slotCopy.windows[0].hwnd
                            : nullptr;
                        const bool canClosedSnap = !openHwnd && m_config.dragToSnapLaunchClosed &&
                            slotCopy.pathOrUrl.rfind(L"winrings://", 0) != 0 &&
                            (slotCopy.kind == SlotKind::App || slotCopy.kind == SlotKind::Folder ||
                             slotCopy.kind == SlotKind::RecycleBin || slotCopy.kind == SlotKind::Website);

                        if (openHwnd || canClosedSnap)
                        {
                            CancelPendingPressAndReorder(true);
                            if (GetCapture() == m_hwnd)
                                ReleaseCapture();
                            Dismiss();
                            if (openHwnd)
                            {
                                if (m_callbacks.onStartOpenWindowSnapDrag)
                                    m_callbacks.onStartOpenWindowSnapDrag(openHwnd, screenPt);
                            }
                            else
                            {
                                if (m_callbacks.onStartClosedAppSnapDrag)
                                    m_callbacks.onStartClosedAppSnapDrag(slotCopy.kind, slotCopy.label, slotCopy.pathOrUrl, screenPt);
                            }
                            return 0;
                        }
                    }
                }

                if (!m_reorderActive)
                {
                    if (movedPx >= 6.0 * m_dpiScale &&
                        m_pressSlotIndex >= 0 && m_pressSlotIndex < totalSlots &&
                        totalSlots > 1 && m_filterQuery.empty() && !m_searchArcActive)
                    {
                        const bool isUnpinned = !m_visibleSlots[static_cast<size_t>(m_pressSlotIndex)].isPinned;
                        if ((!m_config.dragToSnapEnabled && isUnpinned) || (!isUnpinned && pinnedCount > 1))
                        {
                            m_reorderActive = true;
                            m_reorderWasUnpinned = isUnpinned;
                            m_reorderFromIndex = m_pressSlotIndex;
                            m_reorderCurrentIndex = m_pressSlotIndex;
                            m_reorderCursorDip = localDip;
                            ClearSubmenu();
                            UpdateOverlayHitRegion();
                            Render();
                        }
                    }
                }
                if (m_reorderActive)
                {
                    m_reorderCursorDip = localDip;
                    const int targetIdx = m_reorderWasUnpinned
                        ? ComputeUnpinnedDragTargetIndex(
                            localDip.x - kCenterDip,
                            localDip.y - kCenterDip,
                            pinnedCount,
                            totalSlots)
                        : ComputeReorderTargetSlotIndex(
                            localDip.x - kCenterDip,
                            localDip.y - kCenterDip,
                            pinnedCount,
                            totalSlots);
                    if (targetIdx != m_reorderCurrentIndex &&
                        targetIdx >= 0 && targetIdx < totalSlots)
                    {
                        ReorderVectorElement(m_visibleSlots, static_cast<size_t>(m_reorderCurrentIndex), static_cast<size_t>(targetIdx));
                        ReorderVectorElement(m_allSlots, static_cast<size_t>(m_reorderCurrentIndex), static_cast<size_t>(targetIdx));
                        ReorderVectorElement(m_slotScales, static_cast<size_t>(m_reorderCurrentIndex), static_cast<size_t>(targetIdx));
                        m_reorderCurrentIndex = targetIdx;
                        m_selectedIndex = targetIdx;
                    }
                    Render();
                }
                return 0;
            }

            if (m_pressKind == PressKind::CenterDeadzone)
                return 0;

            if (!m_contextMenuOpen && !m_dragActive && !m_reorderActive)
            {
                if (!m_hasLastPointer || screenPt.x != m_lastPointerPhysical.x || screenPt.y != m_lastPointerPhysical.y)
                    UpdatePointer(screenPt.x, screenPt.y);
            }
            return 0;
        }

        case WM_LBUTTONDOWN:
        {
            if (!m_isOpen || !m_isLockedOpen || m_dragActive || m_contextMenuOpen)
            {
                if (GetCapture() == m_hwnd)
                    ReleaseCapture();
                return 0;
            }
            POINT clientPt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            POINT screenPt = clientPt;
            ClientToScreen(m_hwnd, &screenPt);
            if (!IsPointInActiveBounds(screenPt))
            {
                SyncOverlayClickThrough(&screenPt);
                return 0;
            }
            if (!m_hasLastPointer && m_selectedIndex < 0 && m_selectedSubIndex < 0)
                UpdatePointer(screenPt.x, screenPt.y);
            const PointD localDip{ clientPt.x / m_dpiScale, clientPt.y / m_dpiScale };

            if (m_orbitalOpen)
            {
                const int hitOrb = HitTestOrbitalMenu(localDip, m_orbitalGeom, static_cast<int>(m_orbitalItems.size()));
                if (hitOrb >= 0)
                {
                    m_pressKind = PressKind::OrbitalItem;
                    m_orbitalPressedIndex = hitOrb;
                    SetCapture(m_hwnd);
                }
                else
                {
                    CloseOrbitalMenu(false);
                }
                return 0;
            }

            const int hitSub = HitTestSubmenu(localDip);
            if (hitSub >= 0 && hitSub < static_cast<int>(m_submenuCards.size()))
            {
                m_pressKind = PressKind::SubmenuCard;
                m_pressSubIndex = hitSub;
                m_pressSlotIndex = -1;
                m_pressScreenPt = screenPt;
                m_pressStartTick = GetTickCount64();
                m_selectedSubIndex = hitSub;
                m_pressOnCloseButton = false;
                const auto& card = m_submenuCards[static_cast<size_t>(hitSub)];
                if (card.window)
                {
                    const RectD scaled = (static_cast<size_t>(hitSub) < m_submenuCardRects.size())
                        ? m_submenuCardRects[static_cast<size_t>(hitSub)]
                        : card.boundsDip;
                    m_pressOnCloseButton = HitTestPipCloseButton(localDip, scaled, m_submenuIsTitleColumn);
                }
                SetCapture(m_hwnd);
                return 0;
            }

            const double dx = localDip.x - kCenterDip;
            const double dy = localDip.y - kCenterDip;
            const double dist = std::hypot(dx, dy);
            if (dist <= m_config.deadzoneDip)
            {
                m_pressKind = PressKind::CenterDeadzone;
                m_pressSlotIndex = -1;
                m_pressSubIndex = -1;
                m_pressScreenPt = screenPt;
                m_pressStartTick = GetTickCount64();
                SetCapture(m_hwnd);
                return 0;
            }

            const RingGeometry geom = ActiveGeometry();
            if (IsRingSlotPressWithinOuterRadius(dist, m_config.deadzoneDip, geom.outerRadius))
            {
                const int hitSlot = CalculateSectorIndex(dx, dy, static_cast<int>(m_visibleSlots.size()), m_config.deadzoneDip);
                if (hitSlot >= 0)
                {
                    m_pressKind = PressKind::RingSlot;
                    m_pressSlotIndex = hitSlot;
                    m_pressSubIndex = -1;
                    m_pressScreenPt = screenPt;
                    m_pressStartTick = GetTickCount64();
                    m_selectedIndex = hitSlot;
                    SetCapture(m_hwnd);
                }
            }
            return 0;
        }

        case WM_LBUTTONUP:
        {
            // IMPORTANT: Never call ReleaseCapture() before snapshotting/clearing m_reorderActive and
            // m_pressKind! ReleaseCapture() synchronously sends WM_CAPTURECHANGED into HandleMessage(),
            // which calls CancelPendingPressAndReorder(true) if press/reorder state is still active.
            if (!m_isLockedOpen)
            {
                m_pressKind = PressKind::None;
                m_pressSlotIndex = -1;
                m_pressSubIndex = -1;
                m_pressOnCloseButton = false;
                m_reorderActive = false;
                if (GetCapture() == m_hwnd)
                    ReleaseCapture();
                return 0;
            }

            POINT clientPt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            POINT screenPt = clientPt;
            ClientToScreen(m_hwnd, &screenPt);
            const PointD localDip{ clientPt.x / m_dpiScale, clientPt.y / m_dpiScale };
            const double dist = std::hypot(localDip.x - kCenterDip, localDip.y - kCenterDip);

            if (m_reorderActive)
            {
                const int fromIdx = m_reorderFromIndex;
                const int toIdx = m_reorderCurrentIndex;
                const bool wasUnpinned = m_reorderWasUnpinned;
                m_reorderActive = false;
                m_reorderWasUnpinned = false;
                m_reorderFromIndex = -1;
                m_reorderCurrentIndex = -1;
                m_pressKind = PressKind::None;
                m_pressSlotIndex = -1;
                m_pressStartTick = 0;
                UpdateOverlayHitRegion();
                if (GetCapture() == m_hwnd)
                    ReleaseCapture();

                auto& activePins = ActiveProfilePins();
                std::vector<bool> hiddenFlags;
                hiddenFlags.reserve(activePins.size());
                for (const auto& p : activePins)
                    hiddenFlags.push_back(p.hiddenFromRing);

                if (wasUnpinned)
                {
                    if (toIdx >= 0 && toIdx < static_cast<int>(m_visibleSlots.size()))
                    {
                        const RingSlot& moved = m_visibleSlots[static_cast<size_t>(toIdx)];
                        if (!moved.pathOrUrl.empty())
                        {
                            PinnedSlotConfig newPin;
                            newPin.id = L"pin-" + std::to_wstring(GetTickCount64());
                            newPin.kind = moved.kind;
                            newPin.label = moved.label;
                            newPin.pathOrUrl = moved.pathOrUrl;
                            newPin.runAsAdmin = moved.runAsAdmin;
                            const size_t insertPos = MapVisiblePinnedInsertPosToConfigIndex(
                                hiddenFlags, static_cast<size_t>(toIdx));
                            activePins.insert(
                                activePins.begin() + static_cast<ptrdiff_t>((std::min)(insertPos, activePins.size())),
                                std::move(newPin));
                            m_config.PullFromDefaultProfileMirror();
                            if (m_callbacks.saveAndReloadConfig)
                                m_callbacks.saveAndReloadConfig(m_config);
                        }
                    }
                }
                else if (fromIdx >= 0 && toIdx >= 0 && fromIdx != toIdx)
                {
                    const size_t cfgFrom = MapVisiblePinnedIndexToConfigIndex(hiddenFlags, static_cast<size_t>(fromIdx));
                    const size_t cfgTo = MapVisiblePinnedIndexToConfigIndex(hiddenFlags, static_cast<size_t>(toIdx));
                    if (cfgFrom < activePins.size() && cfgTo < activePins.size() && cfgFrom != cfgTo)
                    {
                        ReorderVectorElement(activePins, cfgFrom, cfgTo);
                        m_config.PullFromDefaultProfileMirror();
                        if (m_callbacks.saveAndReloadConfig)
                            m_callbacks.saveAndReloadConfig(m_config);
                    }
                }
                Render();
                return 0;
            }

            const PressKind kind = m_pressKind;
            const int pressedSub = m_pressSubIndex;
            const int pressedOrb = m_orbitalPressedIndex;
            const bool pressedCloseBtn = m_pressOnCloseButton;
            m_pressKind = PressKind::None;
            m_pressSlotIndex = -1;
            m_pressSubIndex = -1;
            m_pressStartTick = 0;
            m_orbitalPressedIndex = -1;
            m_pressOnCloseButton = false;
            if (GetCapture() == m_hwnd)
                ReleaseCapture();

            if (kind == PressKind::OrbitalItem)
            {
                const int hitOrb = HitTestOrbitalMenu(localDip, m_orbitalGeom, static_cast<int>(m_orbitalItems.size()));
                if (hitOrb >= 0 && hitOrb == pressedOrb && hitOrb < static_cast<int>(m_orbitalItems.size()))
                {
                    const UINT cmd = m_orbitalItems[static_cast<size_t>(hitOrb)].id;
                    const RingSlot slotCopy = m_orbitalTargetSlot;
                    CloseOrbitalMenu(true);
                    ExecuteSlotContextCommand(cmd, slotCopy, false);
                }
                return 0;
            }

            if (kind == PressKind::CenterDeadzone)
            {
                if (dist <= m_config.deadzoneDip)
                    HandleEscapeKey();
                return 0;
            }
            if (kind == PressKind::SubmenuCard)
            {
                if (pressedCloseBtn && pressedSub >= 0 && pressedSub < static_cast<int>(m_submenuCards.size()))
                {
                    const auto& card = m_submenuCards[static_cast<size_t>(pressedSub)];
                    if (card.window)
                    {
                        const RectD scaled = (static_cast<size_t>(pressedSub) < m_submenuCardRects.size())
                            ? m_submenuCardRects[static_cast<size_t>(pressedSub)]
                            : card.boundsDip;
                        if (HitTestPipCloseButton(localDip, scaled, m_submenuIsTitleColumn, 4.0))
                            CloseSubmenuWindowAt(pressedSub);
                    }
                    return 0;
                }
                const int hitSub = HitTestSubmenu(localDip);
                if (hitSub >= 0 && hitSub < static_cast<int>(m_submenuCards.size()))
                {
                    m_selectedSubIndex = hitSub;
                    CommitSelectionAndClose();
                }
                return 0;
            }
            if (kind == PressKind::RingSlot)
            {
                if (dist <= m_config.deadzoneDip)
                {
                    HandleEscapeKey();
                    return 0;
                }
                const int releaseSlot = CalculateSectorIndex(
                    localDip.x - kCenterDip, localDip.y - kCenterDip,
                    static_cast<int>(m_visibleSlots.size()), m_config.deadzoneDip);
                if (releaseSlot >= 0)
                {
                    m_selectedIndex = releaseSlot;
                    CommitSelectionAndClose();
                }
                return 0;
            }
            return 0;
        }

        case WM_RBUTTONUP:
        {
            if (!m_isOpen)
                return 0;
            POINT clientPt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            POINT screenPt = clientPt;
            ClientToScreen(m_hwnd, &screenPt);
            if (!IsPointInActiveBounds(screenPt))
                return 0;
            if (m_contextMenuOpen)
            {
                m_pendingContextMenu = true;
                m_pendingContextMenuPt = screenPt;
                DismissActiveContextFlyout();
                return 0;
            }
            if (m_orbitalOpen)
            {
                const PointD localDip{ clientPt.x / m_dpiScale, clientPt.y / m_dpiScale };
                const int hitOrb = HitTestOrbitalMenu(localDip, m_orbitalGeom, static_cast<int>(m_orbitalItems.size()));
                if (hitOrb == -2)
                {
                    CloseOrbitalMenu(false);
                    return 0;
                }
                const double dist = std::hypot(localDip.x - kCenterDip, localDip.y - kCenterDip);
                if (dist <= m_config.deadzoneDip)
                {
                    CloseOrbitalMenu(true);
                    ShowContextMenuAt(screenPt);
                    return 0;
                }
                const int hitSlot = CalculateSectorIndex(
                    localDip.x - kCenterDip, localDip.y - kCenterDip,
                    static_cast<int>(m_visibleSlots.size()), m_config.deadzoneDip);
                if (hitSlot >= 0 && hitSlot != m_orbitalSlotIndex)
                    OpenOrbitalMenuForSlot(hitSlot);
                else
                    CloseOrbitalMenu(false);
                return 0;
            }
            ShowContextMenuAt(screenPt);
            return 0;
        }

        case WM_APP + 50:
            if (m_callbacks.saveAndReloadConfig)
            {
                m_config = SwitcherConfig::LoadOrCreate();
                m_callbacks.saveAndReloadConfig(m_config);
            }
            return 0;

        case WM_CAPTURECHANGED:
            if (m_reorderActive || m_pressKind != PressKind::None)
                CancelPendingPressAndReorder(true);
            break;

        default:
            break;
        }
        return DefWindowProcW(m_hwnd, msg, wp, lp);
    }
} // namespace winrings
