#pragma once

#include "OverlayWindow.g.h"
#include "OverlayWindow.xaml.g.h"
#include "MonitorManager.h"
#include <array>
#include <unordered_map>
#include <utility>
#include <vector>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>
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

        struct SunIconVisual
        {
            winrt::Microsoft::UI::Xaml::Controls::Grid root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Grid raysContainer{ nullptr };
            winrt::Microsoft::UI::Xaml::Media::RotateTransform raysRotation{ nullptr };
            winrt::Microsoft::UI::Xaml::Shapes::Ellipse core{ nullptr };
            std::array<winrt::Microsoft::UI::Xaml::Shapes::Rectangle, 8> rays{};
            std::array<winrt::Microsoft::UI::Xaml::Media::ScaleTransform, 8> rayScales{};
            std::array<winrt::Microsoft::UI::Xaml::Media::TranslateTransform, 8> rayTranslates{};
            double currentProgress{ 1.0 };
            double startProgress{ 1.0 };
            double targetProgress{ 1.0 };
            double animElapsedSec{ 0.0 };
            double animDurationSec{ 0.167 };
            bool isAnimating{ false };
            bool initialized{ false };
        };

        void SetupWindow();
        void SetupBackdrop();
        void DetachBackdrop();
        void InitSunIconVisual(SunIconVisual& visual, const winrt::Microsoft::UI::Xaml::Controls::Grid& host, double sizeDip, const winrt::Microsoft::UI::Xaml::Media::Brush& brush);
        void SetSunIconForeground(SunIconVisual& visual, const winrt::Microsoft::UI::Xaml::Media::Brush& brush);
        void SetSunIconBrightness(SunIconVisual& visual, int brightness, bool animate);
        void ApplySunIconVisual(SunIconVisual& visual);
        bool StepSunIconAnimation(SunIconVisual& visual, double dtSec);
        void UpdateSingleIndicatorBar(double progress);
        void EnsureRenderingHook();
        void ReleaseRenderingHookIfIdle();
        void OnRenderingTick();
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
        LARGE_INTEGER m_lastIconAnimQpc{};
        bool m_iconAnimating{ false };
        SunIconVisual m_singleSunIcon;
        std::vector<std::pair<std::wstring, SunIconVisual>> m_multiSunIcons;
        std::unordered_map<std::wstring, int> m_lastMonitorBrightness;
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
