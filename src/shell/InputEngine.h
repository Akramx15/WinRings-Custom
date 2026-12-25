#pragma once

#include <Windows.h>
#include <array>
#include <functional>
#include <string>

#include "../shared/MouseSafetyMath.h"
#include "../shared/WinRingsConfig.h"

namespace winrings
{
    class InputEngine
    {
    public:
        struct Callbacks
        {
            std::function<bool()> isRingOpen;
            std::function<bool()> isRingLockedOpen;
            std::function<bool()> isTrayPreviewOpen;
            std::function<bool()> isRingDragActive;
            std::function<bool(POINT screenPt)> isPointInOverlay;
            std::function<double()> getOverlayDpiScale;
            std::function<std::wstring()> getActiveProfileId;
            std::function<bool(POINT screenPt, bool isKeyboard)> shouldProcessInput;
            std::function<void(int screenX, int screenY, const std::wstring& profileId)> onTriggerPressed;
            std::function<void(int screenX, int screenY, bool isTap)> onTriggerReleased;
            std::function<void()> onDoubleTapLastApp;
            std::function<void(int screenX, int screenY)> onMouseMoved;
            std::function<void(int wheelDelta)> onMouseWheel;
            std::function<void()> onCancelRequested;
            std::function<void(const std::wstring& profileId)> onToggleRequested;
            std::function<void()> onCommitRequested;
            std::function<void(int stepDelta)> onArrowStep;
            std::function<void(wchar_t ch)> onFilterChar;
            std::function<void()> onFilterBackspace;
            std::function<void(POINT screenPt)> onUserPointerDelta;
            std::function<void()> onDirectSwitchStep;
            std::function<void()> onDirectSwitchCommit;
            std::function<bool(UINT msg)> shouldSuppressTouchpadMouse;
            std::function<bool(POINT screenPt, short wheelDelta)> onMediaIslandWheel;
            std::function<void(POINT screenPt)> onShakeDetected;
            std::function<bool()> isSnapFallbackDragActive;
            std::function<void(POINT screenPt)> onSnapFallbackDragMove;
            std::function<bool(POINT screenPt)> onSnapFallbackDragRelease;
            std::function<void()> onSnapFallbackDragCancel;
        };

        InputEngine() = default;
        ~InputEngine();

        InputEngine(const InputEngine&) = delete;
        InputEngine& operator=(const InputEngine&) = delete;

        bool Install(const SwitcherConfig& config, Callbacks callbacks);
        void Uninstall();
        bool ReinstallHooks();
        void UpdateConfig(const SwitcherConfig& config);
        void SetSuspended(bool suspended) noexcept;
        bool IsSuspended() const noexcept { return m_suspended; }
        bool AreHooksInstalled() const noexcept { return m_keyboardHook != nullptr && m_mouseHook != nullptr; }
        ULONGLONG LastMouseHookTick() const noexcept { return m_lastMouseHookTick; }
        ULONGLONG LastKeyboardHookTick() const noexcept { return m_lastKeyboardHookTick; }
        void UpdateCachedDpiScale(double dpiScale) noexcept;
        void ResetShakeState() noexcept;
        void ResetTransientState() noexcept;

    private:
        struct ShakeReversal
        {
            ULONGLONG tickMs = 0;
            double ampPx = 0.0;
            POINT startPt{};
            POINT endPt{};
            double stepPx = 0.0;
        };

        static LRESULT CALLBACK KeyboardHookProc(int code, WPARAM wp, LPARAM lp);
        static LRESULT CALLBACK MouseHookProc(int code, WPARAM wp, LPARAM lp);

        LRESULT HandleKeyboard(int code, WPARAM wp, LPARAM lp);
        LRESULT HandleMouse(int code, WPARAM wp, LPARAM lp);

        bool AreModifiersExact(UINT requiredMods, UINT ignoreModVk = 0) const noexcept;
        int FindMatchingKeyChord(DWORD rawVk, bool allowExtraShift = false) const noexcept;
        bool ResolveSoloModifierBinding(DWORD rawVk, TriggerBinding& outBinding) const noexcept;
        int FindMatchingMouseTrigger(UINT msg, DWORD mouseData, bool& outIsUp) const noexcept;
        int FindRightLeftChordTrigger() const noexcept;
        bool IsDirectSwitchMatch(DWORD vkCode) const noexcept;
        bool IsDirectSwitchModifierVk(DWORD vkCode) const noexcept;
        bool IsKeyPartOfActiveBinding(DWORD normVk) const noexcept;
        bool IsSameOpenProfile(const std::wstring& triggerProf) const noexcept;
        bool IsWinKeyHeld() const noexcept;
        static void InjectModifierMaskTap() noexcept;
        bool IsDoubleTapAllowed(const std::wstring& profileId) const noexcept;
        bool CheckAndConsumeDoubleTap(LONGLONG nowQpc, const std::wstring& profileId) noexcept;
        bool TryConsumeDoubleTapOnPress(const std::wstring& profileId) noexcept;

        void StartTrigger(bool mouseTrigger, const TriggerBinding& binding);
        void EndTrigger();

        SwitcherConfig m_config;
        Callbacks m_callbacks;
        HHOOK m_keyboardHook = nullptr;
        HHOOK m_mouseHook = nullptr;

        bool m_suspended = false;
        bool m_triggerHeld = false;
        bool m_mouseTrigger = false;
        DismissedPressSource m_dismissedSource = DismissedPressSource::None;
        bool m_swallowedLeftDownForChord = false;
        TriggerBinding m_activeBinding{};

        bool m_soloModCandidate = false;
        UINT m_soloModVk = 0;
        bool m_soloModChorded = false;
        std::wstring m_soloModProfileId;
        bool m_winKeyDown = false;
        LONGLONG m_winKeyDownQpc = 0;
        bool m_directSwitchActive = false;

        bool m_rightButtonDown = false;
        bool m_chordActive = false;
        bool m_outsideClickPending = false;
        double m_cachedDpiScale = 1.0;
        ULONGLONG m_lastMouseHookTick = 0;
        ULONGLONG m_lastKeyboardHookTick = 0;

        bool m_hasShakeLastPt = false;
        POINT m_shakeLastPt{};
        double m_shakeSegDx = 0.0;
        double m_shakeSegDy = 0.0;
        double m_shakeRevBackAccum = 0.0;
        ULONGLONG m_shakeSegLastTick = 0;
        ULONGLONG m_shakeCooldownUntil = 0;
        std::array<ShakeReversal, 16> m_shakeReversals{};
        size_t m_shakeRevHead = 0;
        size_t m_shakeRevCount = 0;

        LONGLONG m_triggerDownQpc = 0;
        LONGLONG m_lastTapQpc = 0;
        std::wstring m_lastTapProfileId;
        LONGLONG m_qpcFreq = 1;
        POINT m_triggerOrigin{};
        POINT m_outsideClickOrigin{};

        static InputEngine* s_instance;
    };
} // namespace winrings
