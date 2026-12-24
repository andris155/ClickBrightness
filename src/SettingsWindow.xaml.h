#pragma once

#include "SettingsWindow.g.h"
#include "SettingsWindow.xaml.g.h"
#include "UpdateManager.h"
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Windowing.h>

namespace winrt::ClickBrightness::implementation
{
    struct SettingsWindow : SettingsWindowT<SettingsWindow>
    {
        SettingsWindow();
        ~SettingsWindow();

        void ShowWindow();
        void ShowAboutPage();
        void HideWindow();
        void LoadSettingsToUI();
        void ApplyAndSave();
        void ScheduleSave(bool reRegisterHotkeys = false, bool syncTray = false, bool checkPowerRules = false, bool refreshTrayTheme = false, bool refreshSchedule = false);
        void FlushPendingSave();
        void ApplyTheme();
        void OnDisplayChanged();

        void StartCapture(int target); // 1 = Up, 2 = Down, 3 = Preset1, 4 = Preset2
        void StopCapture(bool saveKey);
        void UpdateCaptureHint(UINT mods);
        void HandleCapturedKey(UINT vkCode, UINT mods);
        void SetExiting(bool exiting) { m_isAppExiting = exiting; if (m_isAppExitingFlag) m_isAppExitingFlag->store(exiting); }
        bool IsClosing() const { return m_isClosing; }
        void SetClosing(bool closing) { m_isClosing = closing; }

    private:
        void InitializeControls();
        void SetupWindow();
        void SetupBackdrop();
        void AdjustNavigationViewMargin(bool force = false);
        void UpdateTitleBarButtons(bool isDark);
        void PopulateMonitorsInfo(bool preserveUnsavedConfig = false);
        void UpdateLocalizedStrings();
        void PopulateLanguageList();
        void PopulateMonitorsSelectionList(bool preserveUnsavedConfig = false);
        void UpdateMonitorsSelectionUI();
        void LoadMonitorConfigToUI();
        void SaveCurrentMonitorConfigFromUI();
        void OpenMonitorsSubpage(const std::wstring& subpageTag);
        void OpenTimingsSubpage(const std::wstring& subpageTag);
        void UpdateScheduleVisibility();
        void UpdateScheduleSunPreview();
        void UpdateScheduleTimeline();
        void RenderScheduleTimeline(bool isEnergy);
        void ApplyTimelineDrag(double x, double y, bool commit);
        winrt::fire_and_forget DetectScheduleLocationAsync();
        void SetBackButtonUsable(bool usable);
        void ExitSearchResults();
        void EnsureTimersInitialized();
        void UpdateScheduleTimelineTimer();
        UINT GetCurrentDpi();

        void EnsureTrayTabLoaded();
        void EnsureAboutTabLoaded();
        void StartUpdateCheck(bool userInitiated);
        void ShowUpdateAvailableUI(const UpdateManager::ReleaseInfo& release);
        void StartUpdateDownloadAndInstall();
        void OnUpdateDownloadFailed(const std::wstring& errorMessage);

        static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam);
        static LRESULT CALLBACK SubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData);

        HWND m_hwnd{ nullptr };
        Microsoft::UI::Windowing::AppWindow m_appWindow{ nullptr };
        Microsoft::UI::Windowing::OverlappedPresenter m_windowPresenter{ nullptr };
        Microsoft::UI::Windowing::OverlappedPresenterState m_currentWindowState{ Microsoft::UI::Windowing::OverlappedPresenterState::Restored };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_saveDebounceTimer{ nullptr };
        winrt::event_token m_saveDebounceTimerToken{};
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_scheduleTimelineTimer{ nullptr };
        winrt::event_token m_scheduleTimelineTimerToken{};
        HICON m_hIconBig{ nullptr };
        HICON m_hIconSmall{ nullptr };

        int m_captureTarget{ 0 }; // 0 = None, 1 = Up, 2 = Down, 3 = Preset1, 4 = Preset2, 5 = PresetToggle, 6 = TrayMainWheelKey
        UINT m_curUpKey{ 0x7D }; // VK_F14
        UINT m_curUpMods{ 0 };
        UINT m_curDownKey{ 0x7C }; // VK_F13
        UINT m_curDownMods{ 0 };
        UINT m_curPreset1Key{ 0x7E }; // VK_F15
        UINT m_curPreset1Mods{ 0 };
        UINT m_curPreset2Key{ 0x7F }; // VK_F16
        UINT m_curPreset2Mods{ 0 };
        UINT m_curPresetToggleKey{ 0x80 }; // VK_F17
        UINT m_curPresetToggleMods{ 0 };
        bool m_isUpdatingUI{ false };
        bool m_pendingSave{ false };
        bool m_pendingSaveHotkeys{ false };
        bool m_pendingSaveTray{ false };
        bool m_pendingSavePowerRules{ false };
        bool m_pendingSaveTrayTheme{ false };
        bool m_pendingSaveRefreshSchedule{ false };
        bool m_isAppExiting{ false };
        std::shared_ptr<std::atomic<bool>> m_isAppExitingFlag{ std::make_shared<std::atomic<bool>>(false) };
        bool m_isClosing{ false };
        bool m_trayTabLoaded{ false };
        bool m_aboutTabLoaded{ false };
        bool m_updateCheckInProgress{ false };
        bool m_updateDownloadInProgress{ false };
        uint64_t m_locationDetectGeneration{ 0 };
        bool m_hasAvailableUpdate{ false };
        UpdateManager::ReleaseInfo m_availableUpdate;
        std::vector<std::wstring> m_cachedMonitorIds;
        std::wstring m_selectedConfigMonitorId;
        std::wstring m_pendingMainMonitorId;
        std::wstring m_currentMonitorsSubpage;
        std::wstring m_scheduleLocationReturnSubpage;
        std::wstring m_scheduleLevelsReturnSubpage;
        std::wstring m_scheduleEnergyLevelsReturnSubpage;
        std::wstring m_currentTimingsSubpage;
        std::wstring m_lastNavTag{ L"General" };
        std::wstring m_lastSearchQuery;
        bool m_isShowingSearchResults{ false };

        struct ExtraScheduleSlotUI
        {
            winrt::Microsoft::UI::Xaml::Controls::StackPanel container{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock timeTitleText{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock timeDescText{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock brightTitleText{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock brightDescText{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TimePicker timePicker{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Slider slider{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::NumberBox numberBox{ nullptr };
        };
        std::vector<ExtraScheduleSlotUI> m_scheduleExtraSlotsUI;
        std::vector<ExtraScheduleSlotUI> m_scheduleEnergyExtraSlotsUI;
        bool m_isDraggingTimeline{ false };
        bool m_draggingTimelineIsEnergy{ false };
        int m_draggingTimelineKind{ -1 };
        int m_draggingTimelineSlot{ -1 };

        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_generalPanel{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_monitorsPanel{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_monitorsMainView{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_monitorsSubpageView{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_scheduleMenuView{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_scheduleTimeView{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_scheduleLevelsView{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_scheduleEnergyLevelsView{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_scheduleLocationView{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_scheduleBatteryView{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_scheduleEnergySaverView{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_timingsPanel{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_timingsMainView{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_timingsSubpageView{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_aboutPanel{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_searchResultsPanel{ nullptr };
    };
}

namespace winrt::ClickBrightness::factory_implementation
{
    struct SettingsWindow : SettingsWindowT<SettingsWindow, implementation::SettingsWindow>
    {
    };
}

void ShowSettingsWindow();
void CloseSettingsWindow();
void FlushSettingsPendingSave();
void StopSettingsReinitThread();
void OnSettingsThemeChanged();
void OnSettingsDisplayChanged();
