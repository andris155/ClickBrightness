#include "pch.h"
#include "App.xaml.h"
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.Windows.System.Power.h>
#include <chrono>
#if __has_include("App.g.cpp")
#include "App.g.cpp"
#endif

#if __has_include("module.g.cpp")
#include "module.g.cpp"
#endif

#if __has_include("XamlMetaDataProvider.g.cpp")
#include "XamlMetaDataProvider.g.cpp"
#endif

#include "XamlTypeInfo.Impl.g.cpp"
#include "XamlTypeInfo.g.cpp"

#include "Settings.h"
#include "LocalizationManager.h"
#include "MonitorManager.h"
#include "TrayIcon.h"
#include "FlyoutWindow.h"
#include "OverlayWindow.h"
#include "SettingsWindow.xaml.h"
#include "HotkeyManager.h"
#include "ScheduleManager.h"
#include "ThemeHelper.h"
#include "UpdateManager.h"
#include "CliParser.h"
#include "resource.h"

#include <strsafe.h>
#include <roerrorapi.h>
#include <dbt.h>
#include <wtsapi32.h>

static winrt::Windows::UI::ViewManagement::UISettings s_uiSettings{ nullptr };
static winrt::event_token s_uiColorChangedToken{};
static bool s_uiColorChangedSubscribed = false;
static winrt::event_token s_displayStatusToken{};
static winrt::event_token s_suspendStatusToken{};
static winrt::event_token s_powerSupplyStatusToken{};
static bool s_powerManagerSubscribed = false;
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_gpuResetTimer{ nullptr };
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_monitorRetryTimer{ nullptr };
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_wakeResyncTimer{ nullptr };
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_powerStatusResyncTimer{ nullptr };
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_powerRuleDelayTimer{ nullptr };
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_powerStatePollTimer{ nullptr };
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_presetToggleReleaseTimer{ nullptr };
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_autoUpdateTimer{ nullptr };
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_wmiSyncDebounceTimer{ nullptr };
static int s_pendingWmiSyncBrightness = -1;
#include <thread>
#include <atomic>

#pragma comment(lib, "wtsapi32.lib")

static const wchar_t* MAIN_WND_CLASS = L"ClickBrightness_MessageWndClass";
static HWND g_hMainWnd = NULL;
static std::atomic<HWND> g_hMainWndAtomic{ NULL };
static UINT g_uTaskbarRestartMsg = 0;
static int g_monitorRetryCount = 0;
static HANDLE s_hEvents[4] = { NULL, NULL, NULL, NULL };
static std::atomic<bool> s_ipcRunning{ false };
static std::thread s_ipcThread;
struct ToggleKeyState {
    bool held = false;
    UINT vk = 0;
    ULONGLONG lastTick = 0;
};
static std::map<WPARAM, ToggleKeyState> s_toggleStates;
static uint64_t s_lastHotkeyGeneration = 0;
static winrt::Microsoft::UI::Xaml::Window s_simWin{ nullptr };
static winrt::Microsoft::UI::Xaml::Controls::TextBlock s_simText{ nullptr };
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_simTimer{ nullptr };
static std::vector<std::wstring> s_recentSimMsgs;

static void StopIpcAndCloseHandles()
{
    s_ipcRunning = false;
    for (int i = 0; i < 4; ++i)
    {
        if (s_hEvents[i])
        {
            SetEvent(s_hEvents[i]);
        }
    }
    if (s_ipcThread.joinable())
    {
        s_ipcThread.join();
    }
    for (int i = 0; i < 4; ++i)
    {
        if (s_hEvents[i])
        {
            CloseHandle(s_hEvents[i]);
            s_hEvents[i] = NULL;
        }
    }
}

static void DestroySimToast()
{
    if (s_simTimer)
    {
        try { s_simTimer.Stop(); } catch (...) {}
        s_simTimer = nullptr;
    }
    if (s_simWin)
    {
        try { s_simWin.Close(); } catch (...) {}
        s_simWin = nullptr;
    }
    s_simText = nullptr;
    s_recentSimMsgs.clear();
}

static bool s_pendingFullGpuReset = false;
static bool s_pendingPowerResume = false;
static std::atomic<bool> s_shuttingDown{ false };
static std::atomic<bool> s_gpuResetInFlight{ false };
static std::atomic<bool> s_pendingGpuResetRerun{ false };
static std::atomic<bool> s_pendingGpuResetFullFlag{ false };
static std::atomic<bool> s_pendingGpuResetResumeFlag{ false };
static std::thread s_gpuResetThread;
static std::atomic<bool> s_monitorRetryInFlight{ false };
static std::thread s_monitorRetryThread;
static std::atomic<bool> s_wakeResyncInFlight{ false };
static std::thread s_wakeResyncThread;
static std::atomic<bool> s_powerResyncInFlight{ false };
static std::thread s_powerResyncThread;
static int s_wakeResyncCount = 0;
static int s_powerStatusResyncCount = 0;

static void StopBackgroundResyncThreads()
{
    s_shuttingDown.store(true, std::memory_order_release);
    if (s_gpuResetThread.joinable())
    {
        s_gpuResetThread.join();
    }
    if (s_monitorRetryThread.joinable())
    {
        s_monitorRetryThread.join();
    }
    if (s_wakeResyncThread.joinable())
    {
        s_wakeResyncThread.join();
    }
    if (s_powerResyncThread.joinable())
    {
        s_powerResyncThread.join();
    }
    StopSettingsReinitThread();
}

static void StopTimer(winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer& timer)
{
    if (timer)
    {
        try { timer.Stop(); } catch (...) {}
    }
}

static void DestroyTimer(winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer& timer)
{
    if (timer)
    {
        try { timer.Stop(); } catch (...) {}
        timer = nullptr;
    }
}

static void StartGpuResetTimer(int ms);
static void StartMonitorRetryTimer();
static void StartWakeResyncTimer();
static void StartPowerStatusResyncTimer(int ms);
static void StartPowerRuleDelayTimer();
static void StartPresetToggleReleaseTimer();

static int ResolvePresetToggleTarget(const std::wstring& targetMonId, const MonitorControlConfig& effCfg)
{
    int minB = 0, maxB = 100;
    g_MonitorManager.GetTargetBounds(targetMonId, minB, maxB);
    int curB = g_MonitorManager.GetTargetControlBrightness(targetMonId);
    int p1 = (std::clamp)(effCfg.hotkeyPresetToggle1Brightness, minB, maxB);
    int p2 = (std::clamp)(effCfg.hotkeyPresetToggle2Brightness, minB, maxB);
    return (curB == p1) ? p2 : ((curB == p2) ? p1 : (abs(curB - p1) < abs(curB - p2) ? p2 : p1));
}

static void UnsubscribePowerManager()
{
    if (s_powerManagerSubscribed)
    {
        try
        {
            using namespace winrt::Microsoft::Windows::System::Power;
            PowerManager::DisplayStatusChanged(s_displayStatusToken);
            PowerManager::SystemSuspendStatusChanged(s_suspendStatusToken);
            PowerManager::PowerSupplyStatusChanged(s_powerSupplyStatusToken);
        }
        catch (...) {}
        s_displayStatusToken = {};
        s_suspendStatusToken = {};
        s_powerSupplyStatusToken = {};
        s_powerManagerSubscribed = false;
    }
}

static void ApplyWmiSyncWrite(int brightness)
{
    g_MonitorManager.SetMonitorBrightnessTarget(L"__SYNC__", brightness, true);
    ScheduleManager::OnMonitorsReady();
    int curB = g_MonitorManager.GetTargetControlBrightness(L"__SYNC__");
    g_TrayIcon.UpdateBrightness(curB);
    g_TrayIcon.SyncExtraTrayIcons();
    g_FlyoutWindow.SetBrightness(curB, false);
}

static void CancelPendingWmiSyncWrite()
{
    s_pendingWmiSyncBrightness = -1;
    StopTimer(s_wmiSyncDebounceTimer);
}

static void ScheduleWmiSyncWrite(int brightness)
{
    s_pendingWmiSyncBrightness = (std::clamp)(brightness, 0, 100);
    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq)
    {
        int b = s_pendingWmiSyncBrightness;
        s_pendingWmiSyncBrightness = -1;
        ApplyWmiSyncWrite(b);
        return;
    }
    if (!s_wmiSyncDebounceTimer)
    {
        s_wmiSyncDebounceTimer = dq.CreateTimer();
        s_wmiSyncDebounceTimer.IsRepeating(false);
        s_wmiSyncDebounceTimer.Interval(std::chrono::milliseconds(250));
        s_wmiSyncDebounceTimer.Tick([](auto&&, auto&&)
        {
            int b = s_pendingWmiSyncBrightness;
            s_pendingWmiSyncBrightness = -1;
            if (b < 0 || !g_hMainWnd) return;
            if (!g_MonitorManager.IsDisplayPoweredOn() || g_MonitorManager.IsDisplayDimmed()) return;
            if (g_OverlayWindow.HasPendingChange() || g_FlyoutWindow.IsInteracting()) return;
            ApplyWmiSyncWrite(b);
        });
    }
    if (!s_wmiSyncDebounceTimer.IsRunning())
    {
        s_wmiSyncDebounceTimer.Start();
    }
}

static void HandleDisplayStatusChange()
{
    if (!g_hMainWnd) return;
    using namespace winrt::Microsoft::Windows::System::Power;
    auto status = PowerManager::DisplayStatus();
    if (status == DisplayStatus::Off)
    {
        CancelPendingWmiSyncWrite();
        StopTimer(s_wakeResyncTimer);
        g_MonitorManager.OnDisplayPowerOff();
        SyncPowerStatePollTimer();
    }
    else if (status == DisplayStatus::Dimmed)
    {
        CancelPendingWmiSyncWrite();
        g_MonitorManager.OnDisplayDimmed();
    }
    else
    {
        bool wasOff = !g_MonitorManager.IsDisplayPoweredOn();
        g_MonitorManager.OnDisplayPowerOn();
        SyncPowerStatePollTimer();
        ScheduleManager::CheckPowerRules();
        ScheduleManager::Tick();
        if (wasOff)
        {
            s_wakeResyncCount = 0;
            StartWakeResyncTimer();
        }
    }
}

static void HandleSuspendStatusChange()
{
    if (!g_hMainWnd) return;
    using namespace winrt::Microsoft::Windows::System::Power;
    auto status = PowerManager::SystemSuspendStatus();
    if (status == SystemSuspendStatus::Entering)
    {
        s_pendingPowerResume = false;
        CancelPendingWmiSyncWrite();
        StopTimer(s_wakeResyncTimer);
        g_MonitorManager.OnPowerSuspend();
        SyncPowerStatePollTimer();
    }
    else if (status == SystemSuspendStatus::AutoResume || status == SystemSuspendStatus::ManualResume)
    {
        s_pendingPowerResume = true;
        g_MonitorManager.OnPowerResume();
        SyncPowerStatePollTimer();
        int b = g_MonitorManager.GetTargetControlBrightness(L"__SYNC__");
        g_TrayIcon.UpdateBrightness(b);
        StartGpuResetTimer(500);
    }
}

static void OnGpuResetCooldownTick()
{
    if (!g_hMainWnd || s_shuttingDown.load(std::memory_order_acquire)) return;
    bool fullGpuReset = s_pendingFullGpuReset;
    bool pendingPowerResume = s_pendingPowerResume;
    s_pendingFullGpuReset = false;
    s_pendingPowerResume = false;

    bool expected = false;
    if (!s_gpuResetInFlight.compare_exchange_strong(expected, true))
    {
        if (fullGpuReset) s_pendingGpuResetFullFlag.store(true, std::memory_order_release);
        if (pendingPowerResume) s_pendingGpuResetResumeFlag.store(true, std::memory_order_release);
        s_pendingGpuResetRerun.store(true, std::memory_order_release);
        return;
    }

    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq)
    {
        s_gpuResetInFlight.store(false, std::memory_order_release);
        return;
    }

    if (s_gpuResetThread.joinable())
    {
        s_gpuResetThread.join();
    }

    // Re-initialize physical monitors off the UI thread so slow DDC/CI or WMI probes never stall the UI
    s_gpuResetThread = std::thread([dq, fullGpuReset, pendingPowerResume]()
    {
        g_MonitorManager.Reinitialize();
        if (!s_shuttingDown.load(std::memory_order_acquire))
        {
            g_MonitorManager.UpdateFnSyncListener();
        }

        if (!s_shuttingDown.load(std::memory_order_acquire))
        {
            bool enqueued = dq.TryEnqueue([fullGpuReset, pendingPowerResume]()
            {
                if (!g_hMainWnd || s_shuttingDown.load(std::memory_order_acquire))
                {
                    s_gpuResetInFlight.store(false, std::memory_order_release);
                    return;
                }

                SyncPowerStatePollTimer();
                if (!g_MonitorManager.IsRemoteSession())
                {
                    g_HotkeyManager.RegisterAll(g_hMainWnd);
                }

                // Recreate tray graphics (DPI/theme), and only tear down XAML backdrops on actual GPU/session resets
                g_TrayIcon.ResetGraphicsResources();
                if (fullGpuReset)
                {
                    g_FlyoutWindow.ResetGraphicsResources();
                    g_OverlayWindow.ResetGraphicsResources();
                }

                // Gracefully refresh Settings window if open (do not destroy/recreate)
                OnSettingsDisplayChanged();

                int b = g_MonitorManager.GetTargetControlBrightness(L"__SYNC__");
                g_TrayIcon.UpdateBrightness(b);
                g_TrayIcon.SyncExtraTrayIcons(true);
                g_FlyoutWindow.RefreshOnDisplayChange();
                g_OverlayWindow.RefreshOnDisplayChange();
                if (pendingPowerResume)
                {
                    ScheduleManager::OnPowerResume();
                }
                else
                {
                    ScheduleManager::CheckPowerRules(false, false);
                    ScheduleManager::Tick();
                }

                // If driver is still settling or a newly plugged monitor isn't ready yet, start retry loop
                if (!g_MonitorManager.IsDriverAvailable() || g_MonitorManager.HasUnresponsiveMonitor())
                {
                    g_monitorRetryCount = 0;
                    StartMonitorRetryTimer();
                }

                // Clear in-flight on the UI thread before checking rerun so back-to-back display events are never lost
                s_gpuResetInFlight.store(false, std::memory_order_release);

                // If another display/GPU reset arrived while we were reinitializing, schedule a follow-up pass
                if (s_pendingGpuResetRerun.exchange(false, std::memory_order_acq_rel))
                {
                    if (s_pendingGpuResetFullFlag.exchange(false, std::memory_order_acq_rel))
                        s_pendingFullGpuReset = true;
                    if (s_pendingGpuResetResumeFlag.exchange(false, std::memory_order_acq_rel))
                        s_pendingPowerResume = true;
                    StartGpuResetTimer(150);
                }
            });
            if (!enqueued)
            {
                s_gpuResetInFlight.store(false, std::memory_order_release);
            }
        }
        else
        {
            s_gpuResetInFlight.store(false, std::memory_order_release);
        }
    });
}

static void OnMonitorRetryTick()
{
    if (!g_hMainWnd || s_shuttingDown.load(std::memory_order_acquire)) return;

    bool expected = false;
    if (!s_monitorRetryInFlight.compare_exchange_strong(expected, true))
    {
        return;
    }

    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq)
    {
        s_monitorRetryInFlight.store(false, std::memory_order_release);
        return;
    }

    g_monitorRetryCount++;
    int retryCount = g_monitorRetryCount;
    bool wasDriverDown = !g_MonitorManager.IsDriverAvailable();

    if (s_monitorRetryThread.joinable())
    {
        s_monitorRetryThread.join();
    }

    s_monitorRetryThread = std::thread([dq, retryCount, wasDriverDown]()
    {
        bool reinitOk = g_MonitorManager.Reinitialize();
        if (!s_shuttingDown.load(std::memory_order_acquire))
        {
            g_MonitorManager.UpdateFnSyncListener();
        }
        bool allReady = (reinitOk && !g_MonitorManager.HasUnresponsiveMonitor());

        if (!s_shuttingDown.load(std::memory_order_acquire))
        {
            bool enqueued = dq.TryEnqueue([reinitOk, allReady, retryCount, wasDriverDown]()
            {
                auto resetInFlight = []() { s_monitorRetryInFlight.store(false, std::memory_order_release); };
                if (!g_hMainWnd || s_shuttingDown.load(std::memory_order_acquire))
                {
                    resetInFlight();
                    return;
                }
                if (allReady || retryCount >= 8)
                {
                    StopTimer(s_monitorRetryTimer);
                    g_monitorRetryCount = 0;
                    if (!g_MonitorManager.IsRemoteSession())
                    {
                        g_HotkeyManager.RegisterAll(g_hMainWnd);
                    }
                    if (reinitOk && wasDriverDown)
                    {
                        // GPU driver just finished coming back online: recreate WinUI 3 / DComp surfaces
                        g_TrayIcon.ResetGraphicsResources();
                        g_FlyoutWindow.ResetGraphicsResources();
                        g_OverlayWindow.ResetGraphicsResources();
                    }
                    g_TrayIcon.SyncExtraTrayIcons(true);
                    g_FlyoutWindow.RefreshOnDisplayChange();
                    g_OverlayWindow.RefreshOnDisplayChange();
                    int b = g_MonitorManager.GetTargetControlBrightness(L"__SYNC__");
                    g_TrayIcon.UpdateBrightness(b);
                    OnSettingsDisplayChanged();
                }
                else if (reinitOk)
                {
                    // Partial recovery: update UI while continuing to poll for slow secondary monitors
                    g_TrayIcon.SyncExtraTrayIcons(true);
                    g_FlyoutWindow.RefreshOnDisplayChange();
                    OnSettingsDisplayChanged();
                }
                resetInFlight();
            });
            if (!enqueued)
            {
                s_monitorRetryInFlight.store(false, std::memory_order_release);
            }
        }
        else
        {
            s_monitorRetryInFlight.store(false, std::memory_order_release);
        }
    });
}

static void OnWakeResyncTick()
{
    if (!g_hMainWnd || s_shuttingDown.load(std::memory_order_acquire)) return;
    s_wakeResyncCount++;
    if (s_wakeResyncCount >= 2 || !g_MonitorManager.IsDisplayPoweredOn())
    {
        StopTimer(s_wakeResyncTimer);
    }
    if (g_OverlayWindow.HasPendingChange() || g_FlyoutWindow.IsInteracting())
    {
        return;
    }
    if (!g_MonitorManager.IsDisplayPoweredOn())
    {
        return;
    }

    bool expected = false;
    if (!s_wakeResyncInFlight.compare_exchange_strong(expected, true))
    {
        return;
    }

    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq)
    {
        s_wakeResyncInFlight.store(false, std::memory_order_release);
        return;
    }

    if (s_wakeResyncThread.joinable())
    {
        s_wakeResyncThread.join();
    }

    s_wakeResyncThread = std::thread([dq]()
    {
        g_MonitorManager.Reinitialize();
        if (!s_shuttingDown.load(std::memory_order_acquire))
        {
            g_MonitorManager.UpdateFnSyncListener();
        }

        if (!s_shuttingDown.load(std::memory_order_acquire))
        {
            bool enqueued = dq.TryEnqueue([]()
            {
                auto resetInFlight = []() { s_wakeResyncInFlight.store(false, std::memory_order_release); };
                if (!g_hMainWnd || s_shuttingDown.load(std::memory_order_acquire) ||
                    !g_MonitorManager.IsDisplayPoweredOn())
                {
                    resetInFlight();
                    return;
                }
                if (g_OverlayWindow.HasPendingChange() || g_FlyoutWindow.IsInteracting())
                {
                    resetInFlight();
                    return;
                }
                g_MonitorManager.RefreshExternalPowerStatesAsync();
                int b = g_MonitorManager.GetTargetControlBrightness(L"__SYNC__");
                g_TrayIcon.UpdateBrightness(b);
                g_TrayIcon.SyncExtraTrayIcons(true);
                g_FlyoutWindow.RefreshOnDisplayChange();
                ScheduleManager::CheckPowerRules(false, false);
                ScheduleManager::Tick();
                resetInFlight();
            });
            if (!enqueued)
            {
                s_wakeResyncInFlight.store(false, std::memory_order_release);
            }
        }
        else
        {
            s_wakeResyncInFlight.store(false, std::memory_order_release);
        }
    });
}

static void OnPowerStatusResyncTick()
{
    if (!g_hMainWnd) return;
    s_powerStatusResyncCount++;
    if (s_powerStatusResyncCount == 1)
    {
        StartPowerStatusResyncTimer(3000);
    }
    else
    {
        StopTimer(s_powerStatusResyncTimer);
    }
    if (g_OverlayWindow.HasPendingChange() || g_FlyoutWindow.IsInteracting())
    {
        return;
    }
    if (!g_MonitorManager.IsDisplayPoweredOn() || g_MonitorManager.IsRemoteSession() ||
        s_shuttingDown.load(std::memory_order_acquire))
    {
        return;
    }

    const auto preMainCfg = g_Settings.GetEffectiveMonitorConfig(g_MonitorManager.GetEffectiveMainMonitorId());
    if (preMainCfg.scheduleBatteryEnabled || preMainCfg.scheduleEnergySaverEnabled)
    {
        StopTimer(s_powerStatusResyncTimer);
        return;
    }

    int prevSyncB = g_MonitorManager.GetTargetControlBrightness(L"__SYNC__");

    bool expected = false;
    if (!s_powerResyncInFlight.compare_exchange_strong(expected, true))
    {
        return;
    }

    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq)
    {
        s_powerResyncInFlight.store(false);
        return;
    }

    if (s_powerResyncThread.joinable())
    {
        s_powerResyncThread.join();
    }

    s_powerResyncThread = std::thread([dq, prevSyncB]()
    {
        g_MonitorManager.Reinitialize();
        if (!s_shuttingDown.load(std::memory_order_acquire))
        {
            g_MonitorManager.UpdateFnSyncListener();
        }

        if (!s_shuttingDown.load(std::memory_order_acquire))
        {
            bool enqueued = dq.TryEnqueue([prevSyncB]()
            {
                auto resetInFlight = []() { s_powerResyncInFlight.store(false, std::memory_order_release); };
                if (!g_hMainWnd || s_shuttingDown.load(std::memory_order_acquire) ||
                    !g_MonitorManager.IsDisplayPoweredOn() || g_MonitorManager.IsRemoteSession())
                {
                    resetInFlight();
                    return;
                }
                if (g_OverlayWindow.HasPendingChange() || g_FlyoutWindow.IsInteracting())
                {
                    resetInFlight();
                    return;
                }
                const auto mainCfg = g_Settings.GetEffectiveMonitorConfig(g_MonitorManager.GetEffectiveMainMonitorId());
                if (mainCfg.scheduleBatteryEnabled || mainCfg.scheduleEnergySaverEnabled)
                {
                    resetInFlight();
                    return;
                }
                int syncB = g_MonitorManager.GetTargetControlBrightness(L"__SYNC__");
                if (syncB != prevSyncB && g_MonitorManager.IsMainDisplayInternal())
                {
                    g_MonitorManager.SetMonitorBrightnessTarget(L"__SYNC__", syncB, true, false);
                }
                g_TrayIcon.UpdateBrightness(syncB);
                g_TrayIcon.SyncExtraTrayIcons(true);
                g_FlyoutWindow.SetBrightness(syncB, false);
                resetInFlight();
            });
            if (!enqueued)
            {
                s_powerResyncInFlight.store(false, std::memory_order_release);
            }
        }
        else
        {
            s_powerResyncInFlight.store(false, std::memory_order_release);
        }
    });
}

static void StartGpuResetTimer(int ms)
{
    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq) return;
    if (!s_gpuResetTimer)
    {
        s_gpuResetTimer = dq.CreateTimer();
        s_gpuResetTimer.IsRepeating(false);
        s_gpuResetTimer.Tick([](auto&&, auto&&) { OnGpuResetCooldownTick(); });
    }
    s_gpuResetTimer.Stop();
    s_gpuResetTimer.Interval(std::chrono::milliseconds(ms));
    s_gpuResetTimer.Start();
}

static void StartMonitorRetryTimer()
{
    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq) return;
    if (!s_monitorRetryTimer)
    {
        s_monitorRetryTimer = dq.CreateTimer();
        s_monitorRetryTimer.IsRepeating(true);
        s_monitorRetryTimer.Interval(std::chrono::milliseconds(1500));
        s_monitorRetryTimer.Tick([](auto&&, auto&&) { OnMonitorRetryTick(); });
    }
    s_monitorRetryTimer.Stop();
    s_monitorRetryTimer.Start();
}

static void StartWakeResyncTimer()
{
    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq) return;
    if (!s_wakeResyncTimer)
    {
        s_wakeResyncTimer = dq.CreateTimer();
        s_wakeResyncTimer.IsRepeating(true);
        s_wakeResyncTimer.Interval(std::chrono::milliseconds(5000));
        s_wakeResyncTimer.Tick([](auto&&, auto&&) { OnWakeResyncTick(); });
    }
    s_wakeResyncTimer.Stop();
    s_wakeResyncTimer.Start();
}

static void StartPowerStatusResyncTimer(int ms)
{
    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq) return;
    if (!s_powerStatusResyncTimer)
    {
        s_powerStatusResyncTimer = dq.CreateTimer();
        s_powerStatusResyncTimer.IsRepeating(false);
        s_powerStatusResyncTimer.Tick([](auto&&, auto&&) { OnPowerStatusResyncTick(); });
    }
    s_powerStatusResyncTimer.Stop();
    s_powerStatusResyncTimer.Interval(std::chrono::milliseconds(ms));
    s_powerStatusResyncTimer.Start();
}

static void StartPowerRuleDelayTimer()
{
    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq) return;
    if (!s_powerRuleDelayTimer)
    {
        s_powerRuleDelayTimer = dq.CreateTimer();
        s_powerRuleDelayTimer.IsRepeating(false);
        s_powerRuleDelayTimer.Interval(std::chrono::milliseconds(400));
        s_powerRuleDelayTimer.Tick([](auto&&, auto&&) { if (g_hMainWnd) ScheduleManager::CheckPowerRules(); });
    }
    s_powerRuleDelayTimer.Stop();
    s_powerRuleDelayTimer.Start();
}

void SyncPowerStatePollTimer()
{
    bool shouldPoll = g_hMainWnd &&
                      (g_Settings.disableTurnedOffControl || g_MonitorManager.HasUnresponsiveMonitor()) &&
                      g_MonitorManager.IsDisplayPoweredOn();
    if (!shouldPoll)
    {
        StopTimer(s_powerStatePollTimer);
        return;
    }

    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq) return;
    if (!s_powerStatePollTimer)
    {
        s_powerStatePollTimer = dq.CreateTimer();
        s_powerStatePollTimer.IsRepeating(true);
        s_powerStatePollTimer.Interval(std::chrono::milliseconds(5000));
        s_powerStatePollTimer.Tick([](auto&&, auto&&)
        {
            if (g_hMainWnd && (g_Settings.disableTurnedOffControl || g_MonitorManager.HasUnresponsiveMonitor()) && g_MonitorManager.IsDisplayPoweredOn())
            {
                g_MonitorManager.RefreshExternalPowerStatesAsync();
            }
            else
            {
                StopTimer(s_powerStatePollTimer);
            }
        });
    }
    if (!s_powerStatePollTimer.IsRunning())
    {
        s_powerStatePollTimer.Start();
    }
}

static void StartPresetToggleReleaseTimer()
{
    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (!dq) return;
    if (!s_presetToggleReleaseTimer)
    {
        s_presetToggleReleaseTimer = dq.CreateTimer();
        s_presetToggleReleaseTimer.IsRepeating(true);
        s_presetToggleReleaseTimer.Interval(std::chrono::milliseconds(50));
        s_presetToggleReleaseTimer.Tick([](auto&&, auto&&)
        {
            bool anyHeld = false;
            for (auto& kv : s_toggleStates)
            {
                if (!kv.second.held) continue;
                UINT vk = kv.second.vk;
                if (vk == 0 || (GetAsyncKeyState(vk) & 0x8000) == 0)
                {
                    kv.second.held = false;
                    kv.second.vk = 0;
                }
                else
                {
                    anyHeld = true;
                }
            }
            if (!anyHeld)
            {
                StopTimer(s_presetToggleReleaseTimer);
            }
        });
    }
    s_presetToggleReleaseTimer.Stop();
    s_presetToggleReleaseTimer.Start();
}

static void ApplyCliBrightnessTargets(const CliCommand& cmd, const std::vector<std::wstring>& targets)
{
    if (targets.empty()) return;
    const bool batchOsd = (targets.size() > 1 && cmd.showOsd);
    const bool itemShowOsd = batchOsd ? false : cmd.showOsd;
    std::vector<std::pair<std::wstring, int>> osdTargets;
    if (batchOsd) osdTargets.reserve(targets.size());

    if (cmd.action == CliAction::Toggle)
    {
        g_OverlayWindow.ApplyPendingBrightness();
        g_FlyoutWindow.ApplyPendingBrightness();
    }

    const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
    for (const auto& tgt : targets)
    {
        const auto& effCfg = g_Settings.GetEffectiveMonitorConfig(tgt.empty() ? effMainId : tgt);
        switch (cmd.action)
        {
        case CliAction::SetBrightness:
            if (cmd.value >= 0 && cmd.value <= 100)
            {
                g_OverlayWindow.TriggerBrightnessSetForTarget(tgt, cmd.value, itemShowOsd);
                if (batchOsd)
                {
                    int minB = 0, maxB = 100;
                    g_MonitorManager.GetTargetBounds(tgt, minB, maxB);
                    osdTargets.emplace_back(tgt, (std::clamp)(cmd.value, minB, maxB));
                }
            }
            break;
        case CliAction::StepUp:
        case CliAction::StepDown:
        {
            int step = (cmd.value >= 0) ? cmd.value : effCfg.hotkeyStep;
            int delta = (cmd.action == CliAction::StepUp) ? +step : -step;
            int predicted = 0;
            if (batchOsd)
            {
                g_FlyoutWindow.ApplyPendingBrightness();
                g_OverlayWindow.ApplyPendingBrightness();
                int minB = 0, maxB = 100;
                g_MonitorManager.GetTargetBounds(tgt, minB, maxB);
                int cur = g_MonitorManager.GetTargetControlBrightness(tgt);
                predicted = (std::clamp)(cur + delta, minB, maxB);
            }
            g_OverlayWindow.TriggerBrightnessDeltaForTarget(tgt, delta, itemShowOsd);
            if (batchOsd)
            {
                osdTargets.emplace_back(tgt, predicted);
            }
            break;
        }
        case CliAction::Preset1:
        case CliAction::Preset2:
        {
            int target = (cmd.action == CliAction::Preset1) ? effCfg.hotkeyPreset1Brightness : effCfg.hotkeyPreset2Brightness;
            g_OverlayWindow.TriggerBrightnessSetForTarget(tgt, target, itemShowOsd);
            if (batchOsd)
            {
                int minB = 0, maxB = 100;
                g_MonitorManager.GetTargetBounds(tgt, minB, maxB);
                osdTargets.emplace_back(tgt, (std::clamp)(target, minB, maxB));
            }
            break;
        }
        case CliAction::Toggle:
        {
            int target = ResolvePresetToggleTarget(tgt, effCfg);
            g_OverlayWindow.TriggerBrightnessSetForTarget(tgt, target, itemShowOsd);
            if (batchOsd)
            {
                osdTargets.emplace_back(tgt, target);
            }
            break;
        }
        default:
            break;
        }
    }

    if (batchOsd && !osdTargets.empty())
    {
        g_OverlayWindow.ShowBatchOsd(osdTargets);
    }
}

static LRESULT CALLBACK MainWndProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    try
    {
        if (uMsg == g_uTaskbarRestartMsg && g_uTaskbarRestartMsg != 0)
        {
            int b = g_MonitorManager.GetTargetControlBrightness(L"__SYNC__");
            g_TrayIcon.Destroy();
            g_TrayIcon.Create(hwnd, WM_APP_TRAYMSG, 1);
            g_TrayIcon.UpdateBrightness(b);
            g_TrayIcon.SyncExtraTrayIcons(true);
            return 0;
        }

    switch (uMsg)
    {
    case WM_COPYDATA:
    {
        PCOPYDATASTRUCT pcds = (PCOPYDATASTRUCT)lParam;
        if (pcds && pcds->lpData && pcds->dwData == 0xCB01 && pcds->cbData >= sizeof(wchar_t))
        {
            size_t wcharCount = pcds->cbData / sizeof(wchar_t);
            std::wstring cmdStr(static_cast<const wchar_t*>(pcds->lpData), wcharCount);
            while (!cmdStr.empty() && cmdStr.back() == L'\0') cmdStr.pop_back();
            CliCommand cmd = ParseCommandLine(cmdStr);

            auto getCliTargets = [&]() -> std::vector<std::wstring>
            {
                std::vector<std::wstring> targets;
                if (cmd.allMonitors)
                {
                    const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
                    targets.push_back(L""); // Main/Sync group
                    for (const auto& mon : g_MonitorManager.GetMonitors())
                    {
                        if (!effMainId.empty() && _wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0)
                            continue;
                        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
                        if (cfg && cfg->enabled && cfg->controlMode == 1)
                        {
                            targets.push_back(mon.id);
                        }
                    }
                }
                else if (!cmd.monitorSelector.empty())
                {
                    std::wstring resolvedId;
                    if (ResolveCliMonitorTarget(g_MonitorManager, cmd.monitorSelector, resolvedId))
                    {
                        targets.push_back(resolvedId);
                    }
                }
                else
                {
                    targets.push_back(L"");
                }
                return targets;
            };

            switch (cmd.action)
            {
            case CliAction::GetBrightness:
            {
                int b = 0;
                if (!cmd.monitorSelector.empty())
                {
                    std::wstring resolvedId;
                    if (!ResolveCliMonitorTarget(g_MonitorManager, cmd.monitorSelector, resolvedId))
                    {
                        return 0;
                    }
                    b = g_MonitorManager.GetTargetControlBrightness(resolvedId);
                    if (resolvedId.empty())
                    {
                        b = (std::clamp)(g_MonitorManager.GetEffectiveSyncedBrightness(g_MonitorManager.GetEffectiveMainMonitorId(), b), 0, 100);
                    }
                    else
                    {
                        b = (std::clamp)(b, 0, 100);
                    }
                }
                else if (g_OverlayWindow.HasPendingChange() || g_FlyoutWindow.IsInteracting())
                {
                    b = (std::clamp)(g_MonitorManager.GetCachedBrightness(), 0, 100);
                }
                else
                {
                    b = (std::clamp)(g_MonitorManager.GetCurrentBrightness(), 0, 100);
                }
                return (LRESULT)(b + 1); // +1 offset so 0% brightness returns non-zero
            }
            case CliAction::SetBrightness:
            case CliAction::StepUp:
            case CliAction::StepDown:
            case CliAction::Preset1:
            case CliAction::Preset2:
            case CliAction::Toggle:
            {
                if (g_MonitorManager.IsRemoteSession()) return 0;
                ApplyCliBrightnessTargets(cmd, getCliTargets());
                return 1;
            }
            case CliAction::ShowFlyout:
            {
                POINT pt;
                GetCursorPos(&pt);
                std::wstring resolvedId;
                if (!cmd.monitorSelector.empty())
                {
                    ResolveCliMonitorTarget(g_MonitorManager, cmd.monitorSelector, resolvedId);
                }
                g_FlyoutWindow.Show(&pt, resolvedId);
                return 1;
            }
            case CliAction::ShowSettings:
            {
                ShowSettingsWindow();
                return 1;
            }
            case CliAction::SimAc:
            {
                ScheduleManager::OnAcDcBroadcast(false, cmd.showOsd, true);
                return 1;
            }
            case CliAction::SimDc:
            {
                ScheduleManager::OnAcDcBroadcast(true, cmd.showOsd, true);
                return 1;
            }
            case CliAction::SimHdr:
            {
                g_Settings.cliSimulateHdr = true;
                g_MonitorManager.Reinitialize();
                return 1;
            }
            case CliAction::SimSdr:
            {
                g_Settings.cliSimulateHdr = false;
                g_MonitorManager.Reinitialize();
                return 1;
            }
            case CliAction::Exit:
            {
                PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(IDM_TRAY_EXIT, 0), 0);
                return 1;
            }
            default:
            {
                ShowSettingsWindow();
                return 1;
            }
            }
        }
        return 0;
    }

    case WM_APP_BRIGHTNESS_UPDATED:
    {
        SyncPowerStatePollTimer();
        static bool s_initialHotkeysRegistered = false;
        if (!s_initialHotkeysRegistered && g_MonitorManager.IsDriverAvailable() && !g_MonitorManager.IsRemoteSession())
        {
            s_initialHotkeysRegistered = true;
            g_HotkeyManager.RegisterAll(hwnd);
        }
        if (g_OverlayWindow.HasPendingChange() || g_FlyoutWindow.IsInteracting())
        {
            return 0;
        }
        if (lParam == 1)
        {
            if (!g_MonitorManager.IsDisplayPoweredOn() || g_MonitorManager.IsDisplayDimmed())
            {
                return 0;
            }
            int extB = (std::clamp)(static_cast<int>(wParam), 0, 100);
            ScheduleWmiSyncWrite(extB);
            return 0;
        }
        ScheduleManager::OnMonitorsReady();
        int curB = g_MonitorManager.GetTargetControlBrightness(L"__SYNC__");
        g_TrayIcon.UpdateBrightness(curB);
        g_TrayIcon.SyncExtraTrayIcons();
        g_FlyoutWindow.SetBrightness(curB, false);
        return 0;
    }

    case WM_APP_POWER_STATE_UPDATED:
    {
        SyncPowerStatePollTimer();
        if (g_OverlayWindow.HasPendingChange() || g_FlyoutWindow.IsInteracting())
        {
            return 0;
        }
        g_TrayIcon.UpdateBrightness(g_MonitorManager.GetTargetControlBrightness(L"__SYNC__"));
        g_TrayIcon.SyncExtraTrayIcons(true);
        if (wParam != 0 || g_FlyoutWindow.IsVisible())
        {
            g_FlyoutWindow.RefreshOnDisplayChange();
        }
        OnSettingsDisplayChanged();
        return 0;
    }

    case WM_APP_EFFECTIVE_POWER_MODE:
    {
        ScheduleManager::CheckPowerRules(false, true);
        return 0;
    }

    case WM_APP_SIM_MESSAGE:
    {
        auto msgs = MonitorManager::PopPendingSimMessages();
        if (!msgs.empty())
        {
            for (auto& m : msgs)
            {
                s_recentSimMsgs.push_back(std::move(m));
            }
            while (s_recentSimMsgs.size() > 4)
            {
                s_recentSimMsgs.erase(s_recentSimMsgs.begin());
            }

            if (!s_simWin)
            {
                using namespace winrt::Microsoft::UI::Xaml;
                using namespace winrt::Microsoft::UI::Xaml::Controls;
                using namespace winrt::Microsoft::UI::Xaml::Media;
                using namespace winrt::Microsoft::UI::Windowing;

                s_simWin = Window();
                if (auto appWin = s_simWin.AppWindow())
                {
                    if (auto presenter = appWin.Presenter().try_as<OverlappedPresenter>())
                    {
                        presenter.IsAlwaysOnTop(true);
                        presenter.IsResizable(false);
                        presenter.IsMaximizable(false);
                        presenter.IsMinimizable(false);
                        presenter.SetBorderAndTitleBar(false, false);
                    }
                    appWin.IsShownInSwitchers(false);
                }

                HWND simHwnd = nullptr;
                if (auto winNative = s_simWin.try_as<IWindowNative>())
                {
                    winNative->get_WindowHandle(&simHwnd);
                }
                if (simHwnd)
                {
                    LONG_PTR style = GetWindowLongPtrW(simHwnd, GWL_STYLE);
                    style &= ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER | WS_DLGFRAME);
                    style |= WS_POPUP;
                    SetWindowLongPtrW(simHwnd, GWL_STYLE, style);

                    LONG_PTR exStyle = GetWindowLongPtrW(simHwnd, GWL_EXSTYLE);
                    exStyle &= ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE | WS_EX_DLGMODALFRAME | WS_EX_LAYERED);
                    exStyle |= WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST;
                    SetWindowLongPtrW(simHwnd, GWL_EXSTYLE, exStyle);

                    SetWindowPos(simHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);

                    DWM_WINDOW_CORNER_PREFERENCE cornerPref = DWMWCP_ROUND;
                    DwmSetWindowAttribute(simHwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));

                    COLORREF borderColor = DWMWA_COLOR_DEFAULT;
                    DwmSetWindowAttribute(simHwnd, DWMWA_BORDER_COLOR, &borderColor, sizeof(borderColor));

                    BOOL forceDisableTransitions = TRUE;
                    DwmSetWindowAttribute(simHwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &forceDisableTransitions, sizeof(forceDisableTransitions));
                }

                Border border;
                border.Padding(Thickness{ 14, 10, 14, 10 });
                border.CornerRadius(CornerRadius{ 0, 0, 0, 0 });
                border.BorderThickness(Thickness{ 0, 0, 0, 0 });

                StackPanel panel;
                panel.Spacing(3);

                TextBlock title;
                std::wstring titleStr = LocalizationManager::GetInstance().Get(L"Sim_MessageTitle");
                title.Text(titleStr.empty() ? L"Simulation Mode" : titleStr);
                title.FontSize(12);
                title.FontWeight(winrt::Windows::UI::Text::FontWeight{ 600 });
                panel.Children().Append(title);

                s_simText = TextBlock();
                s_simText.FontSize(12);
                s_simText.TextWrapping(TextWrapping::NoWrap);
                panel.Children().Append(s_simText);

                border.Child(panel);
                s_simWin.Content(border);

                auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
                if (dq)
                {
                    s_simTimer = dq.CreateTimer();
                    s_simTimer.Interval(std::chrono::seconds(3));
                    s_simTimer.IsRepeating(false);
                    s_simTimer.Tick([](auto const&, auto const&)
                    {
                        if (s_simWin)
                        {
                            if (auto appWin = s_simWin.AppWindow())
                            {
                                appWin.Hide();
                            }
                        }
                        s_recentSimMsgs.clear();
                    });
                }
            }

            std::wstring combined;
            for (size_t i = 0; i < s_recentSimMsgs.size(); ++i)
            {
                if (i > 0) combined += L"\n";
                combined += s_recentSimMsgs[i];
            }
            if (s_simText)
            {
                s_simText.Text(combined);
            }

            // Update theme colors dynamically
            bool isDark = !ThemeHelper::IsWindowsAppLightTheme();
            if (auto winNative = s_simWin.try_as<IWindowNative>())
            {
                HWND simHwnd = nullptr;
                winNative->get_WindowHandle(&simHwnd);
                if (simHwnd)
                {
                    BOOL darkMode = isDark ? TRUE : FALSE;
                    DwmSetWindowAttribute(simHwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkMode, sizeof(darkMode));
                }
            }
            if (auto border = s_simWin.Content().try_as<winrt::Microsoft::UI::Xaml::Controls::Border>())
            {
                border.RequestedTheme(isDark ? winrt::Microsoft::UI::Xaml::ElementTheme::Dark : winrt::Microsoft::UI::Xaml::ElementTheme::Light);
                border.Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(
                    isDark ? winrt::Windows::UI::Color{ 240, 32, 32, 32 } : winrt::Windows::UI::Color{ 245, 249, 249, 249 }));
            }

            if (auto appWin = s_simWin.AppWindow())
            {
                double dpiScale = 1.0;
                HWND simHwnd = nullptr;
                if (auto winNative = s_simWin.try_as<IWindowNative>())
                {
                    winNative->get_WindowHandle(&simHwnd);
                }
                if (simHwnd)
                {
                    UINT dpi = GetDpiForWindow(simHwnd);
                    if (dpi > 0) dpiScale = static_cast<double>(dpi) / 96.0;
                }

                int w = static_cast<int>(std::ceil(360.0 * dpiScale));
                int h = static_cast<int>(std::ceil((48.0 + static_cast<double>(s_recentSimMsgs.size()) * 18.0) * dpiScale));
                if (auto border = s_simWin.Content().try_as<winrt::Microsoft::UI::Xaml::Controls::Border>())
                {
                    border.Measure(winrt::Windows::Foundation::Size{ 1200.0f, 600.0f });
                    auto desired = border.DesiredSize();
                    w = (std::max)(w, static_cast<int>(std::ceil((desired.Width + 4.0f) * dpiScale)));
                    h = static_cast<int>(std::ceil((desired.Height + 2.0f) * dpiScale));
                }

                RECT wa = {};
                SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
                int margin = static_cast<int>(std::ceil(16.0 * dpiScale));
                int x = wa.right - w - margin;
                int y = wa.top + margin;
                appWin.MoveAndResize(winrt::Windows::Graphics::RectInt32{ x, y, w, h });
                appWin.Show(false);
            }

            if (s_simTimer)
            {
                s_simTimer.Stop();
                s_simTimer.Start();
            }
        }
        return 0;
    }

    case WM_APP_TRAY_REFRESH_RECTS:
    {
        g_TrayIcon.RefreshWheelHookRects();
        return 0;
    }

    case WM_APP_TRAY_WHEEL:
    {
        if (g_MonitorManager.IsRemoteSession())
        {
            return 0;
        }
        int step = static_cast<int>(wParam);
        UINT targetToken = static_cast<UINT>(lParam);
        std::wstring targetMonId;
        int showOsdOverride = -1;
        if (g_TrayIcon.ResolveWheelTarget(targetToken, targetMonId, showOsdOverride))
        {
            g_OverlayWindow.TriggerTrayWheelForTarget(targetMonId, step, showOsdOverride);
        }
        return 0;
    }

    case WM_APP_TRAYMSG:
    {
        UINT trayId = (UINT)HIWORD(lParam);
        if (trayId == 0) trayId = 1;
        std::wstring targetMonId = g_TrayIcon.GetTargetMonitorByTrayId(trayId);
        std::wstring effMonId = targetMonId.empty() ? g_MonitorManager.GetEffectiveMainMonitorId() : targetMonId;
        const auto& effCfg = g_Settings.GetEffectiveMonitorConfig(effMonId);

        UINT event = (UINT)LOWORD(lParam);
        static ULONGLONG s_lastTrayLeftClick = 0;
        static ULONGLONG s_lastTrayRightClick = 0;
        static ULONGLONG s_lastTrayMiddleClick = 0;
        static ULONGLONG s_lastHoverPowerCheck = 0;

        switch (event)
        {
        case WM_MOUSEMOVE:
        case NIN_POPUPOPEN:
        {
            ULONGLONG now = GetTickCount64();
            if (now - s_lastHoverPowerCheck >= 1500)
            {
                s_lastHoverPowerCheck = now;
                g_TrayIcon.UpdateWheelHook();
                g_MonitorManager.RefreshExternalPowerStatesAsync();
            }
            else
            {
                g_TrayIcon.RefreshWheelHookRects();
            }
            break;
        }
        case NIN_BALLOONUSERCLICK:
        {
            ShowSettingsAboutPage();
            break;
        }
        case WM_MBUTTONUP:
        {
            if (g_MonitorManager.IsRemoteSession()) break;
            ULONGLONG now = GetTickCount64();
            if (now - s_lastTrayMiddleClick < 350) break;
            s_lastTrayMiddleClick = now;

            if (g_FlyoutWindow.IsVisible())
            {
                g_FlyoutWindow.Hide();
            }

            if (effCfg.trayMiddleClickEnabled)
            {
                int target = (std::clamp)(effCfg.trayMiddleClickBrightness, 0, 100);
                g_OverlayWindow.TriggerBrightnessSetForTarget(targetMonId, target, effCfg.trayMiddleClickShowOsd);
            }
            break;
        }
        case WM_LBUTTONUP:
        case NIN_SELECT:
        {
            ULONGLONG now = GetTickCount64();
            if (now - s_lastTrayLeftClick < 250) break;
            if (now - g_FlyoutWindow.GetHideTick() < 250) break;
            s_lastTrayLeftClick = now;

            if (g_MonitorManager.IsRemoteSession())
            {
                ShowSettingsWindow();
                break;
            }

            if (g_FlyoutWindow.IsVisible())
            {
                g_FlyoutWindow.Hide();
            }
            else
            {
                g_OverlayWindow.ApplyPendingBrightness();
                POINT pt;
                GetCursorPos(&pt);
                g_FlyoutWindow.Show(&pt, targetMonId, trayId);
            }
            break;
        }
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU:
        {
            ULONGLONG now = GetTickCount64();
            if (now - s_lastTrayRightClick < 250) break;
            s_lastTrayRightClick = now;

            if (g_FlyoutWindow.IsVisible())
            {
                g_FlyoutWindow.Hide();
            }

            try
            {
                g_TrayIcon.ShowContextMenu(trayId);
            }
            catch (...)
            {
            }
            break;
        }
        }
        return 0;
    }

    case WM_CLOSE:
    {
        ExitApp();
        return 0;
    }

    case WM_QUERYENDSESSION:
    {
        return TRUE;
    }

    case WM_ENDSESSION:
    {
        if (wParam != FALSE)
        {
            FlushSettingsPendingSave();
            g_OverlayWindow.ApplyPendingBrightness();
            g_FlyoutWindow.ApplyPendingBrightness();
            g_Settings.Save();
        }
        return 0;
    }

    case WM_APP_IPC_BRIGHTNESS_UP:
    case WM_APP_IPC_BRIGHTNESS_DOWN:
    {
        if (g_MonitorManager.IsRemoteSession())
        {
            return 0;
        }
        const auto& effCfg = g_Settings.GetEffectiveMonitorConfig(g_MonitorManager.GetEffectiveMainMonitorId());
        if (effCfg.hotkeyAdjustEnabled)
        {
            int step = effCfg.hotkeyStep;
            int delta = (uMsg == WM_APP_IPC_BRIGHTNESS_UP) ? +step : -step;
            g_OverlayWindow.TriggerBrightnessDeltaForTarget(L"", delta, effCfg.hotkeyAdjustShowOsd);
        }
        return 0;
    }

    case WM_HOTKEY:
    {
        if (g_MonitorManager.IsRemoteSession())
        {
            return 0;
        }
        static ULONGLONG s_lastHotkeyTick = 0;
        static WPARAM s_lastHotkeyId = 0;

        std::wstring targetMonId;
        int action = -1;
        UINT toggleVk = 0;
        if (!g_HotkeyManager.ResolveHotkey((int)wParam, targetMonId, action, toggleVk))
        {
            return 0;
        }

        ULONGLONG now = GetTickCount64();

        // One-shot toggle handling with per-hotkey hold suppression
        if (action == 4)
        {
            uint64_t gen = g_HotkeyManager.GetGeneration();
            if (gen != s_lastHotkeyGeneration)
            {
                s_lastHotkeyGeneration = gen;
                s_toggleStates.clear();
                DestroyTimer(s_presetToggleReleaseTimer);
            }
            auto& ts = s_toggleStates[wParam];
            if (ts.held)
            {
                return 0;
            }
            if (ts.lastTick != 0 && (now - ts.lastTick) < 300)
            {
                return 0;
            }

            ts.held = true;
            ts.vk = toggleVk;
            ts.lastTick = now;
            StartPresetToggleReleaseTimer();
        }
        else
        {
            int interval = g_Settings.hotkeyRepeatIntervalMs;
            if (interval > 0 && wParam == s_lastHotkeyId && (now - s_lastHotkeyTick) < (ULONGLONG)interval)
            {
                return 0;
            }
            s_lastHotkeyTick = now;
            s_lastHotkeyId = wParam;
        }

        std::wstring effMonId = targetMonId.empty() ? g_MonitorManager.GetEffectiveMainMonitorId() : targetMonId;
        const auto& effCfg = g_Settings.GetEffectiveMonitorConfig(effMonId);

        int step = effCfg.hotkeyStep;
        if (action == 0 && effCfg.hotkeyAdjustEnabled)
        {
            g_OverlayWindow.TriggerBrightnessDeltaForTarget(targetMonId, +step, effCfg.hotkeyAdjustShowOsd);
        }
        else if (action == 1 && effCfg.hotkeyAdjustEnabled)
        {
            g_OverlayWindow.TriggerBrightnessDeltaForTarget(targetMonId, -step, effCfg.hotkeyAdjustShowOsd);
        }
        else if (action == 2 && effCfg.hotkeyPresetsEnabled)
        {
            g_OverlayWindow.TriggerBrightnessSetForTarget(targetMonId, effCfg.hotkeyPreset1Brightness, effCfg.hotkeyPresetsShowOsd);
        }
        else if (action == 3 && effCfg.hotkeyPresetsEnabled)
        {
            g_OverlayWindow.TriggerBrightnessSetForTarget(targetMonId, effCfg.hotkeyPreset2Brightness, effCfg.hotkeyPresetsShowOsd);
        }
        else if (action == 4 && effCfg.hotkeyPresetToggleEnabled)
        {
            g_OverlayWindow.ApplyPendingBrightness();
            g_FlyoutWindow.ApplyPendingBrightness();
            int target = ResolvePresetToggleTarget(targetMonId, effCfg);
            g_OverlayWindow.TriggerBrightnessSetForTarget(targetMonId, target, effCfg.hotkeyPresetToggleShowOsd);
        }
        return 0;
    }

    case WM_COMMAND:
    {
        int id = LOWORD(wParam);
        switch (id)
        {
        case IDM_TRAY_OPTIONS:
            ShowSettingsWindow();
            break;
        case IDM_TRAY_EXIT:
            ExitApp();
            break;
        }
        return 0;
    }

    case WM_DISPLAYCHANGE:
    {
        s_pendingFullGpuReset = true;
        g_MonitorManager.OnDisplayChanged();

        // GPU driver update / mode switch occurred: debounce complete graphics pipeline recreation
        // to let the new GPU driver fully complete initialization before recreating swapchains
        StartGpuResetTimer(1500);

        if (!g_MonitorManager.IsDriverAvailable() || g_MonitorManager.HasUnresponsiveMonitor())
        {
            g_monitorRetryCount = 0;
            StartMonitorRetryTimer();
        }
        return 0;
    }

    case WM_DWMCOMPOSITIONCHANGED:
    {
        // DWM restarted (e.g. GPU driver update or TDR): recreate WinUI 3 / DComp surfaces
        s_pendingFullGpuReset = true;
        StartGpuResetTimer(1500);
        return 0;
    }

    case WM_DEVICECHANGE:
    {
        // DBT_DEVNODES_CHANGED (0x0007) fires for any device node change (USB, audio, Bluetooth, etc.),
        // so do not trigger DDC/CI re-enumeration here. Real display/GPU topology changes fire
        // WM_DISPLAYCHANGE / WM_DWMCOMPOSITIONCHANGED.
        return 0;
    }

    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
    case WM_DWMCOLORIZATIONCOLORCHANGED:
    case WM_SYSCOLORCHANGE:
    {
        ThemeHelper::GetAccentColors(true);
        g_OverlayWindow.OnThemeChanged();
        g_FlyoutWindow.OnThemeChanged();
        g_TrayIcon.OnThemeChanged();
        OnSettingsThemeChanged();
        return 0;
    }

    case WM_POWERBROADCAST:
    {
        if (wParam == PBT_APMPOWERSTATUSCHANGE)
        {
            if (!s_powerManagerSubscribed)
            {
                StartPowerRuleDelayTimer();
            }
            s_powerStatusResyncCount = 0;
            StartPowerStatusResyncTimer(1000);
        }
        else if (!s_powerManagerSubscribed)
        {
            if (wParam == PBT_APMSUSPEND)
            {
                s_pendingPowerResume = false;
                StopTimer(s_wakeResyncTimer);
                g_MonitorManager.OnPowerSuspend();
                SyncPowerStatePollTimer();
            }
            else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND)
            {
                s_pendingPowerResume = true;
                g_MonitorManager.OnPowerResume();
                SyncPowerStatePollTimer();
                int b = g_MonitorManager.GetTargetControlBrightness(L"__SYNC__");
                g_TrayIcon.UpdateBrightness(b);
                StartGpuResetTimer(500);
            }
        }
        return TRUE;
    }

    case WM_TIMECHANGE:
    {
        ScheduleManager::Refresh();
        return 0;
    }

    case WM_WTSSESSION_CHANGE:
    {
        switch (wParam)
        {
        case WTS_SESSION_LOCK:
            g_MonitorManager.SetSessionLocked(true);
            break;
        case WTS_SESSION_UNLOCK:
            g_MonitorManager.SetSessionLocked(false);
            g_MonitorManager.UpdateRemoteSessionState();
            if (!g_MonitorManager.IsRemoteSession())
            {
                g_MonitorManager.RefreshExternalPowerStatesAsync();
                ScheduleManager::CheckPowerRules(false, false);
                ScheduleManager::Tick();
            }
            break;
        case WTS_CONSOLE_CONNECT:
        case WTS_REMOTE_CONNECT:
        case WTS_CONSOLE_DISCONNECT:
        case WTS_REMOTE_DISCONNECT:
            g_MonitorManager.UpdateRemoteSessionState();
            if (g_MonitorManager.IsRemoteSession())
            {
                g_HotkeyManager.UnregisterAll(hwnd);
                g_FlyoutWindow.Hide();
                g_TrayIcon.UpdateBrightness(g_MonitorManager.GetTargetControlBrightness(L"__SYNC__"));
                g_TrayIcon.SyncExtraTrayIcons(true);
                g_TrayIcon.UpdateWheelHook();
                OnSettingsDisplayChanged();
            }
            else
            {
                s_pendingFullGpuReset = true;
                g_MonitorManager.OnDisplayChanged();
                StartGpuResetTimer(1000);
            }
            break;
        }
        return 0;
    }

    case WM_DESTROY:
    {
        DestroyTimer(s_presetToggleReleaseTimer);
        s_toggleStates.clear();
        DestroySimToast();
        StopIpcAndCloseHandles();
        DestroyTimer(s_monitorRetryTimer);
        DestroyTimer(s_wakeResyncTimer);
        DestroyTimer(s_powerStatusResyncTimer);
        DestroyTimer(s_powerRuleDelayTimer);
        DestroyTimer(s_gpuResetTimer);
        DestroyTimer(s_powerStatePollTimer);
        DestroyTimer(s_wmiSyncDebounceTimer);
        s_pendingWmiSyncBrightness = -1;
        StopBackgroundResyncThreads();
        UnsubscribePowerManager();
        DestroyTimer(s_autoUpdateTimer);
        g_Settings.Save();
        g_HotkeyManager.UnregisterAll(hwnd);
        g_TrayIcon.Destroy();
        g_FlyoutWindow.Destroy();
        WTSUnRegisterSessionNotification(hwnd);
        ScheduleManager::Uninit();
        if (s_uiColorChangedSubscribed && s_uiSettings)
        {
            try { s_uiSettings.ColorValuesChanged(s_uiColorChangedToken); } catch (...) {}
            s_uiColorChangedToken = {};
            s_uiColorChangedSubscribed = false;
        }
        s_uiSettings = nullptr;
        g_OverlayWindow.Destroy();
        g_MonitorManager.Cleanup();
        g_hMainWnd = NULL;
        g_hMainWndAtomic.store(NULL, std::memory_order_release);
        PostQuitMessage(0);
        return 0;
    }
    }

    return DefWindowProcW(hwnd, uMsg, wParam, lParam);
    }
    catch (...)
    {
        return DefWindowProcW(hwnd, uMsg, wParam, lParam);
    }
}


void ExitApp()
{
    static bool s_exiting = false;
    if (s_exiting) return;
    s_exiting = true;
    s_shuttingDown.store(true, std::memory_order_release);

    // 0. Unhook mouse wheel hook and remove tray icons immediately so cursor never lags on exit
    g_TrayIcon.Destroy();

    // 1. Terminate IPC listener thread
    StopIpcAndCloseHandles();

    // 2. Tear down UI windows cleanly
    DestroySimToast();
    CloseSettingsWindow();
    CloseTrayMenu();

    UnsubscribePowerManager();
    DestroyTimer(s_autoUpdateTimer);

    // 3. Destroy message window (triggers WM_DESTROY for remaining cleanup)
    if (g_hMainWnd)
    {
        HWND h = g_hMainWnd;
        g_hMainWnd = NULL;
        g_hMainWndAtomic.store(NULL, std::memory_order_release);
        DestroyWindow(h);
    }

    // 4. Request WinUI 3 message loop exit
    try
    {
        winrt::Microsoft::UI::Xaml::Application::Current().Exit();
    }
    catch (...) {}
}

namespace winrt::ClickBrightness::implementation
{
    App::App()
    {
        UnhandledException([](auto const&, Microsoft::UI::Xaml::UnhandledExceptionEventArgs const& args)
        {
            args.Handled(true);
        });

        g_Settings.Load();
        g_Loc.Initialize();
        g_Loc.SetLanguage(g_Settings.language);
        bool isDark = ThemeHelper::IsAppInDarkMode(g_Settings.appTheme);
        RequestedTheme(isDark ? Microsoft::UI::Xaml::ApplicationTheme::Dark : Microsoft::UI::Xaml::ApplicationTheme::Light);

        InitializeComponent();
    }

    void App::OnLaunched(Microsoft::UI::Xaml::LaunchActivatedEventArgs const&)
    {
        static bool s_launched = false;
        if (s_launched) return;
        s_launched = true;
        try
        {
            // Register TaskbarCreated message for Explorer restarts
            g_uTaskbarRestartMsg = RegisterWindowMessageW(L"TaskbarCreated");

            // Register message-only window class
            HINSTANCE hInstance = GetModuleHandleW(NULL);
            WNDCLASSEXW wc = { sizeof(WNDCLASSEXW) };
            wc.lpfnWndProc = MainWndProc;
            wc.hInstance = hInstance;
            wc.lpszClassName = MAIN_WND_CLASS;
            RegisterClassExW(&wc);

            g_hMainWnd = CreateWindowExW(
                0,
                MAIN_WND_CLASS,
                L"ClickBrightness_HiddenMsgWindow",
                WS_OVERLAPPED,
                0, 0, 0, 0,
                NULL, NULL, hInstance, NULL
            );

            // Register IPC message filter and session notification
            if (g_hMainWnd)
            {
                g_hMainWndAtomic.store(g_hMainWnd, std::memory_order_release);
                ChangeWindowMessageFilterEx(g_hMainWnd, WM_COPYDATA, MSGFLT_ALLOW, NULL);
                WTSRegisterSessionNotification(g_hMainWnd, NOTIFY_FOR_THIS_SESSION);
            }

            // Subscribe to display and suspend events via Windows App SDK PowerManager
            if (!s_powerManagerSubscribed)
            {
                try
                {
                    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
                    using namespace winrt::Microsoft::Windows::System::Power;
                    if (s_displayStatusToken.value == 0)
                    {
                        s_displayStatusToken = PowerManager::DisplayStatusChanged([dq](auto&&, auto&&)
                        {
                            if (dq) dq.TryEnqueue([]() { HandleDisplayStatusChange(); });
                        });
                    }
                    if (s_suspendStatusToken.value == 0)
                    {
                        s_suspendStatusToken = PowerManager::SystemSuspendStatusChanged([dq](auto&&, auto&&)
                        {
                            if (dq) dq.TryEnqueue([]() { HandleSuspendStatusChange(); });
                        });
                    }
                    if (s_powerSupplyStatusToken.value == 0)
                    {
                        s_powerSupplyStatusToken = PowerManager::PowerSupplyStatusChanged([dq](auto&&, auto&&)
                        {
                            if (dq) dq.TryEnqueue([]()
                            {
                                if (!g_hMainWnd) return;
                                s_powerStatusResyncCount = 0;
                                StartPowerStatusResyncTimer(1000);
                            });
                        });
                    }
                    s_powerManagerSubscribed = (s_displayStatusToken.value != 0 &&
                        s_suspendStatusToken.value != 0 &&
                        s_powerSupplyStatusToken.value != 0);
                    if (PowerManager::DisplayStatus() == DisplayStatus::Dimmed)
                    {
                        g_MonitorManager.OnDisplayDimmed();
                    }
                }
                catch (...)
                {
                    UnsubscribePowerManager();
                }
            }

            // Initialize DDC/CI monitor manager
            g_MonitorManager.Initialize();
            int initialBrightness = g_MonitorManager.GetCachedBrightness();

            // Initialize Tray Icon
            if (g_hMainWnd)
            {
                g_TrayIcon.Create(g_hMainWnd, WM_APP_TRAYMSG, 1);
                if (g_MonitorManager.IsDriverAvailable())
                {
                    g_TrayIcon.UpdateBrightness(initialBrightness);
                }

                // Register Hotkeys
                if (!g_MonitorManager.IsRemoteSession())
                {
                    g_HotkeyManager.RegisterAll(g_hMainWnd);
                }

                // Low-frequency (5s) background check for external monitor power state (VCP 0xD6), active only when needed
                SyncPowerStatePollTimer();
            }

            // Pre-create main flyout immediately; defer secondary prewarms (OSD & separate-monitor flyout)
            g_FlyoutWindow.Create();
            if (auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread())
            {
                dq.TryEnqueue(winrt::Microsoft::UI::Dispatching::DispatcherQueuePriority::Low, []()
                {
                    if (!g_hMainWnd) return;
                    g_OverlayWindow.Create();
                    g_FlyoutWindow.RefreshOnDisplayChange();
                });
            }

            if (g_hMainWnd)
            {
                ScheduleManager::Init(g_hMainWnd);
            }

            if (!s_uiColorChangedSubscribed)
            {
                try
                {
                    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
                    s_uiSettings = winrt::Windows::UI::ViewManagement::UISettings();
                    s_uiColorChangedToken = s_uiSettings.ColorValuesChanged([dq](auto&&, auto&&)
                    {
                        if (dq)
                        {
                            dq.TryEnqueue([]()
                            {
                                if (!g_hMainWnd) return;
                                ThemeHelper::GetAccentColors(true);
                                g_OverlayWindow.OnThemeChanged();
                                g_FlyoutWindow.OnThemeChanged();
                                g_TrayIcon.OnThemeChanged();
                                OnSettingsThemeChanged();
                            });
                        }
                    });
                    s_uiColorChangedSubscribed = true;
                }
                catch (...)
                {
                }
            }

            // Setup IPC named events
            s_hEvents[0] = CreateEventW(NULL, FALSE, FALSE, EVENT_NAME_SHOW_SETTINGS);
            s_hEvents[1] = CreateEventW(NULL, FALSE, FALSE, EVENT_NAME_EXIT);
            s_hEvents[2] = CreateEventW(NULL, FALSE, FALSE, EVENT_NAME_BRIGHTNESS_UP);
            s_hEvents[3] = CreateEventW(NULL, FALSE, FALSE, EVENT_NAME_BRIGHTNESS_DOWN);
            bool allEventsValid = true;
            for (int i = 0; i < 4; ++i)
            {
                if (s_hEvents[i]) ResetEvent(s_hEvents[i]);
                else allEventsValid = false;
            }
            if (allEventsValid)
            {
                s_ipcRunning = true;

                s_ipcThread = std::thread([]()
            {
                while (s_ipcRunning)
                {
                    DWORD dwWait = WaitForMultipleObjects(4, s_hEvents, FALSE, INFINITE);
                    if (!s_ipcRunning) break;

                    if (dwWait == WAIT_OBJECT_0) // Show Settings
                    {
                        HWND h = g_hMainWndAtomic.load(std::memory_order_acquire);
                        if (h) PostMessageW(h, WM_COMMAND, MAKEWPARAM(IDM_TRAY_OPTIONS, 0), 0);
                    }
                    else if (dwWait == WAIT_OBJECT_0 + 1) // Exit
                    {
                        HWND h = g_hMainWndAtomic.load(std::memory_order_acquire);
                        if (h) PostMessageW(h, WM_COMMAND, MAKEWPARAM(IDM_TRAY_EXIT, 0), 0);
                        break;
                    }
                    else if (dwWait == WAIT_OBJECT_0 + 2) // Brightness Up
                    {
                        HWND h = g_hMainWndAtomic.load(std::memory_order_acquire);
                        if (h) PostMessageW(h, WM_APP_IPC_BRIGHTNESS_UP, 0, 0);
                    }
                    else if (dwWait == WAIT_OBJECT_0 + 3) // Brightness Down
                    {
                        HWND h = g_hMainWndAtomic.load(std::memory_order_acquire);
                        if (h) PostMessageW(h, WM_APP_IPC_BRIGHTNESS_DOWN, 0, 0);
                    }
                    else
                    {
                        break;
                    }
                }
            });
            }
            else
            {
                for (int i = 0; i < 4; ++i)
                {
                    if (s_hEvents[i])
                    {
                        CloseHandle(s_hEvents[i]);
                        s_hEvents[i] = NULL;
                    }
                }
            }

            // Check command line for initial actions
            LPWSTR cmdLine = GetCommandLineW();
            CliCommand cmd = ParseCommandLine(cmdLine ? cmdLine : L"", true);

            // Ensure monitors are enumerated synchronously before running cold-start CLI commands
            bool needsImmediateMonitors =
                cmd.action == CliAction::ShowFlyout ||
                cmd.action == CliAction::SetBrightness ||
                cmd.action == CliAction::StepUp ||
                cmd.action == CliAction::StepDown ||
                cmd.action == CliAction::Preset1 ||
                cmd.action == CliAction::Preset2 ||
                cmd.action == CliAction::Toggle;
            if (needsImmediateMonitors)
            {
                g_MonitorManager.Reinitialize();
                g_MonitorManager.UpdateFnSyncListener();
            }

            auto getColdCliTargets = [&]() -> std::vector<std::wstring>
            {
                std::vector<std::wstring> targets;
                if (cmd.allMonitors)
                {
                    const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
                    targets.push_back(L"");
                    for (const auto& mon : g_MonitorManager.GetMonitors())
                    {
                        if (!effMainId.empty() && _wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0)
                            continue;
                        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
                        if (cfg && cfg->enabled && cfg->controlMode == 1)
                        {
                            targets.push_back(mon.id);
                        }
                    }
                }
                else if (!cmd.monitorSelector.empty())
                {
                    std::wstring resolvedId;
                    if (ResolveCliMonitorTarget(g_MonitorManager, cmd.monitorSelector, resolvedId))
                    {
                        targets.push_back(resolvedId);
                    }
                }
                else
                {
                    targets.push_back(L"");
                }
                return targets;
            };

            switch (cmd.action)
            {
            case CliAction::ShowSettings:
                ShowSettingsWindow();
                break;
            case CliAction::ShowFlyout:
            {
                if (!g_MonitorManager.IsRemoteSession())
                {
                    POINT pt;
                    GetCursorPos(&pt);
                    std::wstring resolvedId;
                    if (!cmd.monitorSelector.empty())
                    {
                        ResolveCliMonitorTarget(g_MonitorManager, cmd.monitorSelector, resolvedId);
                    }
                    g_FlyoutWindow.Show(&pt, resolvedId);
                }
                break;
            }
            case CliAction::SetBrightness:
            case CliAction::StepUp:
            case CliAction::StepDown:
            case CliAction::Preset1:
            case CliAction::Preset2:
            case CliAction::Toggle:
                if (!g_MonitorManager.IsRemoteSession())
                {
                    ApplyCliBrightnessTargets(cmd, getColdCliTargets());
                }
                break;
            default:
                break;
            }

            if (UpdateManager::ShouldAutoCheckNow())
            {
                auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
                if (dq)
                {
                    s_autoUpdateTimer = dq.CreateTimer();
                    s_autoUpdateTimer.Interval(std::chrono::seconds(15));
                    s_autoUpdateTimer.IsRepeating(false);
                    s_autoUpdateTimer.Tick([dq](auto&&, auto&&)
                    {
                        DestroyTimer(s_autoUpdateTimer);
                        if (!UpdateManager::ShouldAutoCheckNow()) return;
                        UpdateManager::CheckForUpdatesAsync([dq](UpdateManager::CheckResult res)
                        {
                            dq.TryEnqueue([dq, res = std::move(res)]()
                            {
                                if (!g_hMainWnd) return;
                                if (res.status == UpdateManager::CheckStatus::UpdateAvailable)
                                {
                                    g_Settings.lastUpdateCheckUnix = UpdateManager::GetCurrentUnixTime();
                                    g_Settings.Save();
                                    if (!g_Settings.skippedUpdateVersion.empty() &&
                                        _wcsicmp(g_Settings.skippedUpdateVersion.c_str(), res.release.version.c_str()) == 0)
                                    {
                                        return;
                                    }
                                    UpdateManager::SetPendingBackgroundUpdate(res.release);
                                    std::wstring title = g_Loc.Get(L"Update_TrayTitle", L"ClickBrightness update available");
                                    std::wstring msgTmpl = g_Loc.Get(L"Update_TrayMessage", L"Version v%s is available on GitHub Releases. Click to open About.");
                                    std::wstring msg = LocalizationManager::Format(msgTmpl, { res.release.version });
                                    g_TrayIcon.ShowBalloonNotification(title, msg);
                                }
                                else if (res.status == UpdateManager::CheckStatus::UpToDate)
                                {
                                    g_Settings.lastUpdateCheckUnix = UpdateManager::GetCurrentUnixTime();
                                    g_Settings.Save();
                                }
                            });
                        });
                    });
                    s_autoUpdateTimer.Start();
                }
            }
        }
        catch (...)
        {
        }
    }
}
