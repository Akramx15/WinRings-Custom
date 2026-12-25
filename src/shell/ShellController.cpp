#include "ShellController.h"

#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../shared/ElevationUtil.h"
#include "../shared/WinRingsApi.h"
#include "../shared/WinRingsConfig.h"
#include "../shared/WinRingsDeltaIpc.h"
#include "../shared/WinRingsIdentity.h"
#include "AppIndex.h"
#include "FullWorkAreaCtrl.h"
#include "GestureEngine.h"
#include "InputEngine.h"
#include "MediaIsland.h"
#include "RingOverlay.h"
#include "SlotModel.h"
#include "TopBarHook.h"
#include "WindowSnapCtrl.h"
#include "WindowTracker.h"
#include "XamlTaskbarCtrl.h"

namespace winrings
{
    void ShellDiagLog(const wchar_t* tag, const wchar_t* fmt, ...) noexcept
    {
        try
        {
            static std::mutex s_logMutex;
            std::lock_guard<std::mutex> lock(s_logMutex);

            wchar_t body[1024]{};
            va_list ap{};
            va_start(ap, fmt);
            _vsnwprintf_s(body, _countof(body), _TRUNCATE, fmt ? fmt : L"", ap);
            va_end(ap);

            SYSTEMTIME st{};
            GetLocalTime(&st);
            wchar_t lineW[1280]{};
            _snwprintf_s(lineW, _countof(lineW), _TRUNCATE,
                L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] [pid=%lu tid=%lu] [%s] %s\r\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                GetCurrentProcessId(), GetCurrentThreadId(),
                tag ? tag : L"Shell", body);

            const std::wstring dir = SwitcherConfig::AppDataDirectory();
            if (dir.empty())
                return;
            SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
            const std::wstring logPath = dir + L"\\shell_diag.log";

            DWORD disposition = OPEN_ALWAYS;
            WIN32_FILE_ATTRIBUTE_DATA attr{};
            if (GetFileAttributesExW(logPath.c_str(), GetFileExInfoStandard, &attr))
            {
                const ULONGLONG sz = (static_cast<ULONGLONG>(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
                if (sz > 262144ull)
                    disposition = CREATE_ALWAYS;
            }

            HANDLE file = CreateFileW(logPath.c_str(), FILE_APPEND_DATA | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE)
                return;

            LARGE_INTEGER zero{};
            SetFilePointerEx(file, zero, nullptr, FILE_END);
            const std::string utf8 = WideToUtf8(lineW);
            if (!utf8.empty())
            {
                DWORD written = 0;
                WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
            }
            CloseHandle(file);
        }
        catch (...) {}
    }

    namespace
    {
        constexpr UINT_PTR kWatchdogTimerId = 1;
        constexpr UINT kWatchdogIntervalMs = 1000;
        constexpr UINT_PTR kTopBarRetryTimerId = 2;
        constexpr UINT_PTR kWakeFollowUpTimerId = 3;
        constexpr UINT kMsgXamlFirstAttached = WM_APP + 300;
        constexpr UINT kMsgShakeTriggered = WM_APP + 301;
        constexpr UINT kMsgStartOpenSnap = WM_APP + 302;
        constexpr UINT kMsgStartClosedSnap = WM_APP + 303;
        constexpr UINT kMsgPowerOrDisplayResume = WM_APP + 304;
        constexpr wchar_t kPreviewControlClassW[] = L"WinRings.Preview.Control.v1";

        // Zero-bounce wake sync: duplicate wake/display/unlock notifications that arrive within
        // kWakeSyncCoalesceMs are folded into a single immediate sync, followed by at most two calm
        // verify passes that only re-apply TopBar / FullWorkArea when real drift is detected.
        constexpr ULONGLONG kWakeSyncCoalesceMs = 150ull;
        constexpr UINT kWakeVerifyDelaysMs[] = { 180u, 600u };

        struct TaskbarStateSnapshot
        {
            bool valid = false;
            bool visible = false;
            bool xamlAttached = false;
            bool hooked = false;
            RECT rect{};
        };

        TaskbarStateSnapshot CaptureTaskbarState() noexcept
        {
            TaskbarStateSnapshot s{};
            HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
            if (tray && IsWindow(tray) && GetWindowRect(tray, &s.rect))
            {
                s.valid = true;
                s.visible = IsWindowVisible(tray) != FALSE;
            }
            s.xamlAttached = XamlTaskbarCtrl::IsAttached();
            s.hooked = TopBarHook::IsHooked();
            return s;
        }

        bool HasTaskbarStateDrifted(const TaskbarStateSnapshot& before, const TaskbarStateSnapshot& now,
            bool expectTopDocked) noexcept
        {
            if (!before.valid || !now.valid)
                return before.valid != now.valid || !now.valid;
            static constexpr LONG kTolPx = 2;
            auto differs = [](LONG a, LONG b) noexcept { return (a > b ? a - b : b - a) > kTolPx; };
            if (before.visible != now.visible ||
                before.xamlAttached != now.xamlAttached ||
                before.hooked != now.hooked ||
                differs(before.rect.left, now.rect.left) ||
                differs(before.rect.top, now.rect.top) ||
                differs(before.rect.right, now.rect.right) ||
                differs(before.rect.bottom, now.rect.bottom))
            {
                return true;
            }
            if (expectTopDocked && now.visible)
            {
                HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
                if (tray && IsWindow(tray))
                {
                    HMONITOR mon = MonitorFromWindow(tray, MONITOR_DEFAULTTOPRIMARY);
                    MONITORINFO mi{ sizeof(mi) };
                    if (GetMonitorInfoW(mon, &mi) && differs(now.rect.top, mi.rcMonitor.top))
                        return true;
                }
            }
            return false;
        }

        BOOL CALLBACK WorkAreaDriftMonitorProc(HMONITOR hMon, HDC, LPRECT, LPARAM lParam)
        {
            MONITORINFO mi{ sizeof(mi) };
            if (GetMonitorInfoW(hMon, &mi) && !EqualRect(&mi.rcWork, &mi.rcMonitor))
            {
                *reinterpret_cast<BOOL*>(lParam) = TRUE;
                return FALSE;
            }
            return TRUE;
        }

        // Mirror of FullWorkAreaCtrl::AnyMonitorNeedsFix() (private there) for the calm wake verify.
        bool AnyMonitorNeedsFullWorkAreaFix() noexcept
        {
            BOOL needs = FALSE;
            EnumDisplayMonitors(nullptr, nullptr, WorkAreaDriftMonitorProc, reinterpret_cast<LPARAM>(&needs));
            return needs != FALSE;
        }

        std::atomic<HWND> g_activeHostWindow{ nullptr };
        std::atomic<HWND> g_activeControlWindow{ nullptr };
        std::atomic<UINT_PTR> g_activeAttemptCookie{ 0 };

        double QueryPrimaryDpiScale() noexcept
        {
            const POINT zero{ 0, 0 };
            HMONITOR mon = MonitorFromPoint(zero, MONITOR_DEFAULTTOPRIMARY);
            if (HMODULE shcore = GetModuleHandleW(L"shcore.dll"))
            {
                using GetDpiForMonFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
                if (auto fn = reinterpret_cast<GetDpiForMonFn>(GetProcAddress(shcore, "GetDpiForMonitor")))
                {
                    UINT dx = 96, dy = 96;
                    if (SUCCEEDED(fn(mon, 0, &dx, &dy)) && dx >= 72)
                        return static_cast<double>(dx) / 96.0;
                }
            }
            return 1.0;
        }

        bool IsCurrentProcessExplorer() noexcept
        {
            wchar_t path[MAX_PATH]{};
            const DWORD len = GetModuleFileNameW(nullptr, path, _countof(path));
            if (!len || len >= _countof(path))
                return false;
            const wchar_t* slash = wcsrchr(path, L'\\');
            const wchar_t* name = slash ? (slash + 1) : path;
            return _wcsicmp(name, L"explorer.exe") == 0;
        }

        std::wstring ResolveSiblingPath(HMODULE mod, const wchar_t* fileName)
        {
            std::wstring path(MAX_PATH, L'\0');
            DWORD len = GetModuleFileNameW(mod, path.data(), static_cast<DWORD>(path.size()));
            while (len >= path.size() && path.size() < 32768)
            {
                path.resize(path.size() * 2);
                len = GetModuleFileNameW(mod, path.data(), static_cast<DWORD>(path.size()));
            }
            if (!len)
                return {};
            path.resize(len);
            const size_t slash = path.find_last_of(L"\\/");
            if (slash == std::wstring::npos)
                return {};
            return path.substr(0, slash + 1) + fileName;
        }

        // v4: the standalone WinRingsTools.exe is gone. Settings live inside WinRingsHost.exe, so ask the
        // running Host (possibly elevated; it allows this registered message through UIPI) to open its UI.
        // Fallback: spawn "WinRingsHost.exe --settings", which forwards OPEN_UI to the single instance.
        void RequestHostOpenSettings(HMODULE shellMod, HWND hostWindow)
        {
            if (hostWindow && IsWindow(hostWindow))
            {
                DWORD hostPid = 0;
                GetWindowThreadProcessId(hostWindow, &hostPid);
                AllowSetForegroundWindow(hostPid ? hostPid : ASFW_ANY);
                if (const UINT ctrlMsg = RegisterWindowMessageW(WINRINGS_HOST_CONTROL_MESSAGE_W))
                {
                    if (PostMessageW(hostWindow, ctrlMsg, WINRINGS_HOST_CTRL_OPEN_UI, 0))
                        return;
                }
            }
            const std::wstring args = L"--settings";
            const std::wstring exe = ResolveSiblingPath(shellMod, WINRINGS_HOST_FILENAME_W);
            if (exe.empty())
                return;
            std::wstring cmdLine = L"\"" + exe + L"\"";
            if (!args.empty())
            {
                cmdLine.push_back(L' ');
                cmdLine += args;
            }
            STARTUPINFOW si{ sizeof(si) };
            PROCESS_INFORMATION pi{};
            std::vector<wchar_t> mutableCmd(cmdLine.begin(), cmdLine.end());
            mutableCmd.push_back(L'\0');
            AllowSetForegroundWindow(ASFW_ANY);
            if (CreateProcessW(exe.c_str(), mutableCmd.data(), nullptr, nullptr, FALSE,
                0, nullptr, nullptr, &si, &pi))
            {
                if (pi.dwProcessId)
                    AllowSetForegroundWindow(pi.dwProcessId);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        }

        POINT GetActiveMonitorCenterPhysical() noexcept
        {
            POINT pt{};
            GetCursorPos(&pt);
            HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{ sizeof(mi) };
            if (GetMonitorInfoW(mon, &mi))
            {
                return POINT{
                    (mi.rcWork.left + mi.rcWork.right) / 2,
                    (mi.rcWork.top + mi.rcWork.bottom) / 2
                };
            }
            return pt;
        }

        class ControllerRuntime
        {
        public:
            ControllerRuntime(HMODULE shellModule, bool previewMode, bool standaloneMode = false,
                HWND explicitHostWindow = nullptr, UINT_PTR explicitCookie = 0)
                : m_shellModule(shellModule)
                , m_previewMode(previewMode)
                , m_standaloneMode(standaloneMode)
                , m_explicitHostWindow(explicitHostWindow)
                , m_explicitCookie(explicitCookie)
            {
            }

            ~ControllerRuntime()
            {
                CleanupHostHandle();
            }

            int Run()
            {
                if (HMODULE user32 = GetModuleHandleW(L"user32.dll"))
                {
                    using SetThreadDpiCtxFn = DPI_AWARENESS_CONTEXT (WINAPI*)(DPI_AWARENESS_CONTEXT);
                    if (auto fn = reinterpret_cast<SetThreadDpiCtxFn>(
                        GetProcAddress(user32, "SetThreadDpiAwarenessContext")))
                    {
                        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
                    }
                }
                const HRESULT hrOle = OleInitialize(nullptr);

                m_statusMessage = RegisterWindowMessageW(WINRINGS_SHELL_STATUS_MESSAGE_W);
                m_commandMessage = RegisterWindowMessageW(WINRINGS_SHELL_COMMAND_MESSAGE_W);
                m_shellHookMessage = RegisterWindowMessageW(L"SHELLHOOK");

                const wchar_t* clsName = m_previewMode ? kPreviewControlClassW : WINRINGS_SHELL_CONTROL_CLASS_W;
                WNDCLASSEXW wc{ sizeof(wc) };
                wc.lpfnWndProc = ControlWndProc;
                wc.hInstance = m_shellModule;
                wc.lpszClassName = clsName;
                RegisterClassExW(&wc);

                m_controlHwnd = CreateWindowExW(
                    0, clsName, L"", 0,
                    0, 0, 0, 0,
                    HWND_MESSAGE, nullptr, m_shellModule, this);
                if (!m_controlHwnd)
                {
                    if (SUCCEEDED(hrOle)) OleUninitialize();
                    return 1;
                }
                // Settings (WinRingsHost.exe, possibly elevated) streams WinRingsDeltaPacket via WM_COPYDATA.
                ChangeWindowMessageFilterEx(m_controlHwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
                ChangeWindowMessageFilterEx(m_controlHwnd, m_commandMessage, MSGFLT_ALLOW, nullptr);

                if (m_previewMode)
                {
                    Arm(true);
                    const POINT center = GetActiveMonitorCenterPhysical();
                    OpenRingAt(center.x, center.y, true);
                }
                else
                {
                    AcquireHostHandshake(m_explicitHostWindow, m_explicitCookie);
                    SetTimer(m_controlHwnd, kWatchdogTimerId, kWatchdogIntervalMs, nullptr);
                    Arm(false);
                }

                MSG msg{};
                while (GetMessageW(&msg, nullptr, 0, 0) > 0)
                {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }

                Disarm(false, false);
                if (m_controlHwnd && IsWindow(m_controlHwnd))
                {
                    DestroyWindow(m_controlHwnd);
                    m_controlHwnd = nullptr;
                }
                CleanupHostHandle();
                if (SUCCEEDED(hrOle))
                    OleUninitialize();
                return 0;
            }

        private:
            static LRESULT CALLBACK ControlWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept
            {
                auto* self = reinterpret_cast<ControllerRuntime*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                if (msg == WM_NCCREATE)
                {
                    self = static_cast<ControllerRuntime*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
                    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
                    self->m_controlHwnd = hwnd;
                }
                if (self)
                {
                    try { return self->HandleControlMessage(hwnd, msg, wp, lp); }
                    catch (...) {}
                }
                return DefWindowProcW(hwnd, msg, wp, lp);
            }

            LRESULT HandleControlMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
            {
                if (msg == m_shellHookMessage)
                {
                    if (m_armed)
                    {
                        m_tracker.OnShellHookMessage(wp, lp);
                        if (!m_previewMode)
                        {
                            if (wp == HSHELL_WINDOWACTIVATED || wp == HSHELL_RUDEAPPACTIVATED)
                                m_mediaIsland.OnForegroundChanged();
                            if (wp == HSHELL_WINDOWCREATED || wp == HSHELL_WINDOWACTIVATED || wp == HSHELL_RUDEAPPACTIVATED)
                                m_windowSnap.OnWindowCreatedOrActivated(reinterpret_cast<HWND>(lp));
                        }
                    }
                    return 0;
                }

                if (msg == WM_COPYDATA)
                {
                    const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lp);
                    if (cds && cds->dwData == WINRINGS_COPYDATA_DELTA_V1 &&
                        cds->cbData == sizeof(WinRingsDeltaPacket) && cds->lpData)
                    {
                        WinRingsDeltaPacket pkt{};
                        memcpy(&pkt, cds->lpData, sizeof(pkt));
                        pkt.previewProfileId[_countof(pkt.previewProfileId) - 1] = L'\0';
                        pkt.surfaceColor[_countof(pkt.surfaceColor) - 1] = L'\0';
                        pkt.accentColor[_countof(pkt.accentColor) - 1] = L'\0';
                        for (auto& t : pkt.triggers)
                            t.profileId[_countof(t.profileId) - 1] = L'\0';
                        return HandleDeltaPacket(pkt) ? TRUE : FALSE;
                    }
                    return FALSE;
                }

                if (msg == m_commandMessage)
                {
                    const UINT32 cmd = static_cast<UINT32>(wp);
                    if (m_previewMode && cmd != WINRINGS_CMD_RELOAD_CONFIG &&
                        cmd != WINRINGS_CMD_TOGGLE_RING && cmd != WINRINGS_CMD_QUERY_SHELL_STATE)
                        return FALSE;

                    switch (cmd)
                    {
                    case WINRINGS_CMD_TOGGLE_RING:
                        if (m_armed && !m_userPaused)
                            ToggleStickyRing();
                        return TRUE;

                    case WINRINGS_CMD_ADMIN_TOGGLE_RING:
                        if (m_armed && !m_userPaused && (GetTickCount64() - m_lastRingToggleTick) >= 200ull)
                            ToggleStickyRing();
                        return TRUE;

                    case WINRINGS_CMD_OPEN_RING_AT:
                        if (m_armed && !m_userPaused && !m_overlay.IsOpen())
                        {
                            POINT openPt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                            const bool shiftHeld = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                            if (shiftHeld && m_config.shiftCenterOnActiveMonitor)
                                openPt = GetActiveMonitorCenterPhysical();
                            OpenRingAt(openPt.x, openPt.y, true);
                        }
                        return TRUE;

                    case WINRINGS_CMD_DIRECT_SWITCH_STEP:
                        if (m_armed && !m_userPaused)
                            StepDirectSwitch();
                        return TRUE;

                    case WINRINGS_CMD_DIRECT_SWITCH_COMMIT:
                        if (m_armed)
                            CommitDirectSwitch();
                        return TRUE;

                    case WINRINGS_CMD_DOUBLE_TAP_LAST_APP:
                        if (m_armed && !m_userPaused)
                            SwitchToLastApp();
                        return TRUE;

                    case WINRINGS_CMD_MEDIA_WHEEL:
                        if (m_armed && !m_previewMode)
                            m_mediaIsland.PostExternalWheel(static_cast<short>(lp));
                        return TRUE;

                    case WINRINGS_CMD_EXIT:
                        Disarm(!m_standaloneMode, true);
                        if (m_standaloneMode)
                            PostQuitMessage(0);
                        return TRUE;

                    case WINRINGS_CMD_SUSPEND_INPUT:
                        m_input.SetSuspended(true);
                        if (m_overlay.IsOpen())
                            m_overlay.Dismiss();
                        return TRUE;

                    case WINRINGS_CMD_REFRESH_INPUT:
                        m_input.SetSuspended(m_userPaused);
                        if (!m_userPaused)
                            m_input.ResetTransientState();
                        if (!m_input.AreHooksInstalled())
                            m_input.ReinstallHooks();
                        m_gestures.EnsureDeviceRegistration(true);
                        m_watchdogHasCursorPt = false;
                        m_watchdogMouseStallTicks = 0;
                        m_watchdogLastMouseHookTick = m_input.LastMouseHookTick();
                        TriggerImmediateTopBarWakeSync(L"RefreshInput");
                        return TRUE;

                    case WINRINGS_CMD_RELOAD_CONFIG:
                        ReloadConfiguration();
                        return TRUE;

                    case WINRINGS_CMD_TOGGLE_TOPBAR:
                        ToggleTopBar();
                        return TRUE;

                    case WINRINGS_CMD_TOGGLE_MEDIA_ISLAND:
                        ToggleMediaIsland();
                        return TRUE;

                    case WINRINGS_CMD_QUERY_SHELL_STATE:
                        return static_cast<LRESULT>(QueryShellStateBits());

                    case WINRINGS_CMD_REATTACH:
                        HandleReattach(reinterpret_cast<HWND>(lp));
                        return TRUE;

                    default:
                        return FALSE;
                    }
                }

                switch (msg)
                {
                case WM_TIMER:
                    if (wp == 9001)
                    {
                        if (m_armed)
                            m_tracker.OnGlideTimerTick();
                        return 0;
                    }
                    if (wp == kWatchdogTimerId && !m_previewMode)
                    {
                        CheckHostWatchdog();
                        if (m_armed)
                        {
                            m_gestures.EnsureDeviceRegistration();
                            m_input.UpdateCachedDpiScale(QueryPrimaryDpiScale());
                            if (!m_standaloneMode)
                                m_fullWorkArea.EnsureCenteredPillIfDrifted();

                            if (!m_input.AreHooksInstalled())
                            {
                                ShellDiagLog(L"ShellCtrl", L"Watchdog: input hooks missing -> reinstalling");
                                m_input.ReinstallHooks();
                                m_watchdogMouseStallTicks = 0;
                                m_watchdogLastMouseHookTick = m_input.LastMouseHookTick();
                            }
                            else if (!m_input.IsSuspended())
                            {
                                POINT cur{};
                                if (GetCursorPos(&cur))
                                {
                                    const ULONGLONG hookTick = m_input.LastMouseHookTick();
                                    if (m_watchdogHasCursorPt &&
                                        (cur.x != m_watchdogLastCursorPt.x || cur.y != m_watchdogLastCursorPt.y))
                                    {
                                        if (hookTick == m_watchdogLastMouseHookTick)
                                        {
                                            const bool blockedByElevationOrDesktop = IsCurrentProcessElevated()
                                                ? !IsInputDesktopAccessible()
                                                : IsElevatedOrSecureDesktopBlockingMediumHooks(cur);
                                            if (blockedByElevationOrDesktop)
                                            {
                                                m_watchdogMouseStallTicks = 0;
                                            }
                                            else
                                            {
                                                ++m_watchdogMouseStallTicks;
                                                const ULONGLONG now = GetTickCount64();
                                                if (m_watchdogMouseStallTicks >= 2 &&
                                                    (m_lastWatchdogReinstallTick == 0 || (now - m_lastWatchdogReinstallTick) >= 10000ull))
                                                {
                                                    ShellDiagLog(L"ShellCtrl", L"Watchdog: cursor moved without WH_MOUSE_LL callbacks -> reinstalling hooks");
                                                    m_input.ReinstallHooks();
                                                    m_lastWatchdogReinstallTick = now;
                                                    m_watchdogMouseStallTicks = 0;
                                                    m_watchdogLastMouseHookTick = m_input.LastMouseHookTick();
                                                }
                                            }
                                        }
                                        else
                                        {
                                            m_watchdogMouseStallTicks = 0;
                                            m_watchdogLastMouseHookTick = hookTick;
                                        }
                                    }
                                    else
                                    {
                                        m_watchdogMouseStallTicks = 0;
                                        m_watchdogLastMouseHookTick = hookTick;
                                    }
                                    m_watchdogLastCursorPt = cur;
                                    m_watchdogHasCursorPt = true;
                                }
                            }
                        }
                        return 0;
                    }
                    if (wp == kTopBarRetryTimerId && !m_previewMode)
                    {
                        ApplyTopBarState(false);
                        if (XamlTaskbarCtrl::IsAttached() &&
                            (!TopBarHook::IsHooked() || m_topBarHookAppliedGen == m_topBarDesiredGen))
                        {
                            KillTimer(hwnd, kTopBarRetryTimerId);
                        }
                        return 0;
                    }
                    if (wp == kWakeFollowUpTimerId && !m_previewMode)
                    {
                        // Calm verify pass (+180 ms, +600 ms after the coalesced immediate sync). Only
                        // re-apply when the taskbar actually drifted or a monitor lost its full work area.
                        KillTimer(hwnd, kWakeFollowUpTimerId);
                        if (m_armed)
                        {
                            const TaskbarStateSnapshot now = CaptureTaskbarState();
                            const bool expectTopDocked =
                                m_config.topBarEnabled && m_config.topBarDockTop && !m_fullWorkArea.IsTaskbarHidden();
                            const bool taskbarDrift = HasTaskbarStateDrifted(m_wakeTaskbarSnapshot, now, expectTopDocked) ||
                                !now.xamlAttached ||
                                (now.hooked && m_topBarHookAppliedGen != m_topBarDesiredGen);
                            const bool workAreaDrift = m_config.fullWorkAreaEnabled && AnyMonitorNeedsFullWorkAreaFix();
                            const bool pillDrift = m_config.fullWorkAreaEnabled &&
                                m_config.fullWorkAreaPillClip &&
                                !m_fullWorkArea.IsTaskbarHidden() &&
                                m_fullWorkArea.DoesCenteredPillNeedUpdate();
                            if (taskbarDrift)
                                ApplyTopBarState(true);
                            if (taskbarDrift || workAreaDrift)
                            {
                                m_fullWorkArea.OnWakeOrUnlockImmediate();
                                m_mediaIsland.RefreshLayoutAndVisibility();
                            }
                            else if (pillDrift)
                            {
                                m_fullWorkArea.EnsureCenteredPillIfDrifted();
                                m_mediaIsland.RefreshLayoutAndVisibility();
                            }
                            ShellDiagLog(L"ShellCtrl", L"Wake verify #%u: taskbarDrift=%d workAreaDrift=%d pillDrift=%d",
                                static_cast<unsigned>(m_wakeFollowUpStep + 1),
                                taskbarDrift ? 1 : 0, workAreaDrift ? 1 : 0, pillDrift ? 1 : 0);
                            m_wakeTaskbarSnapshot = CaptureTaskbarState();
                        }
                        ++m_wakeFollowUpStep;
                        if (m_armed && m_wakeFollowUpStep < _countof(kWakeVerifyDelaysMs))
                        {
                            const UINT delta = kWakeVerifyDelaysMs[m_wakeFollowUpStep] -
                                kWakeVerifyDelaysMs[m_wakeFollowUpStep - 1];
                            SetTimer(hwnd, kWakeFollowUpTimerId, delta, nullptr);
                        }
                        return 0;
                    }
                    break;

                case kMsgXamlFirstAttached:
                    if (m_armed && !m_previewMode)
                    {
                        ShellDiagLog(L"ShellCtrl", L"Received kMsgXamlFirstAttached -> forcing TopBar sync");
                        ApplyTopBarState(true);
                    }
                    return 0;

                case kMsgPowerOrDisplayResume:
                    if (m_armed && !m_previewMode)
                        TriggerImmediateTopBarWakeSync(L"PowerOrDisplay");
                    return 0;

                case kMsgShakeTriggered:
                    if (m_armed && !m_previewMode && !m_userPaused && !m_overlay.IsOpen())
                    {
                        // Bug #3: reject D3D/presentation, hidden/null cursor, sub-monitor ClipCursor and
                        // borderless-fullscreen games (Minecraft/LWJGL recentering) before opening the Ring.
                        const bool suppressed =
                            GestureEngine::IsGameOrFullscreenCursorCaptured(m_config.shakeSuppressFullscreen);
                        if (!suppressed)
                            OpenRingAt(m_pendingShakePt.x, m_pendingShakePt.y, true);
                    }
                    return 0;

                case kMsgStartOpenSnap:
                    if (m_armed && !m_previewMode && m_pendingOpenSnapHwnd)
                    {
                        HWND target = m_pendingOpenSnapHwnd;
                        const POINT pt = m_pendingOpenSnapPt;
                        m_pendingOpenSnapHwnd = nullptr;
                        m_windowSnap.BeginOpenWindowDrag(target, pt);
                    }
                    return 0;

                case kMsgStartClosedSnap:
                    if (m_armed && !m_previewMode && m_hasPendingClosedSnap)
                    {
                        PendingClosedSnap req = std::move(m_pendingClosedSnap);
                        m_hasPendingClosedSnap = false;
                        m_windowSnap.BeginClosedAppDrag(req.kind, std::move(req.label), std::move(req.pathOrUrl), req.screenPt);
                    }
                    return 0;

                case WM_INPUT:
                    if (m_armed && !m_previewMode)
                        m_gestures.OnRawInput(lp);
                    return DefWindowProcW(hwnd, msg, wp, lp);

                case WM_DISPLAYCHANGE:
                    if (m_armed && !m_previewMode)
                    {
                        m_input.UpdateCachedDpiScale(QueryPrimaryDpiScale());
                        if (!m_standaloneMode && m_config.topBarEnabled)
                            ApplyTopBarState(true);
                        m_mediaIsland.RefreshLayoutAndVisibility();
                    }
                    return 0;

                case WM_SETTINGCHANGE:
                    if (m_armed && !m_previewMode)
                    {
                        constexpr WPARAM kSpiSetLogicalDpiOverride = 0x009Eu;
                        const bool relevantSetting =
                            (wp == 0) ||
                            (wp == SPI_SETWORKAREA) ||
                            (wp == SPI_SETNONCLIENTMETRICS) ||
                            (wp == kSpiSetLogicalDpiOverride);
                        if (relevantSetting)
                        {
                            m_input.UpdateCachedDpiScale(QueryPrimaryDpiScale());
                            if (!m_standaloneMode && m_config.topBarEnabled)
                                ApplyTopBarState(wp == 0);
                            m_mediaIsland.RefreshLayoutAndVisibility();
                        }
                    }
                    return 0;

                default:
                    break;
                }
                return DefWindowProcW(hwnd, msg, wp, lp);
            }

            void CleanupHostHandle() noexcept
            {
                g_activeHostWindow.store(nullptr, std::memory_order_release);
                g_activeControlWindow.store(nullptr, std::memory_order_release);
                g_activeAttemptCookie.store(0, std::memory_order_release);
                if (m_hostProcess)
                {
                    CloseHandle(m_hostProcess);
                    m_hostProcess = nullptr;
                }
            }

            void AcquireHostHandshake(HWND explicitHostWindow = nullptr, UINT_PTR explicitCookie = 0)
            {
                CleanupHostHandle();
                m_hostWindow = explicitHostWindow;
                m_attemptCookie = explicitCookie;

                if (!m_hostWindow)
                {
                    for (int i = 0; i < 15 && !m_hostWindow; ++i)
                    {
                        m_hostWindow = FindWindowW(WINRINGS_HOST_WINDOW_CLASS_W, WINRINGS_HOST_WINDOW_TITLE_W);
                        if (!m_hostWindow)
                            Sleep(40);
                    }
                }
                if (m_hostWindow && IsWindow(m_hostWindow))
                {
                    if (!m_attemptCookie)
                    {
                        m_attemptCookie = reinterpret_cast<UINT_PTR>(
                            GetPropW(m_hostWindow, WINRINGS_HOST_ATTEMPT_COOKIE_PROP_W));
                    }
                    DWORD hostPid = 0;
                    GetWindowThreadProcessId(m_hostWindow, &hostPid);
                    if (hostPid)
                        m_hostProcess = OpenProcess(SYNCHRONIZE, FALSE, hostPid);
                }
                g_activeHostWindow.store(m_hostWindow, std::memory_order_release);
                g_activeControlWindow.store(m_controlHwnd, std::memory_order_release);
                g_activeAttemptCookie.store(m_attemptCookie, std::memory_order_release);
            }

            void PostStatusToHost(WinRingsDllStatus status) noexcept
            {
                if (m_previewMode || !m_hostWindow || !IsWindow(m_hostWindow) || !m_attemptCookie || !m_statusMessage)
                    return;
                const UINT64 packed = (static_cast<UINT64>(GetCurrentProcessId()) << 32) | static_cast<UINT64>(status);
                PostMessageW(m_hostWindow, m_statusMessage,
                    static_cast<WPARAM>(packed),
                    static_cast<LPARAM>(m_attemptCookie));
            }

            void CheckHostWatchdog()
            {
                if (!m_armed)
                    return;
                bool hostGone = false;
                if (!m_hostWindow || !IsWindow(m_hostWindow))
                    hostGone = true;
                else if (m_hostProcess && WaitForSingleObject(m_hostProcess, 0) == WAIT_OBJECT_0)
                    hostGone = true;

                if (hostGone)
                {
                    Disarm(!m_standaloneMode, false);
                    if (m_standaloneMode)
                        PostQuitMessage(0);
                }
            }

            void Arm(bool forPreview)
            {
                if (m_armed)
                    return;

                m_config = SwitcherConfig::LoadOrCreate();
                m_tracker.Initialize(m_controlHwnd);
                m_tracker.SetForegroundChangedCallback([this](HWND fg) {
                    if (!m_previewMode)
                    {
                        m_mediaIsland.OnForegroundChanged();
                        m_windowSnap.OnWindowCreatedOrActivated(fg);
                    }
                });

                RingOverlay::Callbacks overlayCb{};
                overlayCb.openSettings = [this]() {
                    RequestHostOpenSettings(m_shellModule, m_hostWindow);
                };
                overlayCb.saveAndReloadConfig = [this](const SwitcherConfig& updated) {
                    const bool saved = updated.Save();
                    if (!saved)
                        ShellDiagLog(L"ShellCtrl", L"saveAndReloadConfig: SwitcherConfig::Save failed");
                    m_config = updated;
                    ApplyLoadedConfig();
                    if (saved)
                        PostStatusToHost(WINRINGS_DLL_STATUS_CONFIG_CHANGED);
                };
                overlayCb.onToggleTopBarRequested = [this]() {
                    ToggleTopBar();
                };
                overlayCb.onToggleMediaIslandRequested = [this]() {
                    ToggleMediaIsland();
                };
                overlayCb.onStartOpenWindowSnapDrag = [this](HWND targetHwnd, POINT screenPt) {
                    if (!m_previewMode && m_controlHwnd && targetHwnd)
                    {
                        m_pendingOpenSnapHwnd = targetHwnd;
                        m_pendingOpenSnapPt = screenPt;
                        PostMessageW(m_controlHwnd, kMsgStartOpenSnap, 0, 0);
                    }
                };
                overlayCb.onStartClosedAppSnapDrag = [this](SlotKind kind, std::wstring label, std::wstring pathOrUrl, POINT screenPt) {
                    if (!m_previewMode && m_controlHwnd)
                    {
                        m_pendingClosedSnap = PendingClosedSnap{ kind, std::move(label), std::move(pathOrUrl), screenPt };
                        m_hasPendingClosedSnap = true;
                        PostMessageW(m_controlHwnd, kMsgStartClosedSnap, 0, 0);
                    }
                };
                overlayCb.onExitRequested = [this]() {
                    if (m_previewMode)
                        PostQuitMessage(0);
                    else if (m_controlHwnd)
                        PostMessageW(m_controlHwnd, m_commandMessage, WINRINGS_CMD_EXIT, 0);
                };
                overlayCb.onOverlayClosed = [this]() {
                    m_input.ResetTransientState();
                    m_tracker.CancelPointerGlide();
                    if (m_previewMode)
                        PostQuitMessage(0);
                };

                if (!m_overlay.Initialize(m_shellModule, m_shellModule, &m_tracker, std::move(overlayCb), &m_appIndex))
                {
                    m_tracker.Shutdown();
                    if (!forPreview)
                        PostStatusToHost(WINRINGS_DLL_STATUS_FAILED);
                    return;
                }
                m_appIndex.StartAsyncRefresh();
                m_overlay.SetConfig(m_config);

                InputEngine::Callbacks inputCb{};
                inputCb.isRingOpen = [this]() { return m_overlay.IsOpen(); };
                inputCb.isRingLockedOpen = [this]() { return m_overlay.IsLockedOpen(); };
                inputCb.isTrayPreviewOpen = [this]() { return m_overlay.IsOpenedForTrayPreview(); };
                inputCb.isRingDragActive = [this]() { return m_overlay.IsDragOrReorderActive(); };
                inputCb.isPointInOverlay = [this](POINT pt) { return m_overlay.IsPointInActiveBounds(pt); };
                inputCb.getOverlayDpiScale = [this]() { return m_overlay.DpiScale(); };
                inputCb.getActiveProfileId = [this]() { return m_activeProfileId; };
                inputCb.onTriggerPressed = [this](int x, int y, const std::wstring& profileId) {
                    const bool shiftHeld = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                    POINT openPt{ x, y };
                    if (shiftHeld && m_config.shiftCenterOnActiveMonitor)
                        openPt = GetActiveMonitorCenterPhysical();
                    OpenRingAt(openPt.x, openPt.y, false, profileId);
                };
                inputCb.onTriggerReleased = [this](int x, int y, bool isTap) {
                    if (!m_overlay.IsOpen())
                        return;
                    if (isTap)
                    {
                        m_overlay.LockOpen();
                    }
                    else
                    {
                        m_overlay.UpdatePointer(x, y);
                        m_overlay.CommitSelectionAndClose();
                    }
                };
                inputCb.onDoubleTapLastApp = [this]() {
                    SwitchToLastApp();
                };
                inputCb.onMouseMoved = [this](int x, int y) {
                    if (m_overlay.IsOpen())
                        m_overlay.UpdatePointer(x, y);
                };
                inputCb.onMouseWheel = [this](int delta) {
                    if (m_overlay.IsOpen())
                        m_overlay.HandleScrollWheel(delta);
                };
                inputCb.onCancelRequested = [this]() {
                    if (m_overlay.IsOpen())
                        m_overlay.HandleEscapeKey();
                };
                inputCb.onToggleRequested = [this](const std::wstring& profileId) {
                    ToggleStickyRing(profileId);
                };
                inputCb.onCommitRequested = [this]() {
                    if (m_overlay.IsOpen())
                        m_overlay.CommitSelectionAndClose();
                };
                inputCb.onArrowStep = [this](int delta) {
                    if (m_overlay.IsOpen())
                        m_overlay.HandleScrollWheel(delta);
                };
                inputCb.onFilterChar = [this](wchar_t ch) {
                    if (m_overlay.IsOpen())
                        m_overlay.AppendFilterChar(ch);
                };
                inputCb.onFilterBackspace = [this]() {
                    if (m_overlay.IsOpen())
                        m_overlay.BackspaceFilter();
                };
                inputCb.onUserPointerDelta = [this](POINT pt) {
                    m_tracker.OnUserMouseMove(pt);
                };
                inputCb.onDirectSwitchStep = [this]() {
                    StepDirectSwitch();
                };
                inputCb.onDirectSwitchCommit = [this]() {
                    CommitDirectSwitch();
                };
                inputCb.shouldSuppressTouchpadMouse = [this](UINT mouseMsg) {
                    return !m_previewMode && m_gestures.ShouldSuppressMouseButton(mouseMsg);
                };
                inputCb.onMediaIslandWheel = [this](POINT pt, short delta) {
                    if (m_previewMode || !m_mediaIsland.HitTestScreenPoint(pt))
                        return false;
                    m_mediaIsland.PostExternalWheel(delta);
                    return true;
                };
                inputCb.onShakeDetected = [this](POINT pt) {
                    if (!m_previewMode && m_controlHwnd)
                    {
                        m_pendingShakePt = pt;
                        PostMessageW(m_controlHwnd, kMsgShakeTriggered, 0, 0);
                    }
                };
                inputCb.isSnapFallbackDragActive = [this]() {
                    return !m_previewMode && m_windowSnap.IsFallbackDragActive();
                };
                inputCb.onSnapFallbackDragMove = [this](POINT pt) {
                    if (!m_previewMode)
                        m_windowSnap.OnFallbackDragMove(pt);
                };
                inputCb.onSnapFallbackDragRelease = [this](POINT pt) {
                    return !m_previewMode && m_windowSnap.OnFallbackDragRelease(pt);
                };
                inputCb.onSnapFallbackDragCancel = [this]() {
                    if (!m_previewMode)
                        m_windowSnap.CancelActiveDrag();
                };

                m_armed = true;

                if (!forPreview)
                {
                    m_windowSnap.Initialize(m_shellModule);
                    m_windowSnap.UpdateConfig(m_config);
                    HWND ctrlHwnd = m_controlHwnd;
                    if (!m_standaloneMode)
                    {
                        m_fullWorkArea.Initialize(
                            m_shellModule,
                            m_config,
                            [this]() {
                                m_mediaIsland.OnTaskbarVisibilityChanged(m_fullWorkArea.IsTaskbarHidden());
                            },
                            [ctrlHwnd]() {
                                if (ctrlHwnd && IsWindow(ctrlHwnd))
                                    PostMessageW(ctrlHwnd, kMsgPowerOrDisplayResume, 0, 0);
                            });
                    }
                    MediaIsland::Callbacks mediaCb{};
                    mediaCb.getSystemTrayWidthDip = [this]() {
                        return m_standaloneMode ? 0 : XamlTaskbarCtrl::GetSystemTrayWidthDip();
                    };
                    mediaCb.isFullWorkAreaPillActive = [this]() {
                        return !m_standaloneMode && m_config.fullWorkAreaEnabled && m_config.fullWorkAreaPillClip;
                    };
                    mediaCb.onSaveOffsetXPct = [this](int pct) {
                        m_config.mediaIslandOffsetXPct = pct;
                        m_config.Save();
                        m_mediaIsland.UpdateConfig(m_config);
                    };
                    mediaCb.onToggleEnabled = [this]() {
                        ToggleMediaIsland();
                    };
                    mediaCb.onOpenSettings = [this]() {
                        RequestHostOpenSettings(m_shellModule, m_hostWindow);
                    };
                    m_mediaIsland.Initialize(m_shellModule, m_config, std::move(mediaCb));
                    m_mediaIsland.OnTaskbarVisibilityChanged(!m_standaloneMode && m_fullWorkArea.IsTaskbarHidden());
                    if (!m_standaloneMode)
                    {
                        XamlTaskbarCtrl::SetTrayMetricsCallback([this]() {
                            if (!m_previewMode)
                                m_mediaIsland.NotifyLayoutRefresh();
                        });
                    }

                    GestureEngine::Callbacks gestureCb{};
                    gestureCb.isRingOpen = [this]() { return m_overlay.IsOpen(); };
                    gestureCb.onToggleRing = [this]() {
                        if (!m_userPaused)
                            ToggleStickyRing();
                    };
                    gestureCb.onOpenRing = [this]() {
                        if (!m_userPaused && !m_overlay.IsOpen())
                        {
                            POINT pt{};
                            GetCursorPos(&pt);
                            OpenRingAt(pt.x, pt.y, true);
                        }
                    };
                    gestureCb.isPointOverMediaIsland = [this](POINT pt) {
                        return !m_previewMode && m_mediaIsland.HitTestScreenPoint(pt);
                    };
                    gestureCb.onMediaIslandTouchpadWheel = [this](short delta) {
                        if (!m_previewMode)
                            m_mediaIsland.PostTouchpadWheel(delta);
                    };
                    m_gestures.Initialize(m_controlHwnd, m_config, std::move(gestureCb));

                    if (!m_standaloneMode)
                    {
                        const bool hookOk = m_config.topBarEnabled ? TopBarHook::Install() : false;
                        ShellDiagLog(L"ShellCtrl",
                            L"Arm: Radial Switcher ready (tex=%s theme=%s glass=%d tone=%d topBarEnabled=%d dockTop=%d heightDip=%d hideApps=%d hookInstall=%d)",
                            ToString(m_config.surfaceTexture), ToString(m_config.theme), m_config.glassLevel, m_config.lightDarkMode,
                            m_config.topBarEnabled ? 1 : 0, m_config.topBarDockTop ? 1 : 0,
                            m_config.topBarHeightDip, m_config.topBarHideAppButtons ? 1 : 0,
                            hookOk ? 1 : 0);
                        ShellDiagLog(L"ShellCtrl",
                            L"Custom modules armed: FullWorkArea=%d MediaIsland=%d WinKey=%d DirectSwitch=%d TpClick=%d Shake=%d HotCorner=%d DragSnap=%d",
                            m_config.fullWorkAreaEnabled ? 1 : 0, m_config.mediaIslandEnabled ? 1 : 0,
                            m_config.winKeyTrigger ? 1 : 0, m_config.directSwitchEnabled ? 1 : 0,
                            m_config.touchpadPhysLeftClickTrigger ? 1 : 0, m_config.shakeTriggerEnabled ? 1 : 0,
                            m_config.hotCornerEnabled ? 1 : 0, m_config.dragToSnapEnabled ? 1 : 0);

                        XamlTaskbarCtrl::StartAttachment(m_shellModule, m_config, [ctrlHwnd]() {
                            if (ctrlHwnd && IsWindow(ctrlHwnd))
                                PostMessageW(ctrlHwnd, kMsgXamlFirstAttached, 0, 0);
                        });
                        ++m_topBarDesiredGen;
                        SetTimer(m_controlHwnd, kTopBarRetryTimerId, 1000, nullptr);
                        ApplyTopBarState(true);
                    }
                    else
                    {
                        ShellDiagLog(L"ShellCtrl",
                            L"Standalone mode armed (Explorer/TopBar hooks skipped): MediaIsland=%d WinKey=%d DirectSwitch=%d TpClick=%d Shake=%d HotCorner=%d DragSnap=%d",
                            m_config.mediaIslandEnabled ? 1 : 0,
                            m_config.winKeyTrigger ? 1 : 0, m_config.directSwitchEnabled ? 1 : 0,
                            m_config.touchpadPhysLeftClickTrigger ? 1 : 0, m_config.shakeTriggerEnabled ? 1 : 0,
                            m_config.hotCornerEnabled ? 1 : 0, m_config.dragToSnapEnabled ? 1 : 0);
                    }
                }

                // Install global LL hooks after heavy UI/COM init so hook callbacks never stall at boot.
                m_input.Install(m_config, std::move(inputCb));
                m_input.UpdateCachedDpiScale(QueryPrimaryDpiScale());
                m_input.SetSuspended(false);
                m_watchdogHasCursorPt = false;
                m_watchdogMouseStallTicks = 0;
                m_watchdogLastMouseHookTick = m_input.LastMouseHookTick();

                if (!forPreview)
                    PostStatusToHost(WINRINGS_DLL_STATUS_READY);
            }

            void Disarm(bool restoreTopBar, bool notifyHost)
            {
                if (!m_armed)
                {
                    if (notifyHost)
                        PostStatusToHost(WINRINGS_DLL_STATUS_DISARMED);
                    return;
                }

                ShellDiagLog(L"ShellCtrl", L"Disarm(restoreTopBar=%d notifyHost=%d)",
                    restoreTopBar ? 1 : 0, notifyHost ? 1 : 0);

                if (!m_standaloneMode)
                    XamlTaskbarCtrl::SetTrayMetricsCallback(nullptr);
                if (m_controlHwnd && !m_previewMode && !m_standaloneMode)
                {
                    KillTimer(m_controlHwnd, kTopBarRetryTimerId);
                    KillTimer(m_controlHwnd, kWakeFollowUpTimerId);
                }
                m_wakeFollowUpStep = 0;

                m_armed = false;
                m_topBarHookAppliedGen = 0;
                m_tracker.SetMruFrozen(false);
                m_directSwitchList.clear();
                m_directSwitchIndex = 0;
                m_pendingOpenSnapHwnd = nullptr;
                m_hasPendingClosedSnap = false;
                m_input.Uninstall();
                if (!m_previewMode)
                {
                    if (!m_standaloneMode)
                        TopBarHook::RemoveTrayTopLock(m_shellModule);
                    m_windowSnap.Shutdown();
                    m_gestures.Shutdown();
                    m_mediaIsland.Shutdown();
                    if (!m_standaloneMode)
                        m_fullWorkArea.Shutdown();
                }
                if (m_overlay.IsOpen())
                    m_overlay.Dismiss();
                m_overlay.Shutdown();
                m_appIndex.Shutdown();
                m_tracker.Shutdown();

                if (restoreTopBar && !m_previewMode && !m_standaloneMode)
                {
                    XamlTaskbarCtrl::RestoreAll();
                    HMODULE shellMod = m_shellModule;
                    TopBarHook::RestoreAndUnhook([shellMod](std::function<void()> fn) {
                        if (XamlTaskbarCtrl::RunOnUiThread(fn, 1500))
                            return true;
                        return TopBarHook::RunOnPrimaryTaskbarThread(shellMod, std::move(fn), 1500);
                    });
                }

                if (notifyHost && !m_previewMode)
                    PostStatusToHost(WINRINGS_DLL_STATUS_DISARMED);

                g_activeHostWindow.store(nullptr, std::memory_order_release);
                g_activeControlWindow.store(nullptr, std::memory_order_release);
                g_activeAttemptCookie.store(0, std::memory_order_release);
            }

            void HandleReattach(HWND newHostWindow)
            {
                Disarm(!m_standaloneMode, false);
                AcquireHostHandshake(newHostWindow, 0);
                Arm(false);
            }

            void OpenRingAt(int x, int y, bool lockOpen, const std::wstring& profileId = L"default")
            {
                m_lastRingToggleTick = GetTickCount64();
                m_activeProfileId = m_config.ResolveProfile(profileId).id;
                if (!m_overlay.IsOpen())
                    m_tracker.RecordForegroundBeforeOpen(m_overlay.Hwnd());
                m_appIndex.EnsureFreshAsync();
                m_overlay.SetActiveProfileId(m_activeProfileId);
                auto slots = SlotModel::BuildRingSlots(
                    m_overlay.Hwnd(), m_config, m_tracker, m_tracker.WicFactory(), &m_appIndex, m_activeProfileId);
                m_overlay.OpenAt(x, y, std::move(slots), lockOpen, m_activeProfileId);
            }

            void ToggleStickyRing(const std::wstring& profileId = L"default")
            {
                m_lastRingToggleTick = GetTickCount64();
                const std::wstring targetProf = m_config.ResolveProfile(profileId).id;
                if (m_overlay.IsOpen())
                {
                    if (_wcsicmp(m_activeProfileId.c_str(), targetProf.c_str()) == 0)
                    {
                        m_overlay.Dismiss();
                        return;
                    }
                    // A different profile's trigger while open switches the Ring in place.
                    m_activeProfileId = targetProf;
                    m_overlay.SetActiveProfileId(m_activeProfileId);
                    auto slots = SlotModel::BuildRingSlots(
                        m_overlay.Hwnd(), m_config, m_tracker, m_tracker.WicFactory(), &m_appIndex, m_activeProfileId);
                    m_overlay.RefreshSlots(std::move(slots));
                    return;
                }
                POINT pt{};
                GetCursorPos(&pt);
                const bool shiftHeld = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                if (shiftHeld && m_config.shiftCenterOnActiveMonitor)
                    pt = GetActiveMonitorCenterPhysical();
                OpenRingAt(pt.x, pt.y, true, targetProf);
            }

            void SwitchToLastApp()
            {
                if (m_overlay.IsOpen())
                    m_overlay.Dismiss();
                HWND prev = m_tracker.ResolvePreviousSwitchTarget(m_overlay.Hwnd());
                if (!prev || !IsWindow(prev))
                    prev = m_tracker.PreviousActiveWindow();
                if (!prev || !IsWindow(prev))
                    prev = m_tracker.LastActiveWindow();
                if (prev && IsWindow(prev))
                {
                    const bool shiftHeld = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                    m_tracker.ActivateWindow(prev,
                        shiftHeld && m_config.shiftCenterOnActiveMonitor,
                        m_config.pointerFollow);
                }
            }

            void StepDirectSwitch()
            {
                if (m_directSwitchList.empty())
                {
                    m_tracker.SetMruFrozen(true);
                    m_directSwitchList = m_tracker.GetEligibleMruWindows(m_overlay.Hwnd());
                    if (m_directSwitchList.empty())
                    {
                        m_tracker.SetMruFrozen(false);
                        return;
                    }
                    m_directSwitchIndex = (m_directSwitchList.size() > 1) ? 1u : 0u;
                }
                else
                {
                    m_directSwitchIndex = (m_directSwitchIndex + 1u) % m_directSwitchList.size();
                }
                m_tracker.ActivateWindowDirect(m_directSwitchList[m_directSwitchIndex], false);
            }

            void CommitDirectSwitch()
            {
                m_tracker.SetMruFrozen(false);
                if (!m_directSwitchList.empty() && m_directSwitchIndex < m_directSwitchList.size())
                {
                    if (m_directSwitchList.size() > 1 && m_directSwitchIndex != 0)
                        m_tracker.OnWinEventForeground(m_directSwitchList[0]);
                    m_tracker.OnWinEventForeground(m_directSwitchList[m_directSwitchIndex]);
                }
                m_directSwitchList.clear();
                m_directSwitchIndex = 0;
            }

            void ReloadConfiguration()
            {
                if (!m_armed)
                    return;
                m_config = SwitcherConfig::LoadOrCreate();
                ShellDiagLog(L"ShellCtrl",
                    L"ReloadConfiguration: tex=%s theme=%s glass=%d tone=%d topBarEnabled=%d dockTop=%d heightDip=%d media=%d",
                    ToString(m_config.surfaceTexture), ToString(m_config.theme), m_config.glassLevel, m_config.lightDarkMode,
                    m_config.topBarEnabled ? 1 : 0, m_config.topBarDockTop ? 1 : 0,
                    m_config.topBarHeightDip, m_config.mediaIslandEnabled ? 1 : 0);
                ApplyLoadedConfig();
            }

            void ToggleTopBar()
            {
                if (!m_armed)
                    return;
                const bool prev = m_config.topBarEnabled;
                m_config.topBarEnabled = !m_config.topBarEnabled;
                const bool saved = m_config.Save();
                ShellDiagLog(L"ShellCtrl", L"ToggleTopBar: %d -> %d (saved=%d xamlAttached=%d hooked=%d)",
                    prev ? 1 : 0, m_config.topBarEnabled ? 1 : 0, saved ? 1 : 0,
                    XamlTaskbarCtrl::IsAttached() ? 1 : 0, TopBarHook::IsHooked() ? 1 : 0);
                ApplyLoadedConfig();
            }

            void ToggleMediaIsland()
            {
                if (!m_armed)
                    return;
                const bool prev = m_config.mediaIslandEnabled;
                m_config.mediaIslandEnabled = !m_config.mediaIslandEnabled;
                const bool saved = m_config.Save();
                ShellDiagLog(L"ShellCtrl", L"ToggleMediaIsland: %d -> %d (saved=%d)",
                    prev ? 1 : 0, m_config.mediaIslandEnabled ? 1 : 0, saved ? 1 : 0);
                ApplyLoadedConfig();
            }

            void ApplyLoadedConfig()
            {
                m_activeProfileId = m_config.ResolveProfile(m_activeProfileId).id;
                m_overlay.SetActiveProfileId(m_activeProfileId);
                m_overlay.SetConfig(m_config);
                m_input.UpdateConfig(m_config);
                m_input.UpdateCachedDpiScale(QueryPrimaryDpiScale());
                if (m_overlay.IsOpen())
                {
                    auto slots = SlotModel::BuildRingSlots(
                        m_overlay.Hwnd(), m_config, m_tracker, m_tracker.WicFactory(), &m_appIndex, m_activeProfileId);
                    m_overlay.RefreshSlots(std::move(slots));
                }
                if (!m_previewMode)
                {
                    m_windowSnap.UpdateConfig(m_config);
                    m_gestures.UpdateConfig(m_config);
                    m_mediaIsland.UpdateConfig(m_config);
                    if (!m_standaloneMode)
                    {
                        m_fullWorkArea.UpdateConfig(m_config);
                        ++m_topBarDesiredGen;
                        if (m_config.topBarEnabled && !TopBarHook::IsHooked())
                            TopBarHook::Install();
                        ApplyTopBarState(true);
                    }
                }
            }

            // Live Settings stream from WinRingsHost.exe (WM_COPYDATA / WINRINGS_COPYDATA_DELTA_V1).
            bool HandleDeltaPacket(const WinRingsDeltaPacket& pkt)
            {
                if (!m_armed)
                    return false;

                switch (pkt.op)
                {
                case DeltaOp::SetLook:
                    if (!ApplyDeltaToConfig(m_config, pkt))
                        return false;
                    m_overlay.SetConfig(m_config);
                    return true;

                case DeltaOp::SetGestures:
                case DeltaOp::SetTriggers:
                    if (!ApplyDeltaToConfig(m_config, pkt))
                        return false;
                    m_overlay.SetConfig(m_config);
                    m_input.UpdateConfig(m_config);
                    return true;

                case DeltaOp::PreviewLiveRing:
                    if (pkt.intParam != 0)
                    {
                        const std::wstring reqProf = (pkt.previewProfileId[0] != L'\0')
                            ? std::wstring(pkt.previewProfileId)
                            : m_activeProfileId;
                        const std::wstring targetProf = m_config.ResolveProfile(reqProf).id;
                        const bool forTrayPreview = (pkt.intParam == 1);
                        const bool hasAnchor = (pkt.anchorScreenX != 0 || pkt.anchorScreenY != 0);
                        m_overlay.SetOpenedForTrayPreview(forTrayPreview);
                        if (!m_overlay.IsOpen())
                        {
                            const POINT pt = hasAnchor
                                ? POINT{ pkt.anchorScreenX, pkt.anchorScreenY }
                                : GetActiveMonitorCenterPhysical();
                            OpenRingAt(pt.x, pt.y, true, targetProf);
                        }
                        else
                        {
                            if (_wcsicmp(m_activeProfileId.c_str(), targetProf.c_str()) != 0)
                            {
                                m_activeProfileId = targetProf;
                                m_overlay.SetActiveProfileId(m_activeProfileId);
                                auto slots = SlotModel::BuildRingSlots(
                                    m_overlay.Hwnd(), m_config, m_tracker, m_tracker.WicFactory(), &m_appIndex, m_activeProfileId);
                                m_overlay.RefreshSlots(std::move(slots));
                            }
                            if (hasAnchor)
                                m_overlay.RepositionTo(pkt.anchorScreenX, pkt.anchorScreenY);
                        }
                        m_overlay.LockOpen();
                        m_overlay.SetOpenedForTrayPreview(forTrayPreview);
                    }
                    else
                    {
                        if (m_overlay.IsOpen() && m_overlay.IsOpenedForTrayPreview())
                            m_overlay.Dismiss();
                    }
                    return true;

                case DeltaOp::FlushSaveToDisk:
                    return m_config.Save();

                case DeltaOp::ReloadFromDisk:
                    m_config = SwitcherConfig::LoadOrCreate();
                    if (pkt.previewProfileId[0] != L'\0')
                        m_activeProfileId = pkt.previewProfileId;
                    ShellDiagLog(L"ShellCtrl", L"Delta ReloadFromDisk: tex=%s topBar=%d media=%d fullWork=%d",
                        ToString(m_config.surfaceTexture), m_config.topBarEnabled ? 1 : 0,
                        m_config.mediaIslandEnabled ? 1 : 0, m_config.fullWorkAreaEnabled ? 1 : 0);
                    ApplyLoadedConfig();
                    return true;

                case DeltaOp::SetRingPaused:
                    m_userPaused = (pkt.intParam != 0);
                    m_input.SetSuspended(m_userPaused);
                    if (!m_userPaused)
                        m_input.ResetTransientState();
                    if (m_userPaused && m_overlay.IsOpen())
                        m_overlay.Dismiss();
                    ShellDiagLog(L"ShellCtrl", L"Delta SetRingPaused=%d", m_userPaused ? 1 : 0);
                    return true;

                default:
                    return false;
                }
            }

            void SyncTrayTopBarLock()
            {
                if (m_previewMode || m_standaloneMode)
                    return;
                HWND ctrlHwnd = m_controlHwnd;
                const bool wantLock = m_config.topBarEnabled && m_config.topBarDockTop;
                TopBarHook::SyncTrayTopLock(
                    m_shellModule,
                    wantLock,
                    m_config.topBarHeightDip,
                    [ctrlHwnd]() {
                        if (ctrlHwnd && IsWindow(ctrlHwnd))
                            PostMessageW(ctrlHwnd, kMsgPowerOrDisplayResume, 0, 0);
                    });
            }

            void TriggerImmediateTopBarWakeSync(const wchar_t* reason)
            {
                if (!m_armed || m_previewMode)
                    return;
                // Coalesce the burst of PBT_APMRESUMEAUTOMATIC / display-on / unlock / RefreshInput /
                // TaskbarCreated notifications that Windows fires together on wake: one sync per 150 ms.
                const ULONGLONG now = GetTickCount64();
                if (m_lastWakeSyncTick != 0 && (now - m_lastWakeSyncTick) < kWakeSyncCoalesceMs)
                {
                    ShellDiagLog(L"ShellCtrl", L"Wake/Display sync (%s) coalesced (+%llums)",
                        reason ? reason : L"Unknown", now - m_lastWakeSyncTick);
                    return;
                }
                m_lastWakeSyncTick = now;
                ShellDiagLog(L"ShellCtrl", L"Wake/Display sync (%s) topBar=%d dockTop=%d",
                    reason ? reason : L"Unknown",
                    m_config.topBarEnabled ? 1 : 0,
                    m_config.topBarDockTop ? 1 : 0);
                m_input.UpdateCachedDpiScale(QueryPrimaryDpiScale());
                m_watchdogMouseStallTicks = 0;
                m_watchdogLastMouseHookTick = m_input.LastMouseHookTick();
                if (!m_standaloneMode)
                {
                    ApplyTopBarState(true);
                    m_fullWorkArea.OnWakeOrUnlockImmediate();
                }
                m_mediaIsland.RefreshLayoutAndVisibility();
                if (!m_standaloneMode)
                {
                    m_wakeTaskbarSnapshot = CaptureTaskbarState();
                    if (m_controlHwnd)
                    {
                        m_wakeFollowUpStep = 0;
                        SetTimer(m_controlHwnd, kWakeFollowUpTimerId, kWakeVerifyDelaysMs[0], nullptr);
                    }
                }
            }

            void ApplyTopBarState(bool forceHookReapply)
            {
                if (m_previewMode || m_standaloneMode)
                    return;

                SyncTrayTopBarLock();
                XamlTaskbarCtrl::ApplyConfig(m_config);
                if (!XamlTaskbarCtrl::IsAttached())
                    XamlTaskbarCtrl::EnsureAttachRetry(m_shellModule, m_config);

                if (m_config.topBarEnabled && !TopBarHook::IsHooked())
                    TopBarHook::Install();

                if (TopBarHook::IsHooked() && (forceHookReapply || m_topBarHookAppliedGen != m_topBarDesiredGen))
                {
                    const bool en = m_config.topBarEnabled;
                    const bool top = m_config.topBarDockTop;
                    const int h = m_config.topBarHeightDip;
                    const bool allMon = m_config.topBarAllMonitors;
                    auto applied = std::make_shared<std::atomic<bool>>(false);
                    auto applyFn = [en, top, h, allMon, applied]() {
                        if (TopBarHook::ApplyOnTaskbarUiThread(en, top, h, allMon))
                            applied->store(true, std::memory_order_release);
                    };

                    const wchar_t* dispatchVia = L"Failed";
                    bool dispatched = false;
                    if (XamlTaskbarCtrl::RunOnUiThread(applyFn, 1500))
                    {
                        dispatched = true;
                        dispatchVia = L"XamlUiThread";
                    }
                    else if (TopBarHook::RunOnPrimaryTaskbarThread(m_shellModule, applyFn, 1500))
                    {
                        dispatched = true;
                        dispatchVia = L"TrayThreadFallback";
                    }

                    const bool appliedOk = dispatched && applied->load(std::memory_order_acquire);
                    ShellDiagLog(L"ShellCtrl",
                        L"ApplyTopBarState: en=%d top=%d h=%d xamlAttached=%d dispatch=%s applied=%d",
                        en ? 1 : 0, top ? 1 : 0, h, XamlTaskbarCtrl::IsAttached() ? 1 : 0, dispatchVia,
                        appliedOk ? 1 : 0);

                    if (appliedOk)
                        m_topBarHookAppliedGen = m_topBarDesiredGen;
                }

                if (!XamlTaskbarCtrl::IsAttached() ||
                    (TopBarHook::IsHooked() && m_topBarHookAppliedGen != m_topBarDesiredGen))
                {
                    SetTimer(m_controlHwnd, kTopBarRetryTimerId, 1000, nullptr);
                }
            }

            UINT32 QueryShellStateBits() const noexcept
            {
                UINT32 bits = 0;
                if (m_armed)
                    bits |= WINRINGS_STATE_RING_READY;
                if (m_userPaused)
                    bits |= WINRINGS_STATE_RING_PAUSED;
                if (m_previewMode)
                    return bits;
                if (m_standaloneMode)
                {
                    bits |= WINRINGS_STATE_STANDALONE_MODE;
                }
                else
                {
                    bits |= XamlTaskbarCtrl::GetStateBits();
                    if (TopBarHook::IsHooked())
                        bits |= WINRINGS_STATE_TOPBAR_HOOKED;
                }
                if (m_mediaIsland.IsActiveVisible())
                    bits |= WINRINGS_STATE_MEDIA_ISLAND_ACTIVE;
                return bits;
            }

            HMODULE m_shellModule = nullptr;
            bool m_previewMode = false;
            bool m_standaloneMode = false;
            HWND m_explicitHostWindow = nullptr;
            UINT_PTR m_explicitCookie = 0;
            bool m_armed = false;
            bool m_userPaused = false;
            std::wstring m_activeProfileId = L"default";

            HWND m_controlHwnd = nullptr;
            HWND m_hostWindow = nullptr;
            HANDLE m_hostProcess = nullptr;
            UINT_PTR m_attemptCookie = 0;

            UINT m_statusMessage = 0;
            UINT m_commandMessage = 0;
            UINT m_shellHookMessage = 0;
            uint64_t m_topBarDesiredGen = 0;
            uint64_t m_topBarHookAppliedGen = 0;

            struct PendingClosedSnap
            {
                SlotKind kind = SlotKind::App;
                std::wstring label;
                std::wstring pathOrUrl;
                POINT screenPt{};
            };

            SwitcherConfig m_config;
            AppIndex m_appIndex;
            WindowTracker m_tracker;
            RingOverlay m_overlay;
            InputEngine m_input;
            FullWorkAreaCtrl m_fullWorkArea;
            GestureEngine m_gestures;
            MediaIsland m_mediaIsland;
            WindowSnapCtrl m_windowSnap;
            std::vector<HWND> m_directSwitchList;
            size_t m_directSwitchIndex = 0;
            POINT m_pendingShakePt{};
            HWND m_pendingOpenSnapHwnd = nullptr;
            POINT m_pendingOpenSnapPt{};
            POINT m_watchdogLastCursorPt{};
            bool m_watchdogHasCursorPt = false;
            ULONGLONG m_watchdogLastMouseHookTick = 0;
            ULONGLONG m_lastWatchdogReinstallTick = 0;
            ULONGLONG m_lastRingToggleTick = 0;
            int m_watchdogMouseStallTicks = 0;
            size_t m_wakeFollowUpStep = 0;
            ULONGLONG m_lastWakeSyncTick = 0;
            TaskbarStateSnapshot m_wakeTaskbarSnapshot{};
            PendingClosedSnap m_pendingClosedSnap;
            bool m_hasPendingClosedSnap = false;
        };

        std::atomic<bool> g_explorerStarted{ false };
        std::atomic<bool> g_standaloneStarted{ false };

        struct StandaloneThreadParams
        {
            HMODULE shellModule = nullptr;
            HWND hostWindow = nullptr;
            UINT_PTR attemptCookie = 0;
        };

        DWORD WINAPI ExplorerUiThreadProc(void* param)
        {
            HMODULE shellMod = static_cast<HMODULE>(param);
            ControllerRuntime runtime(shellMod, false);
            return static_cast<DWORD>(runtime.Run());
        }

        DWORD WINAPI StandaloneUiThreadProc(void* param)
        {
            std::unique_ptr<StandaloneThreadParams> p(static_cast<StandaloneThreadParams*>(param));
            DWORD res = 1;
            if (p)
            {
                ControllerRuntime runtime(p->shellModule, false, true, p->hostWindow, p->attemptCookie);
                res = static_cast<DWORD>(runtime.Run());
            }
            g_standaloneStarted.store(false, std::memory_order_release);
            return res;
        }
    } // namespace

    void ShellController::BootstrapInExplorer(HMODULE shellModule)
    {
        if (!IsCurrentProcessExplorer())
            return;

        if (g_explorerStarted.exchange(true, std::memory_order_acq_rel))
            return;

        // Pin WinRingsShell.dll inside explorer.exe for its lifetime; --exit only disarms.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&ShellController::BootstrapInExplorer),
            &pinned);

        HANDLE th = CreateThread(nullptr, 0, ExplorerUiThreadProc, shellModule, 0, nullptr);
        if (th)
            CloseHandle(th);
        else
            g_explorerStarted.store(false, std::memory_order_release);
    }

    HANDLE ShellController::StartStandalone(HMODULE shellModule, HWND hostWindow, UINT_PTR attemptCookie)
    {
        if (!shellModule || !hostWindow || !IsWindow(hostWindow) || !attemptCookie)
            return nullptr;

        if (g_standaloneStarted.exchange(true, std::memory_order_acq_rel))
            return nullptr;

        auto params = std::make_unique<StandaloneThreadParams>();
        params->shellModule = shellModule;
        params->hostWindow = hostWindow;
        params->attemptCookie = attemptCookie;

        HANDLE th = CreateThread(nullptr, 0, StandaloneUiThreadProc, params.get(), 0, nullptr);
        if (!th)
        {
            g_standaloneStarted.store(false, std::memory_order_release);
            return nullptr;
        }
        params.release();
        return th;
    }

    int ShellController::RunStandalonePreview(HMODULE shellModule)
    {
        ControllerRuntime runtime(shellModule, true);
        return runtime.Run();
    }

    bool ShellController::RequestShutdownFromApi(HWND controlWindow) noexcept
    {
        if (!controlWindow || !IsWindow(controlWindow))
            return false;
        const UINT cmdMsg = RegisterWindowMessageW(WINRINGS_SHELL_COMMAND_MESSAGE_W);
        if (!cmdMsg)
            return false;
        return PostMessageW(controlWindow, cmdMsg, WINRINGS_CMD_EXIT, 0) != FALSE;
    }

    bool ShellController::RequestHostWindowAction(
        WinRingsAdminWindowActionKind action,
        HWND targetHwnd,
        DWORD targetPid,
        int x,
        int y,
        int cx,
        int cy,
        UINT swpFlags) noexcept
    {
        HWND hostWnd = g_activeHostWindow.load(std::memory_order_acquire);
        HWND ctrlWnd = g_activeControlWindow.load(std::memory_order_acquire);
        const UINT_PTR cookie = g_activeAttemptCookie.load(std::memory_order_acquire);
        if (!hostWnd || !IsWindow(hostWnd) || !ctrlWnd || !IsWindow(ctrlWnd) || !cookie)
            return false;

        DWORD hostPid = 0;
        GetWindowThreadProcessId(hostWnd, &hostPid);
        if (hostPid == GetCurrentProcessId())
            return false;

        WinRingsAdminWindowActionPayload payload{};
        payload.cbSize = sizeof(payload);
        payload.action = static_cast<UINT32>(action);
        payload.attemptCookie = static_cast<UINT64>(cookie);
        payload.targetHwnd = static_cast<UINT64>(reinterpret_cast<ULONG_PTR>(targetHwnd));
        payload.targetPid = static_cast<UINT32>(targetPid);
        payload.swpFlags = static_cast<UINT32>(swpFlags);
        payload.x = x;
        payload.y = y;
        payload.cx = cx;
        payload.cy = cy;

        COPYDATASTRUCT cds{};
        cds.dwData = WINRINGS_COPYDATA_WINDOW_ACTION;
        cds.cbData = sizeof(payload);
        cds.lpData = &payload;

        DWORD_PTR res = 0;
        const LRESULT sent = SendMessageTimeoutW(
            hostWnd, WM_COPYDATA,
            reinterpret_cast<WPARAM>(ctrlWnd),
            reinterpret_cast<LPARAM>(&cds),
            SMTO_ABORTIFHUNG | SMTO_BLOCK,
            120,
            &res);
        return sent != 0 && res != 0;
    }
} // namespace winrings
