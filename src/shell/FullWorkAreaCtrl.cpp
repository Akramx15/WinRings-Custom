#include "FullWorkAreaCtrl.h"

#include <dwmapi.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#include "../shared/ElevationUtil.h"
#include "../shared/SlotMatching.h"
#include "ShellController.h"

namespace winrings
{
    namespace
    {
        constexpr wchar_t kClassName[] = L"WinRings.FullWorkArea.v1";
        constexpr wchar_t kBridgeClass[] = L"Windows.UI.Composition.DesktopWindowContentBridge";
        constexpr GUID kGuidConsoleDisplayState =
        { 0x6fe69556u, 0x704au, 0x47a0u, { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u } };

        constexpr UINT_PTR kTimerWorkArea = 41;
        constexpr UINT_PTR kTimerTray = 42;
        constexpr UINT_PTR kTimerVerify = 43;

        constexpr int kHkToggleHide = 4101;
        constexpr int kHkToggleCenter = 4102;

        using SystemParametersInfoWFn = BOOL(WINAPI*)(UINT, UINT, PVOID, UINT);

        struct PatchedSpiSlot
        {
            volatile ULONG_PTR* slotAddr = nullptr;
            ULONG_PTR origFunc = 0;
        };

        std::atomic<bool> g_spiHookActive{ false };
        std::atomic<bool> g_spiBypass{ false };
        std::atomic<int> g_spiInFlight{ 0 };
        std::atomic<SystemParametersInfoWFn> g_origSpi{ nullptr };
        std::atomic<ULONGLONG> g_lastSpiLogTick{ 0 };
        std::mutex g_spiHookMutex;
        std::vector<PatchedSpiSlot> g_patchedSpiSlots;
        HMODULE g_hookedExplorerMod = nullptr;
        HMODULE g_hookedTaskbarMod = nullptr;

        struct ScopedSpiInFlight
        {
            ScopedSpiInFlight() noexcept { g_spiInFlight.fetch_add(1, std::memory_order_acq_rel); }
            ~ScopedSpiInFlight() { g_spiInFlight.fetch_sub(1, std::memory_order_acq_rel); }
        };

        struct ScopedSpiBypass
        {
            bool prev = false;
            ScopedSpiBypass() noexcept : prev(g_spiBypass.exchange(true, std::memory_order_acq_rel)) {}
            ~ScopedSpiBypass() { g_spiBypass.store(prev, std::memory_order_release); }
        };

        BOOL WINAPI Hooked_SystemParametersInfoW(UINT uiAction, UINT uiParam, PVOID pvParam, UINT fWinIni)
        {
            ScopedSpiInFlight guard;
            SystemParametersInfoWFn orig = g_origSpi.load(std::memory_order_acquire);
            if (!orig)
                orig = &::SystemParametersInfoW;

            if (g_spiHookActive.load(std::memory_order_acquire) &&
                !g_spiBypass.load(std::memory_order_acquire) &&
                uiAction == SPI_SETWORKAREA &&
                pvParam != nullptr)
            {
                RECT req{};
                std::memcpy(&req, pvParam, sizeof(req));
                HMONITOR hMon = MonitorFromRect(&req, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{ sizeof(mi) };
                if (hMon && GetMonitorInfoW(hMon, &mi) &&
                    ShouldOverrideWorkAreaToFullMonitor(
                        static_cast<int>(mi.rcMonitor.left),
                        static_cast<int>(mi.rcMonitor.top),
                        static_cast<int>(mi.rcMonitor.right),
                        static_cast<int>(mi.rcMonitor.bottom),
                        static_cast<int>(req.left),
                        static_cast<int>(req.top),
                        static_cast<int>(req.right),
                        static_cast<int>(req.bottom)))
                {
                    const bool alreadyFull = EqualRect(&mi.rcWork, &mi.rcMonitor) != FALSE;
                    const ULONGLONG now = GetTickCount64();
                    ULONGLONG prevLog = g_lastSpiLogTick.load(std::memory_order_relaxed);
                    if (prevLog == 0 || (now - prevLog) >= 2000ull)
                    {
                        if (g_lastSpiLogTick.compare_exchange_strong(prevLog, now, std::memory_order_acq_rel))
                        {
                            ShellDiagLog(L"FullWorkArea",
                                L"IAT SPI_SETWORKAREA (%ld,%ld,%ld,%ld) -> %s (%ld,%ld,%ld,%ld)",
                                req.left, req.top, req.right, req.bottom,
                                alreadyFull ? L"noop-already-full" : L"override-full-monitor",
                                mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom);
                        }
                    }

                    if (alreadyFull)
                        return TRUE;

                    RECT fullRc = mi.rcMonitor;
                    return orig(uiAction, uiParam, &fullRc, fWinIni);
                }
            }

            return orig(uiAction, uiParam, pvParam, fWinIni);
        }

        void PatchModuleIatForSpi(HMODULE mod, const wchar_t* modLabel) noexcept
        {
            if (!mod || (reinterpret_cast<uintptr_t>(mod) & 3u) != 0)
                return;

            BYTE* base = reinterpret_cast<BYTE*>(mod);
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000)
                return;

            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE ||
                nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC ||
                nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT)
            {
                return;
            }

            const DWORD sizeOfImage = nt->OptionalHeader.SizeOfImage;
            const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
            if (dir.VirtualAddress == 0 ||
                dir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR) ||
                dir.VirtualAddress >= sizeOfImage)
            {
                return;
            }

            const DWORD maxDescBytes = (std::min)(dir.Size, sizeOfImage - dir.VirtualAddress);
            const ULONG_PTR hookAddr = reinterpret_cast<ULONG_PTR>(&Hooked_SystemParametersInfoW);

            for (DWORD off = 0; off + sizeof(IMAGE_IMPORT_DESCRIPTOR) <= maxDescBytes; off += sizeof(IMAGE_IMPORT_DESCRIPTOR))
            {
                const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress + off);
                if (desc->Name == 0 && desc->FirstThunk == 0)
                    break;
                if (desc->Name == 0 || desc->FirstThunk == 0 || desc->OriginalFirstThunk == 0)
                    continue;
                if (desc->FirstThunk >= sizeOfImage || desc->OriginalFirstThunk >= sizeOfImage)
                    continue;

                const auto* origThunk = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + desc->OriginalFirstThunk);
                auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);

                for (size_t i = 0; ; ++i)
                {
                    const size_t thunkByteOff = i * sizeof(IMAGE_THUNK_DATA);
                    if (desc->OriginalFirstThunk + thunkByteOff + sizeof(IMAGE_THUNK_DATA) > sizeOfImage ||
                        desc->FirstThunk + thunkByteOff + sizeof(IMAGE_THUNK_DATA) > sizeOfImage)
                    {
                        break;
                    }
                    if (origThunk[i].u1.AddressOfData == 0 || iatThunk[i].u1.Function == 0)
                        break;
                    if (IMAGE_SNAP_BY_ORDINAL(origThunk[i].u1.Ordinal))
                        continue;

                    const ULONG_PTR nameRva = static_cast<ULONG_PTR>(origThunk[i].u1.AddressOfData);
                    if (nameRva + sizeof(WORD) + sizeof("SystemParametersInfoW") > sizeOfImage)
                        continue;

                    const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + nameRva);
                    if (std::strcmp(reinterpret_cast<const char*>(byName->Name), "SystemParametersInfoW") != 0)
                        continue;

                    volatile ULONG_PTR* slot = reinterpret_cast<volatile ULONG_PTR*>(&iatThunk[i].u1.Function);
                    const ULONG_PTR curVal = *slot;
                    if (curVal == 0 || curVal == hookAddr)
                        continue;

                    SystemParametersInfoWFn expectedOrig = nullptr;
                    g_origSpi.compare_exchange_strong(
                        expectedOrig,
                        reinterpret_cast<SystemParametersInfoWFn>(curVal),
                        std::memory_order_acq_rel);

                    DWORD oldProt = 0;
                    if (VirtualProtect(const_cast<ULONG_PTR*>(slot), sizeof(ULONG_PTR), PAGE_READWRITE, &oldProt))
                    {
                        const ULONG_PTR prevVal = reinterpret_cast<ULONG_PTR>(
                            InterlockedExchangePointer(
                                reinterpret_cast<PVOID volatile*>(slot),
                                reinterpret_cast<PVOID>(hookAddr)));
                        DWORD dummy = 0;
                        VirtualProtect(const_cast<ULONG_PTR*>(slot), sizeof(ULONG_PTR), oldProt, &dummy);
                        if (prevVal != hookAddr)
                            g_patchedSpiSlots.push_back(PatchedSpiSlot{ slot, prevVal });
                        ShellDiagLog(L"FullWorkArea",
                            L"Patched SystemParametersInfoW IAT in %s (slot=0x%p orig=0x%p)",
                            modLabel,
                            const_cast<const void*>(reinterpret_cast<const volatile void*>(slot)),
                            reinterpret_cast<void*>(prevVal));
                    }
                    else
                    {
                        ShellDiagLog(L"FullWorkArea",
                            L"VirtualProtect failed patching IAT in %s err=%lu",
                            modLabel, GetLastError());
                    }
                }
            }
        }

        void InstallWorkAreaIatHook() noexcept
        {
            std::lock_guard<std::mutex> lock(g_spiHookMutex);
            HMODULE hExplorer = GetModuleHandleW(nullptr);
            HMODULE hTaskbar = GetModuleHandleW(L"Taskbar.dll");
            if (hExplorer && hExplorer != g_hookedExplorerMod)
            {
                PatchModuleIatForSpi(hExplorer, L"explorer.exe");
                g_hookedExplorerMod = hExplorer;
            }
            if (hTaskbar && hTaskbar != g_hookedTaskbarMod)
            {
                PatchModuleIatForSpi(hTaskbar, L"Taskbar.dll");
                g_hookedTaskbarMod = hTaskbar;
            }
            g_spiHookActive.store(true, std::memory_order_release);
        }

        void UninstallWorkAreaIatHook() noexcept
        {
            g_spiHookActive.store(false, std::memory_order_release);
            const ULONG_PTR hookAddr = reinterpret_cast<ULONG_PTR>(&Hooked_SystemParametersInfoW);
            {
                std::lock_guard<std::mutex> lock(g_spiHookMutex);
                for (const auto& entry : g_patchedSpiSlots)
                {
                    if (!entry.slotAddr)
                        continue;
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQuery(const_cast<const ULONG_PTR*>(entry.slotAddr), &mbi, sizeof(mbi)) == sizeof(mbi) &&
                        mbi.State == MEM_COMMIT &&
                        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0 &&
                        *entry.slotAddr == hookAddr)
                    {
                        DWORD oldProt = 0;
                        if (VirtualProtect(const_cast<ULONG_PTR*>(entry.slotAddr), sizeof(ULONG_PTR), PAGE_READWRITE, &oldProt))
                        {
                            InterlockedExchangePointer(
                                reinterpret_cast<PVOID volatile*>(entry.slotAddr),
                                reinterpret_cast<PVOID>(entry.origFunc));
                            DWORD dummy = 0;
                            VirtualProtect(const_cast<ULONG_PTR*>(entry.slotAddr), sizeof(ULONG_PTR), oldProt, &dummy);
                        }
                    }
                }
                g_patchedSpiSlots.clear();
                g_hookedExplorerMod = nullptr;
                g_hookedTaskbarMod = nullptr;
            }
            for (int i = 0; i < 200 && g_spiInFlight.load(std::memory_order_acquire) > 0; ++i)
                Sleep(1);
        }

        struct BridgeCtx
        {
            HWND parent = nullptr;
            int trayLeft = 0;
            int trayTop = 0;
            int offsetX = 0;
            int width = 0;
            int height = 0;
            HWND firstBridge = nullptr;
            bool movedAny = false;
        };

        struct RefitEnumCtx
        {
            HWND selfHwnd = nullptr;
            HWND primaryTaskbar = nullptr;
            HMONITOR primaryMonitor = nullptr;
            int refitCount = 0;
            int elevatedCount = 0;
            bool needsRefit = false;
        };

        bool IsIgnoredRefitClass(const wchar_t* cls) noexcept
        {
            if (!cls || !cls[0])
                return true;
            if (wcsncmp(cls, L"WinRings.", 9) == 0)
                return true;
            static constexpr const wchar_t* kSkipClasses[] = {
                L"Shell_TrayWnd",
                L"Shell_SecondaryTrayWnd",
                L"Progman",
                L"WorkerW",
                L"EdgeUiInputTopWndClass",
                L"ImmersiveLauncher",
                L"MultitaskingViewFrame",
                L"Windows.UI.Core.CoreWindow"
            };
            for (const wchar_t* skip : kSkipClasses)
            {
                if (_wcsicmp(cls, skip) == 0)
                    return true;
            }
            return false;
        }

        bool IsWindowAboveInZOrder(HWND targetTop, HWND baseBelow) noexcept
        {
            if (!targetTop || !baseBelow || targetTop == baseBelow)
                return false;
            HWND cur = GetWindow(baseBelow, GW_HWNDPREV);
            for (int step = 0; cur && step < 256; ++step)
            {
                if (cur == targetTop)
                    return true;
                cur = GetWindow(cur, GW_HWNDPREV);
            }
            return false;
        }

        HWND FindTaskbarForMonitor(HMONITOR hMon, HWND primaryTaskbar, HMONITOR primaryMonitor) noexcept
        {
            if (primaryTaskbar && hMon == primaryMonitor)
                return primaryTaskbar;
            if (primaryTaskbar && MonitorFromWindow(primaryTaskbar, MONITOR_DEFAULTTONEAREST) == hMon)
                return primaryTaskbar;
            HWND sec = nullptr;
            while ((sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr)
            {
                if (MonitorFromWindow(sec, MONITOR_DEFAULTTONEAREST) == hMon)
                    return sec;
            }
            return nullptr;
        }

        bool IsFullscreenWindowCoveringPrimaryAboveTaskbar(HWND hTray) noexcept
        {
            if (!hTray || !IsWindow(hTray) || !IsWindowVisible(hTray))
                return false;

            HMONITOR primMon = MonitorFromWindow(hTray, MONITOR_DEFAULTTOPRIMARY);
            MONITORINFO mi{ sizeof(mi) };
            if (!GetMonitorInfoW(primMon, &mi))
                return false;

            HWND cur = GetWindow(hTray, GW_HWNDPREV);
            for (int step = 0; cur && step < 256; ++step, cur = GetWindow(cur, GW_HWNDPREV))
            {
                if (!IsWindowVisible(cur) || IsIconic(cur))
                    continue;

                const LONG_PTR exStyle = GetWindowLongPtrW(cur, GWL_EXSTYLE);
                if ((exStyle & WS_EX_TRANSPARENT) != 0)
                    continue;

                DWORD cloaked = 0;
                if (SUCCEEDED(DwmGetWindowAttribute(cur, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0)
                    continue;

                wchar_t cls[96]{};
                if (GetClassNameW(cur, cls, _countof(cls)) <= 0 || IsIgnoredRefitClass(cls))
                    continue;

                if (MonitorFromWindow(cur, MONITOR_DEFAULTTONEAREST) != primMon)
                    continue;

                RECT rc{};
                if (!GetWindowRect(cur, &rc))
                    continue;

                if (rc.left <= mi.rcMonitor.left + 2 &&
                    rc.top <= mi.rcMonitor.top + 2 &&
                    rc.right >= mi.rcMonitor.right - 2 &&
                    rc.bottom >= mi.rcMonitor.bottom - 2)
                {
                    return true;
                }
            }
            return false;
        }

        bool EvaluateMaximizedWindowRefit(
            HWND hwnd,
            const RefitEnumCtx& ctx,
            MaximizedRefitResult& outRefit) noexcept
        {
            outRefit = {};
            if (!hwnd || hwnd == ctx.selfHwnd ||
                !IsWindowVisible(hwnd) || IsIconic(hwnd) || !IsZoomed(hwnd) ||
                GetWindow(hwnd, GW_OWNER) != nullptr)
            {
                return false;
            }

            DWORD cloaked = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0)
                return false;

            wchar_t cls[96]{};
            if (GetClassNameW(hwnd, cls, _countof(cls)) <= 0 || IsIgnoredRefitClass(cls))
                return false;

            HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{ sizeof(mi) };
            if (!GetMonitorInfoW(hMon, &mi))
                return false;

            if (mi.rcWork.left != mi.rcMonitor.left ||
                mi.rcWork.top != mi.rcMonitor.top ||
                mi.rcWork.right != mi.rcMonitor.right ||
                mi.rcWork.bottom != mi.rcMonitor.bottom)
            {
                return false;
            }

            RECT winRc{};
            if (!GetWindowRect(hwnd, &winRc))
                return false;

            RECT extRc = winRc;
            if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &extRc, sizeof(extRc))))
                extRc = winRc;

            const bool hasCaptionStyle = (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION) != 0;
            const bool coversMonitor =
                extRc.left <= mi.rcMonitor.left + 2 &&
                extRc.top <= mi.rcMonitor.top + 2 &&
                extRc.right >= mi.rcMonitor.right - 2 &&
                extRc.bottom >= mi.rcMonitor.bottom - 2;

            HWND monTaskbar = FindTaskbarForMonitor(hMon, ctx.primaryTaskbar, ctx.primaryMonitor);
            HWND rootOwner = GetAncestor(hwnd, GA_ROOTOWNER);
            const bool isAboveTaskbar =
                (monTaskbar && IsWindowVisible(monTaskbar)) &&
                (IsWindowAboveInZOrder(hwnd, monTaskbar) ||
                 (rootOwner && rootOwner != hwnd && IsWindowAboveInZOrder(rootOwner, monTaskbar)));

            if (ShouldSkipRefitForFullscreenWindow(hasCaptionStyle, coversMonitor, isAboveTaskbar))
                return false;

            outRefit = ComputeMaximizedRefitRect(
                static_cast<int>(mi.rcMonitor.left),
                static_cast<int>(mi.rcMonitor.top),
                static_cast<int>(mi.rcMonitor.right),
                static_cast<int>(mi.rcMonitor.bottom),
                static_cast<int>(extRc.left),
                static_cast<int>(extRc.top),
                static_cast<int>(extRc.right),
                static_cast<int>(extRc.bottom),
                static_cast<int>(winRc.left),
                static_cast<int>(winRc.top),
                static_cast<int>(winRc.right),
                static_cast<int>(winRc.bottom));
            return outRefit.shouldRefit;
        }

        BOOL CALLBACK CheckRefitEnumProc(HWND hwnd, LPARAM lParam)
        {
            auto* ctx = reinterpret_cast<RefitEnumCtx*>(lParam);
            if (!ctx)
                return FALSE;
            MaximizedRefitResult refit{};
            if (EvaluateMaximizedWindowRefit(hwnd, *ctx, refit))
            {
                ctx->needsRefit = true;
                return FALSE;
            }
            return TRUE;
        }
    } // namespace

    FullWorkAreaCtrl* FullWorkAreaCtrl::s_instance = nullptr;

    FullWorkAreaCtrl::~FullWorkAreaCtrl()
    {
        Shutdown();
    }

    bool FullWorkAreaCtrl::Initialize(
        HMODULE shellModule,
        const SwitcherConfig& cfg,
        std::function<void()> onVisibilityChanged,
        std::function<void()> onPowerOrDisplayResume)
    {
        Shutdown();
        m_module = shellModule;
        m_config = cfg;
        m_onVisibilityChanged = std::move(onVisibilityChanged);
        m_onPowerOrDisplayResume = std::move(onPowerOrDisplayResume);
        s_instance = this;

        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = WndProc;
        wc.hInstance = m_module;
        wc.lpszClassName = kClassName;
        if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS)
            m_classRegistered = true;

        // Top-level hidden WS_POPUP (NOT HWND_MESSAGE) so WM_SETTINGCHANGE / WM_DISPLAYCHANGE /
        // WM_POWERBROADCAST / TaskbarCreated broadcasts are received reliably.
        m_hwnd = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kClassName,
            L"",
            WS_POPUP,
            0, 0, 0, 0,
            nullptr, nullptr, m_module, this);
        if (!m_hwnd)
            return false;

        m_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        m_lastDisplayState = 1;
        m_hDisplayNotify = RegisterPowerSettingNotification(
            m_hwnd, &kGuidConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);

        m_enabled = cfg.fullWorkAreaEnabled;
        m_centerMode = cfg.fullWorkAreaPillClip;
        m_hidden = false;

        if (m_enabled)
        {
            InstallWorkAreaIatHook();
            SyncHotkeys(cfg.fullWorkAreaHotkeys);
            ApplyFullWorkArea(true);
            if (m_centerMode)
                ApplyCenteredPill();
        }
        ShellDiagLog(L"FullWorkArea", L"Init enabled=%d pill=%d hotkeys=%d",
            m_enabled ? 1 : 0, m_centerMode ? 1 : 0, cfg.fullWorkAreaHotkeys ? 1 : 0);
        return true;
    }

    void FullWorkAreaCtrl::UpdateConfig(const SwitcherConfig& cfg)
    {
        const bool prevEnabled = m_enabled;
        const bool prevCenter = m_centerMode;
        m_config = cfg;
        m_enabled = cfg.fullWorkAreaEnabled;
        m_centerMode = cfg.fullWorkAreaPillClip;

        if (!m_hwnd)
            return;

        if (!m_enabled)
        {
            if (prevEnabled)
            {
                SyncHotkeys(false);
                KillTimer(m_hwnd, kTimerWorkArea);
                KillTimer(m_hwnd, kTimerTray);
                KillTimer(m_hwnd, kTimerVerify);
                UninstallWorkAreaIatHook();
                RestoreTaskbarLayout();
                RestoreDefaultWorkArea();
                if (m_onVisibilityChanged)
                    m_onVisibilityChanged();
            }
            return;
        }

        InstallWorkAreaIatHook();
        SyncHotkeys(cfg.fullWorkAreaHotkeys);
        ApplyFullWorkArea();

        if (!m_hidden)
        {
            if (m_centerMode)
            {
                m_trayBurstCount = 0;
                ApplyCenteredPill();
            }
            else if (prevCenter)
            {
                RestoreTaskbarLayout();
            }
        }
    }

    void FullWorkAreaCtrl::Shutdown()
    {
        SyncHotkeys(false);
        if (m_hDisplayNotify)
        {
            UnregisterPowerSettingNotification(m_hDisplayNotify);
            m_hDisplayNotify = nullptr;
        }
        if (m_hwnd)
        {
            KillTimer(m_hwnd, kTimerWorkArea);
            KillTimer(m_hwnd, kTimerTray);
            KillTimer(m_hwnd, kTimerVerify);
        }

        UninstallWorkAreaIatHook();

        if (m_enabled)
        {
            RestoreTaskbarLayout();
            RestoreDefaultWorkArea();
        }
        else
        {
            UnhookTray();
        }

        if (m_hwnd && IsWindow(m_hwnd))
        {
            DestroyWindow(m_hwnd);
            m_hwnd = nullptr;
        }
        if (m_classRegistered && m_module)
        {
            UnregisterClassW(kClassName, m_module);
            m_classRegistered = false;
        }
        if (s_instance == this)
            s_instance = nullptr;
        m_enabled = false;
        m_hidden = false;
        m_hTray = nullptr;
        m_lastShift = -1;
        m_lastIsTop = -1;
        m_lastDisplayState = 1;
        m_refittingWindows = false;
        m_onPowerOrDisplayResume = nullptr;
    }

    void FullWorkAreaCtrl::OnWakeOrUnlockImmediate()
    {
        m_trayBurstCount = 0;
        m_workBurstCount = 0;
        m_workBurstStart = GetTickCount64();

        if (!m_enabled)
            return;

        InstallWorkAreaIatHook();

        const bool workNeedsFix = AnyMonitorNeedsFix();
        const bool winNeedsRefit = workNeedsFix || AnyMaximizedWindowNeedsRefit();
        if (winNeedsRefit)
        {
            ApplyFullWorkArea(true);
            if (m_hwnd)
                SetTimer(m_hwnd, kTimerWorkArea, 120, nullptr);
        }

        if (m_centerMode && !m_hidden)
        {
            RefreshTrayHandle();
            if (m_hTray &&
                !IsFullscreenWindowCoveringPrimaryAboveTaskbar(m_hTray) &&
                DoesCenteredPillNeedUpdate())
            {
                m_lastShift = -1;
                m_lastIsTop = -1;
                ApplyCenteredPill();
                if (m_hwnd)
                    ScheduleTrayApply(60);
            }
        }
    }

    RECT FullWorkAreaCtrl::GetPrimaryTaskbarRect() const noexcept
    {
        RECT rc{};
        HWND hTray = m_hTray;
        if (!hTray || !IsWindow(hTray))
            hTray = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (hTray && IsWindow(hTray))
            GetWindowRect(hTray, &rc);
        return rc;
    }

    void FullWorkAreaCtrl::SyncHotkeys(bool enable)
    {
        if (!m_hwnd)
            return;
        if (enable && !m_hotkeysActive)
        {
            if (!RegisterHotKey(m_hwnd, kHkToggleHide, MOD_WIN | MOD_NOREPEAT, VK_OEM_3))
                RegisterHotKey(m_hwnd, kHkToggleHide, MOD_ALT | MOD_NOREPEAT, VK_OEM_3);
            if (!RegisterHotKey(m_hwnd, kHkToggleCenter, MOD_WIN | MOD_SHIFT | MOD_NOREPEAT, VK_OEM_3))
                RegisterHotKey(m_hwnd, kHkToggleCenter, MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, VK_OEM_3);
            m_hotkeysActive = true;
        }
        else if (!enable && m_hotkeysActive)
        {
            UnregisterHotKey(m_hwnd, kHkToggleHide);
            UnregisterHotKey(m_hwnd, kHkToggleCenter);
            m_hotkeysActive = false;
        }
    }

    BOOL CALLBACK FullWorkAreaCtrl::CheckMonitorProc(HMONITOR hMon, HDC, LPRECT, LPARAM lParam)
    {
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(hMon, &mi))
        {
            if (mi.rcWork.left != mi.rcMonitor.left ||
                mi.rcWork.top != mi.rcMonitor.top ||
                mi.rcWork.right != mi.rcMonitor.right ||
                mi.rcWork.bottom != mi.rcMonitor.bottom)
            {
                *reinterpret_cast<BOOL*>(lParam) = TRUE;
                return FALSE;
            }
        }
        return TRUE;
    }

    BOOL CALLBACK FullWorkAreaCtrl::ApplyMonitorProc(HMONITOR hMon, HDC, LPRECT, LPARAM lParam)
    {
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(hMon, &mi))
        {
            if (mi.rcWork.left != mi.rcMonitor.left ||
                mi.rcWork.top != mi.rcMonitor.top ||
                mi.rcWork.right != mi.rcMonitor.right ||
                mi.rcWork.bottom != mi.rcMonitor.bottom)
            {
                RECT rc = mi.rcMonitor;
                if (SystemParametersInfoW(SPI_SETWORKAREA, 0, &rc, 0))
                {
                    if (lParam)
                        *reinterpret_cast<BOOL*>(lParam) = TRUE;
                    ShellDiagLog(L"FullWorkArea",
                        L"Restored rcWork (%ld,%ld,%ld,%ld) -> (%ld,%ld,%ld,%ld)",
                        mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom,
                        mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom);
                }
            }
        }
        return TRUE;
    }

    BOOL CALLBACK FullWorkAreaCtrl::RefitMaximizedEnumProc(HWND hwnd, LPARAM lParam)
    {
        auto* ctx = reinterpret_cast<RefitEnumCtx*>(lParam);
        if (!ctx)
            return FALSE;

        MaximizedRefitResult refit{};
        if (!EvaluateMaximizedWindowRefit(hwnd, *ctx, refit))
            return TRUE;

        constexpr UINT kRefitFlags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_ASYNCWINDOWPOS;
        if (IsWindowElevated(hwnd))
        {
            if (ShellController::RequestHostWindowAction(
                    WINRINGS_ADMIN_ACT_REFIT_MAXIMIZED, hwnd, 0,
                    refit.left, refit.top, refit.width, refit.height, kRefitFlags))
            {
                ++ctx->refitCount;
                ++ctx->elevatedCount;
            }
        }
        else
        {
            if (SetWindowPos(hwnd, nullptr, refit.left, refit.top, refit.width, refit.height, kRefitFlags))
                ++ctx->refitCount;
        }
        return TRUE;
    }

    void FullWorkAreaCtrl::RefitPushedMaximizedWindows()
    {
        if (!m_enabled || m_refittingWindows)
            return;

        m_refittingWindows = true;
        RefitEnumCtx ctx{};
        ctx.selfHwnd = m_hwnd;
        ctx.primaryTaskbar = (m_hTray && IsWindow(m_hTray)) ? m_hTray : FindWindowW(L"Shell_TrayWnd", nullptr);
        ctx.primaryMonitor = ctx.primaryTaskbar
            ? MonitorFromWindow(ctx.primaryTaskbar, MONITOR_DEFAULTTOPRIMARY)
            : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        EnumWindows(RefitMaximizedEnumProc, reinterpret_cast<LPARAM>(&ctx));
        m_refittingWindows = false;

        if (ctx.refitCount > 0)
        {
            ShellDiagLog(L"FullWorkArea", L"Refit %d pushed maximized window(s) (elevated=%d)",
                ctx.refitCount, ctx.elevatedCount);
        }
    }

    bool FullWorkAreaCtrl::AnyMonitorNeedsFix() const
    {
        BOOL needs = FALSE;
        EnumDisplayMonitors(nullptr, nullptr, CheckMonitorProc, reinterpret_cast<LPARAM>(&needs));
        return needs != FALSE;
    }

    bool FullWorkAreaCtrl::AnyMaximizedWindowNeedsRefit() const
    {
        if (!m_enabled)
            return false;
        RefitEnumCtx ctx{};
        ctx.selfHwnd = m_hwnd;
        ctx.primaryTaskbar = (m_hTray && IsWindow(m_hTray)) ? m_hTray : FindWindowW(L"Shell_TrayWnd", nullptr);
        ctx.primaryMonitor = ctx.primaryTaskbar
            ? MonitorFromWindow(ctx.primaryTaskbar, MONITOR_DEFAULTTOPRIMARY)
            : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        EnumWindows(CheckRefitEnumProc, reinterpret_cast<LPARAM>(&ctx));
        return ctx.needsRefit;
    }

    bool FullWorkAreaCtrl::DoesCenteredPillNeedUpdate() const
    {
        if (!m_enabled || !m_centerMode || m_hidden || !m_hTray || !IsWindow(m_hTray))
            return false;
        if (m_lastShift < 0 || m_lastIsTop < 0)
            return true;

        HMONITOR hMon = MonitorFromWindow(m_hTray, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{ sizeof(mi) };
        RECT rcTray{};
        if (!GetMonitorInfoW(hMon, &mi) || !GetWindowRect(m_hTray, &rcTray))
            return true;

        const int monW = mi.rcMonitor.right - mi.rcMonitor.left;
        int trayH = rcTray.bottom - rcTray.top;
        if (trayH <= 0)
            trayH = 42;
        const bool isTop = (m_config.topBarEnabled && m_config.topBarDockTop)
            ? true
            : (rcTray.top <= mi.rcMonitor.top + 4);
        const int isTopInt = isTop ? 1 : 0;

        if (monW != m_lastMonW || trayH != m_lastTrayH || isTopInt != m_lastIsTop)
            return true;

        RECT rgnBox{};
        if (GetWindowRgnBox(m_hTray, &rgnBox) == NULLREGION)
            return true;

        BridgeCtx ctx{};
        ctx.parent = m_hTray;
        EnumChildWindows(m_hTray, FindBridgeProc, reinterpret_cast<LPARAM>(&ctx));
        if (ctx.firstBridge)
        {
            RECT rcBridge{};
            if (!GetWindowRect(ctx.firstBridge, &rcBridge))
                return true;
            const int shiftPx = (monW * 11) / 100;
            if (rcBridge.left != rcTray.left - shiftPx ||
                rcBridge.top != rcTray.top ||
                (rcBridge.right - rcBridge.left) != monW ||
                (rcBridge.bottom - rcBridge.top) != trayH)
            {
                return true;
            }
        }
        return false;
    }

    void FullWorkAreaCtrl::ApplyFullWorkArea(bool forceRefitMaximized)
    {
        if (!m_enabled || m_applyingWork)
            return;
        InstallWorkAreaIatHook();
        m_applyingWork = true;
        BOOL anyFixed = FALSE;
        EnumDisplayMonitors(nullptr, nullptr, ApplyMonitorProc, reinterpret_cast<LPARAM>(&anyFixed));
        m_applyingWork = false;

        if (anyFixed || forceRefitMaximized)
            RefitPushedMaximizedWindows();
    }

    void FullWorkAreaCtrl::RestoreDefaultWorkArea()
    {
        ScopedSpiBypass bypass;
        const bool wasActive = g_spiHookActive.exchange(false, std::memory_order_acq_rel);
        RECT rc{};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &rc, 0))
        {
            if (rc.top == 0)
                rc.top = 1;
            SystemParametersInfoW(SPI_SETWORKAREA, 0, &rc, SPIF_SENDCHANGE);
        }
        if (wasActive && m_enabled)
            g_spiHookActive.store(true, std::memory_order_release);
    }

    BOOL CALLBACK FullWorkAreaCtrl::MoveBridgeProc(HWND child, LPARAM lParam)
    {
        auto* ctx = reinterpret_cast<BridgeCtx*>(lParam);
        if (GetParent(child) != ctx->parent)
            return TRUE;

        wchar_t cls[96]{};
        if (GetClassNameW(child, cls, _countof(cls)) > 0 && wcscmp(cls, kBridgeClass) == 0)
        {
            if (!ctx->firstBridge)
                ctx->firstBridge = child;
            RECT curRc{};
            if (GetWindowRect(child, &curRc) &&
                curRc.left == ctx->trayLeft + ctx->offsetX &&
                curRc.top == ctx->trayTop &&
                (curRc.right - curRc.left) == ctx->width &&
                (curRc.bottom - curRc.top) == ctx->height)
            {
                return TRUE;
            }
            ctx->movedAny = true;
            SetWindowPos(
                child, nullptr, ctx->offsetX, 0, ctx->width, ctx->height,
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        }
        return TRUE;
    }

    BOOL CALLBACK FullWorkAreaCtrl::FindBridgeProc(HWND child, LPARAM lParam)
    {
        auto* ctx = reinterpret_cast<BridgeCtx*>(lParam);
        if (GetParent(child) != ctx->parent)
            return TRUE;

        wchar_t cls[96]{};
        if (GetClassNameW(child, cls, _countof(cls)) > 0 && wcscmp(cls, kBridgeClass) == 0)
        {
            ctx->firstBridge = child;
            return FALSE;
        }
        return TRUE;
    }

    void FullWorkAreaCtrl::UnhookTray()
    {
        if (m_hTrayHook)
        {
            UnhookWinEvent(m_hTrayHook);
            m_hTrayHook = nullptr;
        }
    }

    void CALLBACK FullWorkAreaCtrl::TrayWinEventProc(
        HWINEVENTHOOK, DWORD, HWND hwnd,
        LONG idObject, LONG idChild, DWORD, DWORD)
    {
        FullWorkAreaCtrl* self = s_instance;
        if (!self || !self->m_enabled || !self->m_centerMode || self->m_hidden || self->m_applyingTray)
            return;
        if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF)
            return;
        if (hwnd == self->m_hTray || GetParent(hwnd) == self->m_hTray)
        {
            if (IsFullscreenWindowCoveringPrimaryAboveTaskbar(self->m_hTray))
                return;
            self->ScheduleTrayApply(16);
        }
    }

    void FullWorkAreaCtrl::RefreshTrayHandle()
    {
        HWND h = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (h != m_hTray)
        {
            UnhookTray();
            m_hTray = h;
            m_lastShift = -1;
            m_lastIsTop = -1;
        }
        if (m_hTray && m_centerMode && !m_hTrayHook)
        {
            DWORD pid = 0;
            const DWORD tid = GetWindowThreadProcessId(m_hTray, &pid);
            if (pid && tid)
            {
                m_hTrayHook = SetWinEventHook(
                    EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
                    nullptr, TrayWinEventProc, pid, tid, WINEVENT_OUTOFCONTEXT);
            }
        }
    }

    void FullWorkAreaCtrl::ApplyRegionForCurrentShift(int monLeft, int monTop, int monW, int trayTop, int trayH, HWND hBridge)
    {
        int actualShift = 0;
        if (hBridge)
        {
            RECT rcB{};
            if (GetWindowRect(hBridge, &rcB))
            {
                const int s = monLeft - rcB.left;
                if (s > 10 && s < (monW / 3))
                    actualShift = s;
            }
        }

        const bool isTop = (m_config.topBarEnabled && m_config.topBarDockTop)
            ? true
            : (trayTop <= monTop + 4);
        const int isTopInt = isTop ? 1 : 0;

        if (actualShift == m_lastShift && monW == m_lastMonW &&
            trayH == m_lastTrayH && isTopInt == m_lastIsTop)
        {
            return;
        }

        m_lastShift = actualShift;
        m_lastMonW = monW;
        m_lastTrayH = trayH;
        m_lastIsTop = isTopInt;

        int rgnLeft = (monW * 27) / 100;
        int rgnRight = monW - actualShift;
        if (rgnRight <= rgnLeft + 300)
        {
            rgnLeft = 0;
            rgnRight = monW;
        }

        const int y1 = isTop ? -18 : 0;
        const int y2 = isTop ? (trayH + 1) : (trayH + 19);

        HRGN hRgn = CreateRoundRectRgn(rgnLeft, y1, rgnRight + 1, y2, 20, 20);
        if (hRgn)
        {
            if (!SetWindowRgn(m_hTray, hRgn, TRUE))
                DeleteObject(hRgn);
        }
    }

    void FullWorkAreaCtrl::ScheduleTrayApply(UINT delayMs)
    {
        if (!m_hwnd)
            return;
        const ULONGLONG now = GetTickCount64();
        if ((now - m_trayBurstStart) > 2500)
        {
            m_trayBurstStart = now;
            m_trayBurstCount = 0;
        }
        ++m_trayBurstCount;
        if (m_trayBurstCount > 6)
        {
            SetTimer(m_hwnd, kTimerVerify, 200, nullptr);
            return;
        }
        SetTimer(m_hwnd, kTimerTray, delayMs, nullptr);
    }

    void FullWorkAreaCtrl::ScheduleWorkAreaApply(UINT delayMs)
    {
        if (!m_hwnd)
            return;
        const ULONGLONG now = GetTickCount64();
        if ((now - m_workBurstStart) > 2000)
        {
            m_workBurstStart = now;
            m_workBurstCount = 0;
        }
        ++m_workBurstCount;
        if (m_workBurstCount > 12)
            delayMs = (std::max)(delayMs, 250u);
        SetTimer(m_hwnd, kTimerWorkArea, delayMs, nullptr);
    }

    void FullWorkAreaCtrl::ApplyCenteredPill()
    {
        if (!m_enabled || !m_centerMode)
            return;

        RefreshTrayHandle();
        if (!m_hTray || m_hidden)
            return;
        if (IsFullscreenWindowCoveringPrimaryAboveTaskbar(m_hTray))
            return;

        HMONITOR hMon = MonitorFromWindow(m_hTray, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{ sizeof(mi) };
        if (!GetMonitorInfoW(hMon, &mi))
            return;

        RECT rcTray{};
        if (!GetWindowRect(m_hTray, &rcTray))
            return;

        const int monW = mi.rcMonitor.right - mi.rcMonitor.left;
        int trayH = rcTray.bottom - rcTray.top;
        if (trayH <= 0)
            trayH = 42;

        const int shiftPx = (monW * 11) / 100;

        m_applyingTray = true;
        BridgeCtx ctx{};
        ctx.parent = m_hTray;
        ctx.trayLeft = rcTray.left;
        ctx.trayTop = rcTray.top;
        ctx.offsetX = -shiftPx;
        ctx.width = monW;
        ctx.height = trayH;
        EnumChildWindows(m_hTray, MoveBridgeProc, reinterpret_cast<LPARAM>(&ctx));

        const int prevShift = m_lastShift;
        const int prevIsTop = m_lastIsTop;
        ApplyRegionForCurrentShift(mi.rcMonitor.left, mi.rcMonitor.top, monW, rcTray.top, trayH, ctx.firstBridge);
        m_applyingTray = false;

        if (m_hwnd && (ctx.movedAny || m_lastShift != prevShift || m_lastIsTop != prevIsTop))
            SetTimer(m_hwnd, kTimerVerify, 250, nullptr);
    }

    void FullWorkAreaCtrl::VerifyRegionOnly()
    {
        if (!m_enabled || !m_hTray || !m_centerMode || m_hidden)
            return;
        if (IsFullscreenWindowCoveringPrimaryAboveTaskbar(m_hTray))
            return;

        HMONITOR hMon = MonitorFromWindow(m_hTray, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{ sizeof(mi) };
        if (!GetMonitorInfoW(hMon, &mi))
            return;

        RECT rcTray{};
        if (!GetWindowRect(m_hTray, &rcTray))
            return;

        const int monW = mi.rcMonitor.right - mi.rcMonitor.left;
        int trayH = rcTray.bottom - rcTray.top;
        if (trayH <= 0)
            trayH = 42;

        BridgeCtx ctx{};
        ctx.parent = m_hTray;
        ctx.offsetX = 0;
        ctx.width = monW;
        ctx.height = trayH;
        EnumChildWindows(m_hTray, FindBridgeProc, reinterpret_cast<LPARAM>(&ctx));

        ApplyRegionForCurrentShift(mi.rcMonitor.left, mi.rcMonitor.top, monW, rcTray.top, trayH, ctx.firstBridge);
    }

    void FullWorkAreaCtrl::RestoreTaskbarLayout()
    {
        UnhookTray();
        HWND hTray = (m_hTray && IsWindow(m_hTray)) ? m_hTray : FindWindowW(L"Shell_TrayWnd", nullptr);
        if (!hTray)
            return;

        if (m_hidden)
        {
            ShowWindowAsync(hTray, SW_SHOW);
            m_hidden = false;
        }

        HMONITOR hMon = MonitorFromWindow(hTray, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(hMon, &mi))
        {
            RECT rcTray{};
            int trayH = (m_lastTrayH > 0) ? m_lastTrayH : 42;
            if (GetWindowRect(hTray, &rcTray) && (rcTray.bottom - rcTray.top) > 0)
                trayH = rcTray.bottom - rcTray.top;
            const int monW = mi.rcMonitor.right - mi.rcMonitor.left;

            BridgeCtx ctx{};
            ctx.parent = hTray;
            ctx.trayLeft = rcTray.left;
            ctx.trayTop = rcTray.top;
            ctx.offsetX = 0;
            ctx.width = monW;
            ctx.height = trayH;
            EnumChildWindows(hTray, MoveBridgeProc, reinterpret_cast<LPARAM>(&ctx));

            SetWindowRgn(hTray, nullptr, TRUE);
        }
        m_lastShift = -1;
        m_lastIsTop = -1;
    }

    void FullWorkAreaCtrl::ToggleTaskbarVisibility()
    {
        RefreshTrayHandle();
        if (!m_hTray)
            return;

        m_hidden = !m_hidden;
        ShowWindowAsync(m_hTray, m_hidden ? SW_HIDE : SW_SHOW);
        if (!m_hidden && m_centerMode)
        {
            m_trayBurstCount = 0;
            ScheduleTrayApply(80);
        }
        if (m_onVisibilityChanged)
            m_onVisibilityChanged();
    }

    void FullWorkAreaCtrl::ToggleCenterMode()
    {
        m_centerMode = !m_centerMode;
        m_trayBurstCount = 0;
        if (m_centerMode)
            ApplyCenteredPill();
        else
            RestoreTaskbarLayout();
        ApplyFullWorkArea();
    }

    LRESULT CALLBACK FullWorkAreaCtrl::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept
    {
        auto* self = reinterpret_cast<FullWorkAreaCtrl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE)
        {
            self = static_cast<FullWorkAreaCtrl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            if (self)
                self->m_hwnd = hwnd;
        }
        if (self)
        {
            try { return self->HandleMessage(hwnd, msg, wp, lp); }
            catch (...) {}
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT FullWorkAreaCtrl::HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_HOTKEY && m_enabled)
        {
            if (wp == kHkToggleHide)
                ToggleTaskbarVisibility();
            else if (wp == kHkToggleCenter)
                ToggleCenterMode();
            return 0;
        }

        if (msg == WM_TIMER && m_enabled)
        {
            if (wp == kTimerWorkArea)
            {
                KillTimer(hwnd, kTimerWorkArea);
                ApplyFullWorkArea(true);
                return 0;
            }
            if (wp == kTimerTray)
            {
                KillTimer(hwnd, kTimerTray);
                if (m_centerMode && !m_hidden)
                    ApplyCenteredPill();
                return 0;
            }
            if (wp == kTimerVerify)
            {
                KillTimer(hwnd, kTimerVerify);
                VerifyRegionOnly();
                return 0;
            }
        }

        if (msg == WM_SETTINGCHANGE && m_enabled)
        {
            if (!m_applyingWork && wp == SPI_SETWORKAREA && AnyMonitorNeedsFix())
            {
                const ULONGLONG now = GetTickCount64();
                if ((now - m_workBurstStart) > 2000)
                {
                    m_workBurstStart = now;
                    m_workBurstCount = 0;
                }
                ++m_workBurstCount;
                if (m_workBurstCount <= 12)
                {
                    ApplyFullWorkArea(true);
                    SetTimer(hwnd, kTimerWorkArea, 100, nullptr);
                }
                else
                {
                    SetTimer(hwnd, kTimerWorkArea, 250, nullptr);
                }
            }
            return 0;
        }

        if (msg == WM_DISPLAYCHANGE)
        {
            OnWakeOrUnlockImmediate();
            if (m_onPowerOrDisplayResume)
                m_onPowerOrDisplayResume();
            return 0;
        }

        if (msg == WM_POWERBROADCAST)
        {
            if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND || wp == PBT_APMRESUMECRITICAL)
            {
                OnWakeOrUnlockImmediate();
                if (m_onPowerOrDisplayResume)
                    m_onPowerOrDisplayResume();
            }
            else if (wp == PBT_POWERSETTINGCHANGE && lp != 0)
            {
                const auto* pbs = reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
                if (pbs->DataLength >= sizeof(DWORD) &&
                    std::memcmp(&pbs->PowerSetting, &kGuidConsoleDisplayState, sizeof(GUID)) == 0)
                {
                    DWORD displayState = 1;
                    std::memcpy(&displayState, pbs->Data, sizeof(displayState));
                    const DWORD prevState = m_lastDisplayState;
                    m_lastDisplayState = displayState;
                    if (displayState == 1 && prevState != 1)
                    {
                        OnWakeOrUnlockImmediate();
                        if (m_onPowerOrDisplayResume)
                            m_onPowerOrDisplayResume();
                    }
                }
            }
            return TRUE;
        }

        if (m_msgTaskbarCreated && msg == m_msgTaskbarCreated)
        {
            m_hTray = nullptr;
            m_lastShift = -1;
            m_lastIsTop = -1;
            m_trayBurstCount = 0;
            if (m_enabled)
            {
                InstallWorkAreaIatHook();
                ScheduleWorkAreaApply(80);
                if (m_centerMode)
                    ScheduleTrayApply(120);
            }
            if (m_onPowerOrDisplayResume)
                m_onPowerOrDisplayResume();
            return 0;
        }

        return DefWindowProcW(hwnd, msg, wp, lp);
    }
} // namespace winrings
