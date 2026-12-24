#pragma once

#include "OverlayWindow.g.h"
#include "OverlayWindow.xaml.g.h"
#include "MonitorManager.h"
#include <utility>
#include <vector>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include "AlwaysActiveAcrylicBackdrop.h"

namespace winrt::ClickBrightness::implementation
{
    struct OverlayWindow : OverlayWindowT<OverlayWindow>
    {
        OverlayWindow();
        ~OverlayWindow();

        void TriggerBrightnessDelta(int delta, bool showOsd = true);
        void TriggerBrightnessSet(int target, bool showOsd = true);
        void TriggerBrightnessDeltaForTarget(const std::wstring& targetMonitorId, int delta, bool showOsd = true);
        void TriggerTrayWheelForTarget(const std::wstring& targetMonitorId, int delta, int showOsdOverride = -1);
        void TriggerBrightnessSetForTarget(const std::wstring& targetMonitorId, int target, bool showOsd = true);
        void ShowBatchOsd(const std::vector<std::pair<std::wstring, int>>& targets);
        void ApplyPendingBrightness();
        void CancelPendingChangeForTarget(const std::wstring& targetMonitorId);
        bool HasPendingChange() const { return m_hasPendingChange; }
        void UpdateContent(int brightness);
        void UpdateMultiContent(const std::wstring& targetMonitorId, int brightness);
        void UpdateMultiContentEntries(const std::vector<BrightnessChangeEntry>& entries);
        void UpdateTheme();
        void ResetGraphics();
        void RefreshOnDisplayChange();
        void PositionWindow();
        void HideWindow();
        void DestroyWindow();

    private:
        enum class AnimState { None, Showing, Hiding };

        void SetupWindow();
        void SetupBackdrop();
        void DetachBackdrop();
        void StartShowAnimation();
        void StartHideAnimation();
        void StopAnimation();
        void UpdateAnimation();
        void FinishHide();
        void EnsureTimersInitialized();
        void ScheduleHideTimer(int timeoutMs);
        void ScheduleUncloakTimer();
        void ScheduleDebounceTimer(int delayMs);
        void ScheduleSettingsSave();
        void FlushPendingSave();
        UINT GetCurrentDpi(HMONITOR hMon);
        static LRESULT CALLBACK SubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData);

        HWND m_hwnd{ nullptr };
        Microsoft::UI::Windowing::AppWindow m_appWindow{ nullptr };

        AlwaysActiveAcrylicBackdrop m_acrylicBackdrop;

        int m_displayedBrightness{ 45 };
        int m_pendingBrightness{ 45 };
        std::wstring m_pendingTargetMonitorId;
        bool m_hasPendingChange{ false };
        bool m_hasPendingSave{ false };
        bool m_isVisible{ false };
        int m_osdWidthDip{ 194 };
        int m_osdHeightDip{ 47 };

        int m_lastTheme{ -1 };
        int m_lastTransparency{ -1 };
        COLORREF m_lastAccentCol{ 0 };
        int m_lastX{ -999999 };
        int m_lastY{ -999999 };
        int m_lastW{ 0 };
        int m_lastH{ 0 };
        ULONGLONG m_hideAfterTick{ 0 };

        AnimState m_animState{ AnimState::None };
        LARGE_INTEGER m_animStartQpc{};
        double m_animDurationMs{ 180.0 };
        int m_animStartY{ 0 };
        int m_animEndY{ 0 };
        int m_currentY{ 0 };
        int m_slideOffset{ 63 };
        winrt::event_token m_renderingToken{};
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_hideTimer{ nullptr };
        winrt::event_token m_hideTimerToken{};
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_uncloakTimer{ nullptr };
        winrt::event_token m_uncloakTimerToken{};
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_debounceTimer{ nullptr };
        winrt::event_token m_debounceTimerToken{};
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_saveTimer{ nullptr };
        winrt::event_token m_saveTimerToken{};
    };
}

namespace winrt::ClickBrightness::factory_implementation
{
    struct OverlayWindow : OverlayWindowT<OverlayWindow, implementation::OverlayWindow>
    {
    };
}
