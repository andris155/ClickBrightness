#include "pch.h"
#include "ScheduleManager.h"
#include "SolarCalculator.h"
#include "Settings.h"
#include "MonitorManager.h"
#include "OverlayWindow.h"
#include "FlyoutWindow.h"
#include "TrayIcon.h"
#include "resource.h"
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.Windows.System.Power.h>
#include <powersetting.h>
#include <atomic>
#include <chrono>
#include <map>
#include <utility>
#include <vector>
#include <algorithm>

#pragma comment(lib, "Powrprof.lib")

namespace ScheduleManager {

static std::atomic<HWND> s_hWnd{ NULL };
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_tickTimer{ nullptr };
static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_exactTimer{ nullptr };
static winrt::event_token s_powerSupplyToken{};
static winrt::event_token s_energySaverToken{};
static bool s_powerEventsSubscribed = false;
static std::map<std::wstring, int> s_lastEvaluatedStates;

struct GradualTransition {
    std::wstring targetId; // L"" for Main/Sync, or monitor ID for Separate
    bool isMainTarget = true;
    int startBrightness = 50;
    int targetBrightness = 50;
    int lastSentBrightness = 50;
    ULONGLONG startTick = 0;
    ULONGLONG durationMs = 900000ULL;
    ULONGLONG lastSentTick = 0;
};
#include <mutex>
static std::mutex s_gradualMutex;
static std::map<std::wstring, GradualTransition> s_gradualTransitions;
static constexpr ULONGLONG kMinGradualIntervalMs = 15000ULL; // Hard rate limit: >= 15s between DDC/CI writes
static std::atomic<bool> s_applyingGradualStep{ false };

struct PowerRuleState {
    bool initialized = false;
    bool lastOnBattery = false;
    bool lastEnergySaver = false;
    bool activeByBattery = false;
    bool activeByEnergySaver = false;
    int preBatteryBrightness = -1;
    int preEnergySaverBrightness = -1;
    int lastAppliedTargetBrightness = -1;
    int lastSolarState = -1;
};

static std::map<std::wstring, PowerRuleState> s_powerStates;
static bool s_hasAcDcOverride = false;
static bool s_acDcOverride = false;
static bool s_initialMonitorsEvaluated = false;
static PVOID s_epmHandle = nullptr;
static std::atomic<int> s_effectivePowerMode{ -1 };

static _Function_class_(EFFECTIVE_POWER_MODE_CALLBACK) VOID WINAPI EffectivePowerModeCallback(EFFECTIVE_POWER_MODE mode, VOID*) {
    s_effectivePowerMode.store(static_cast<int>(mode));
    HWND h = s_hWnd.load(std::memory_order_acquire);
    if (h) {
        PostMessageW(h, WM_APP_EFFECTIVE_POWER_MODE, static_cast<WPARAM>(mode), 0);
    }
}

static bool IsOnBatteryOnly() {
    if (s_hasAcDcOverride) return s_acDcOverride;
    try {
        using namespace winrt::Microsoft::Windows::System::Power;
        return PowerManager::PowerSupplyStatus() == PowerSupplyStatus::NotPresent;
    } catch (...) {
    }
    SYSTEM_POWER_STATUS sps = {};
    if (GetSystemPowerStatus(&sps)) {
        return (sps.ACLineStatus == 0);
    }
    return false;
}

static bool IsEnergySaverEnabled() {
    SYSTEM_POWER_STATUS sps = {};
    bool hasSps = (GetSystemPowerStatus(&sps) != FALSE);
    bool noBatteryDesktop = hasSps && ((sps.BatteryFlag & 128) != 0);

    int epm = s_effectivePowerMode.load();
    if (epm == EffectivePowerModeEnergySaverHighSavings ||
        (noBatteryDesktop && epm == EffectivePowerModeEnergySaverStandard)) {
        return true;
    }
    if (hasSps && ((sps.SystemStatusFlag & 1) != 0)) {
        return true;
    }
    try {
        using namespace winrt::Microsoft::Windows::System::Power;
        return PowerManager::EnergySaverStatus() == EnergySaverStatus::On;
    } catch (...) {
    }
    DWORD val = 0;
    DWORD cb = sizeof(val);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Power",
                     L"EnergySaverState", RRF_RT_REG_DWORD, NULL, &val, &cb) == ERROR_SUCCESS) {
        return (val != 0);
    }
    return false;
}

static std::wstring ResolveConfigMonitorId(const std::wstring& targetId) {
    if (targetId.empty() || _wcsicmp(targetId.c_str(), L"__SYNC__") == 0) {
        return g_MonitorManager.GetEffectiveMainMonitorId();
    }
    return targetId;
}

static void PersistPrePowerBrightness(const std::wstring& targetId, int preBattery, int preEnergySaver) {
    std::wstring monId = ResolveConfigMonitorId(targetId);
    if (monId.empty()) return;
    bool changed = false;
    {
        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
        auto& cfg = g_Settings.GetOrCreateMonitorConfig(monId);
        int nb = (preBattery >= 0) ? (std::clamp)(preBattery, 0, 100) : -1;
        int ne = (preEnergySaver >= 0) ? (std::clamp)(preEnergySaver, 0, 100) : -1;
        if (cfg.preBatteryBrightness != nb) {
            cfg.preBatteryBrightness = nb;
            changed = true;
        }
        if (cfg.preEnergySaverBrightness != ne) {
            cfg.preEnergySaverBrightness = ne;
            changed = true;
        }
    }
    if (changed) {
        g_Settings.Save();
    }
}

static void ApplyTargetBrightness(const std::wstring& targetId, int targetB, bool showOsdFlag, bool isMainTarget,
                                  std::vector<std::pair<std::wstring, int>>* outOsdTargets = nullptr) {
    int minB = 0, maxB = 100;
    g_MonitorManager.GetTargetBounds(targetId, minB, maxB);
    targetB = (std::clamp)(targetB, minB, maxB);

    int currentB = g_MonitorManager.GetTargetControlBrightness(targetId);
    bool showOsd = showOsdFlag && (currentB != targetB);

    g_OverlayWindow.CancelPendingChangeForTarget(targetId);
    g_MonitorManager.SetMonitorBrightnessTarget(targetId, targetB, true);
    if (isMainTarget) {
        g_TrayIcon.UpdateBrightness(targetB);
        g_FlyoutWindow.SetBrightness(targetB, false);
    } else {
        g_TrayIcon.UpdateBrightnessForTarget(targetId, targetB);
        g_FlyoutWindow.SetBrightnessForTarget(targetId, targetB, false);
    }

    if (showOsd) {
        if (outOsdTargets) {
            outOsdTargets->emplace_back(targetId, targetB);
        } else {
            g_OverlayWindow.ShowBatchOsd({ { targetId, targetB } });
        }
    }
}

void Init(HWND hWnd) {
    s_hWnd.store(hWnd, std::memory_order_release);
    s_initialMonitorsEvaluated = false;
    auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (dq) {
        if (!s_tickTimer) {
            s_tickTimer = dq.CreateTimer();
            s_tickTimer.Interval(std::chrono::milliseconds(15000));
            s_tickTimer.IsRepeating(true);
            s_tickTimer.Tick([](auto&&, auto&&) {
                Tick();
            });
        }
        s_tickTimer.Start();
        if (!s_exactTimer) {
            s_exactTimer = dq.CreateTimer();
            s_exactTimer.IsRepeating(false);
            s_exactTimer.Tick([](auto&&, auto&&) {
                Tick();
            });
        }
        if (s_powerSupplyToken.value == 0 || s_energySaverToken.value == 0) {
            try {
                using namespace winrt::Microsoft::Windows::System::Power;
                if (s_powerSupplyToken.value == 0) {
                    s_powerSupplyToken = PowerManager::PowerSupplyStatusChanged([dq](auto&&, auto&&) {
                        dq.TryEnqueue([]() {
                            if (!s_hWnd.load(std::memory_order_acquire)) return;
                            s_hasAcDcOverride = false;
                            CheckPowerRules(false, true);
                        });
                    });
                }
                if (s_energySaverToken.value == 0) {
                    s_energySaverToken = PowerManager::EnergySaverStatusChanged([dq](auto&&, auto&&) {
                        dq.TryEnqueue([]() {
                            if (!s_hWnd.load(std::memory_order_acquire)) return;
                            CheckPowerRules(false, true);
                        });
                    });
                }
                s_powerEventsSubscribed = (s_powerSupplyToken.value != 0 && s_energySaverToken.value != 0);
            } catch (...) {
                try {
                    using namespace winrt::Microsoft::Windows::System::Power;
                    if (s_powerSupplyToken.value != 0) {
                        PowerManager::PowerSupplyStatusChanged(s_powerSupplyToken);
                        s_powerSupplyToken = {};
                    }
                    if (s_energySaverToken.value != 0) {
                        PowerManager::EnergySaverStatusChanged(s_energySaverToken);
                        s_energySaverToken = {};
                    }
                } catch (...) {}
                s_powerEventsSubscribed = false;
            }
        }
    }
    if (!s_epmHandle) {
        HRESULT hr = PowerRegisterForEffectivePowerModeNotifications(
            EFFECTIVE_POWER_MODE_V2,
            EffectivePowerModeCallback,
            nullptr,
            &s_epmHandle
        );
        if (FAILED(hr)) {
            s_epmHandle = nullptr;
        }
    }
    CheckPowerRules(false, true);
    Refresh();
}

void Uninit() {
    {
        std::lock_guard<std::mutex> lock(s_gradualMutex);
        s_gradualTransitions.clear();
    }
    if (s_epmHandle) {
        PowerUnregisterFromEffectivePowerModeNotifications(s_epmHandle);
        s_epmHandle = nullptr;
    }
    if (s_powerEventsSubscribed) {
        try {
            using namespace winrt::Microsoft::Windows::System::Power;
            PowerManager::PowerSupplyStatusChanged(s_powerSupplyToken);
            PowerManager::EnergySaverStatusChanged(s_energySaverToken);
        } catch (...) {
        }
        s_powerSupplyToken = {};
        s_energySaverToken = {};
        s_powerEventsSubscribed = false;
    }
    if (s_tickTimer) {
        s_tickTimer.Stop();
        s_tickTimer = nullptr;
    }
    if (s_exactTimer) {
        s_exactTimer.Stop();
        s_exactTimer = nullptr;
    }
    s_hWnd.store(NULL, std::memory_order_release);
    s_initialMonitorsEvaluated = false;
    s_hasAcDcOverride = false;
    s_acDcOverride = false;
    s_effectivePowerMode = -1;
    s_applyingGradualStep = false;
    s_lastEvaluatedStates.clear();
    s_powerStates.clear();
}

void OnMonitorsReady() {
    if (s_initialMonitorsEvaluated) return;
    if (!g_MonitorManager.IsDriverAvailable() || !g_MonitorManager.IsDisplayPoweredOn() ||
        g_MonitorManager.IsSessionLocked() || g_MonitorManager.IsRemoteSession()) {
        return;
    }
    s_initialMonitorsEvaluated = true;
    CheckPowerRules(false, true);
    Refresh();
}

TodaySunInfo GetTodaySunInfo(double lat, double lon, int sunriseOffset, int sunsetOffset) {
    TodaySunInfo info;
    SYSTEMTIME st;
    GetLocalTime(&st);
    auto times = SolarCalculator::Calculate(lat, lon, st);
    info.isPolarDay = times.isPolarDay;
    info.isPolarNight = times.isPolarNight;
    if (times.hasSunrise && times.hasSunset) {
        info.valid = true;
        info.riseHour = times.sunriseHour;
        info.riseMin = times.sunriseMinute;
        info.setHour = times.sunsetHour;
        info.setMin = times.sunsetMinute;

        int effRise = (times.sunriseHour * 60 + times.sunriseMinute + sunriseOffset) % 1440;
        if (effRise < 0) effRise += 1440;
        int effSet = (times.sunsetHour * 60 + times.sunsetMinute + sunsetOffset) % 1440;
        if (effSet < 0) effSet += 1440;

        info.effectiveRiseHour = effRise / 60;
        info.effectiveRiseMin = effRise % 60;
        info.effectiveSetHour = effSet / 60;
        info.effectiveSetMin = effSet % 60;

        wchar_t buf[64];
        swprintf_s(buf, L"%02d:%02d | %02d:%02d", info.riseHour, info.riseMin, info.setHour, info.setMin);
        info.text = buf;
    }
    return info;
}

static bool GetTransitionMinutesForConfig(const MonitorControlConfig& cfg, const SYSTEMTIME& st, int& outDayM, int& outNightM, bool forEnergy = false) {
    int mode = forEnergy ? cfg.scheduleEnergyMode : cfg.scheduleMode;
    int dayHour = forEnergy ? cfg.scheduleEnergyDayHour : cfg.scheduleDayHour;
    int dayMinute = forEnergy ? cfg.scheduleEnergyDayMinute : cfg.scheduleDayMinute;
    int nightHour = forEnergy ? cfg.scheduleEnergyNightHour : cfg.scheduleNightHour;
    int nightMinute = forEnergy ? cfg.scheduleEnergyNightMinute : cfg.scheduleNightMinute;
    if (mode == 1) {
        outDayM = dayHour * 60 + dayMinute;
        outNightM = nightHour * 60 + nightMinute;
        return true;
    }
    if (mode == 2) {
        auto times = SolarCalculator::Calculate(cfg.scheduleLatitude, cfg.scheduleLongitude, st);
        if (times.hasSunrise && times.hasSunset) {
            outDayM = (times.sunriseHour * 60 + times.sunriseMinute + cfg.scheduleSunriseOffset) % 1440;
            if (outDayM < 0) outDayM += 1440;
            outNightM = (times.sunsetHour * 60 + times.sunsetMinute + cfg.scheduleSunsetOffset) % 1440;
            if (outNightM < 0) outNightM += 1440;
            return true;
        }
    }
    return false;
}

static bool EvaluateSchedulePoints(
    int mode,
    int dayHour, int dayMinute,
    int nightHour, int nightMinute,
    int dayBrightness, int nightBrightness,
    bool moreEnabled, int moreCount,
    const std::array<ScheduleSlot, 10>& extraSlots,
    double latitude, double longitude,
    int sunriseOffset, int sunsetOffset,
    int& outStateId, int& outBrightness)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    int nowM = st.wHour * 60 + st.wMinute;

    struct TransitionPoint {
        int minuteOfDay;
        int priority;
        int stateId;
        int brightness;
    };
    std::vector<TransitionPoint> points;
    points.reserve(12);

    if (mode == 1) {
        int dayM = dayHour * 60 + dayMinute;
        int nightM = nightHour * 60 + nightMinute;
        if (!moreEnabled && dayM == nightM) {
            return false;
        }
        points.push_back({ dayM, 0, 1, dayBrightness });
        points.push_back({ nightM, 1, 0, nightBrightness });
    } else if (mode == 2) {
        auto times = SolarCalculator::Calculate(latitude, longitude, st);
        if (!times.hasSunrise || !times.hasSunset) {
            if (!times.isPolarNight && !times.isPolarDay) {
                return false;
            }
            int baseState = times.isPolarNight ? 0 : 1;
            int baseB = times.isPolarNight ? nightBrightness : dayBrightness;
            if (!moreEnabled) {
                outStateId = baseState;
                outBrightness = baseB;
                return true;
            }
            points.push_back({ 0, 0, baseState, baseB });
        } else {
            int dayM = (times.sunriseHour * 60 + times.sunriseMinute + sunriseOffset) % 1440;
            if (dayM < 0) dayM += 1440;
            int nightM = (times.sunsetHour * 60 + times.sunsetMinute + sunsetOffset) % 1440;
            if (nightM < 0) nightM += 1440;
            if (!moreEnabled && dayM == nightM) {
                return false;
            }
            points.push_back({ dayM, 0, 1, dayBrightness });
            points.push_back({ nightM, 1, 0, nightBrightness });
        }
    } else {
        return false;
    }

    if (moreEnabled) {
        int extraCount = (std::clamp)(moreCount, 1, 10);
        for (int i = 0; i < extraCount; ++i) {
            const auto& slot = extraSlots[i];
            int m = (std::clamp)(slot.hour, 0, 23) * 60 + (std::clamp)(slot.minute, 0, 59);
            points.push_back({ m, 2 + i, 2 + i, slot.brightness });
        }
    }

    if (points.empty()) {
        return false;
    }

    const TransitionPoint* bestToday = nullptr;
    const TransitionPoint* bestOverall = &points[0];
    for (const auto& p : points) {
        if (p.minuteOfDay > bestOverall->minuteOfDay ||
            (p.minuteOfDay == bestOverall->minuteOfDay && p.priority > bestOverall->priority)) {
            bestOverall = &p;
        }
        if (p.minuteOfDay <= nowM) {
            if (!bestToday ||
                p.minuteOfDay > bestToday->minuteOfDay ||
                (p.minuteOfDay == bestToday->minuteOfDay && p.priority > bestToday->priority)) {
                bestToday = &p;
            }
        }
    }

    const TransitionPoint* active = bestToday ? bestToday : bestOverall;
    outStateId = active->stateId;
    outBrightness = active->brightness;
    return true;
}

static bool GetDesiredStateAndBrightnessForConfig(const MonitorControlConfig& cfg, int& outStateId, int& outBrightness, bool ignoreEnabled = false) {
    if (!ignoreEnabled && !cfg.scheduleEnabled) {
        return false;
    }
    return EvaluateSchedulePoints(
        cfg.scheduleMode,
        cfg.scheduleDayHour, cfg.scheduleDayMinute,
        cfg.scheduleNightHour, cfg.scheduleNightMinute,
        cfg.scheduleDayBrightness, cfg.scheduleNightBrightness,
        cfg.scheduleMoreEnabled, cfg.scheduleMoreCount,
        cfg.scheduleExtraSlots,
        cfg.scheduleLatitude, cfg.scheduleLongitude,
        cfg.scheduleSunriseOffset, cfg.scheduleSunsetOffset,
        outStateId, outBrightness);
}

static bool GetDesiredEnergyStateAndBrightnessForConfig(const MonitorControlConfig& cfg, int& outStateId, int& outBrightness) {
    return EvaluateSchedulePoints(
        cfg.scheduleEnergyMode,
        cfg.scheduleEnergyDayHour, cfg.scheduleEnergyDayMinute,
        cfg.scheduleEnergyNightHour, cfg.scheduleEnergyNightMinute,
        cfg.scheduleEnergyDayBrightness, cfg.scheduleEnergyNightBrightness,
        cfg.scheduleEnergyMoreEnabled, cfg.scheduleEnergyMoreCount,
        cfg.scheduleEnergyExtraSlots,
        cfg.scheduleLatitude, cfg.scheduleLongitude,
        cfg.scheduleSunriseOffset, cfg.scheduleSunsetOffset,
        outStateId, outBrightness);
}

static void ScheduleExactNextSecondIfImminent(const MonitorControlConfig& cfg, const SYSTEMTIME& st) {
    bool watchEnergySchedule = cfg.scheduleUseEnergyLevelsOnPowerRules &&
                               ((cfg.scheduleBatteryEnabled && cfg.scheduleBatteryRestoreMode == 2) ||
                                (cfg.scheduleEnergySaverEnabled && cfg.scheduleEnergySaverRestoreMode == 2));
    if ((!s_hWnd.load(std::memory_order_acquire) && !s_exactTimer) || (!cfg.scheduleEnabled && !watchEnergySchedule)) return;
    int nowM = st.wHour * 60 + st.wMinute;
    int nextM = (nowM + 1) % 1440;
    bool hit = false;

    if (cfg.scheduleEnabled) {
        int dayM = 0, nightM = 0;
        if (GetTransitionMinutesForConfig(cfg, st, dayM, nightM)) {
            if (nextM == dayM || nextM == nightM) {
                hit = true;
            }
        }
        if (!hit && cfg.scheduleMoreEnabled) {
            int extraCount = (std::clamp)(cfg.scheduleMoreCount, 1, 10);
            for (int i = 0; i < extraCount; ++i) {
                int m = (std::clamp)(cfg.scheduleExtraSlots[i].hour, 0, 23) * 60 +
                        (std::clamp)(cfg.scheduleExtraSlots[i].minute, 0, 59);
                if (nextM == m) {
                    hit = true;
                    break;
                }
            }
        }
    }
    if (!hit && watchEnergySchedule) {
        int eDayM = 0, eNightM = 0;
        if (GetTransitionMinutesForConfig(cfg, st, eDayM, eNightM, true)) {
            if (nextM == eDayM || nextM == eNightM) {
                hit = true;
            }
        }
        if (!hit && cfg.scheduleEnergyMoreEnabled) {
            int extraCount = (std::clamp)(cfg.scheduleEnergyMoreCount, 1, 10);
            for (int i = 0; i < extraCount; ++i) {
                int m = (std::clamp)(cfg.scheduleEnergyExtraSlots[i].hour, 0, 23) * 60 +
                        (std::clamp)(cfg.scheduleEnergyExtraSlots[i].minute, 0, 59);
                if (nextM == m) {
                    hit = true;
                    break;
                }
            }
        }
    }
    if (hit) {
        UINT ms = (UINT)((std::max)(1, 60 - (int)st.wSecond)) * 1000u + 50u;
        if (s_exactTimer) {
            s_exactTimer.Stop();
            s_exactTimer.Interval(std::chrono::milliseconds(ms));
            s_exactTimer.Start();
        }
    }
}

static int GetDayNightStateForConfig(const MonitorControlConfig& cfg, bool forEnergy = false);

static void ProcessGradualTransitions() {
    if (g_OverlayWindow.HasPendingChange() || g_FlyoutWindow.IsInteracting()) {
        return;
    }
    std::vector<std::pair<std::wstring, GradualTransition>> snapshot;
    {
        std::lock_guard<std::mutex> lock(s_gradualMutex);
        if (s_gradualTransitions.empty()) return;
        snapshot.assign(s_gradualTransitions.begin(), s_gradualTransitions.end());
    }
    ULONGLONG now = GetTickCount64();
    for (auto& [key, tr] : snapshot) {
        double progress = (tr.durationMs > 0)
            ? (std::clamp)(static_cast<double>(now - tr.startTick) / static_cast<double>(tr.durationMs), 0.0, 1.0)
            : 1.0;

        bool sentUpdate = false;
        int sentB = tr.lastSentBrightness;
        bool shouldUpdateTick = false;

        if (now - tr.lastSentTick + 1000ULL >= kMinGradualIntervalMs || progress >= 1.0) {
            shouldUpdateTick = true;
            int minB = 0, maxB = 100;
            g_MonitorManager.GetTargetBounds(tr.targetId, minB, maxB);
            int nextB = static_cast<int>(std::round(tr.startBrightness + (tr.targetBrightness - tr.startBrightness) * progress));
            nextB = (std::clamp)(nextB, minB, maxB);
            if (nextB != tr.lastSentBrightness) {
                struct GradualFlagGuard {
                    GradualFlagGuard() { s_applyingGradualStep.store(true, std::memory_order_release); }
                    ~GradualFlagGuard() { s_applyingGradualStep.store(false, std::memory_order_release); }
                } flagGuard;
                g_MonitorManager.SetMonitorBrightnessTarget(tr.targetId, nextB, true);
                if (tr.isMainTarget) {
                    g_TrayIcon.UpdateBrightness(nextB);
                    g_FlyoutWindow.SetBrightness(nextB, false);
                } else {
                    g_TrayIcon.UpdateBrightnessForTarget(tr.targetId, nextB);
                    g_FlyoutWindow.SetBrightnessForTarget(tr.targetId, nextB, false);
                }
                sentUpdate = true;
                sentB = nextB;
            }
        }

        std::lock_guard<std::mutex> lock(s_gradualMutex);
        auto it = s_gradualTransitions.find(key);
        if (it == s_gradualTransitions.end() || it->second.startTick != tr.startTick) {
            continue; // Cancelled or replaced while we were applying step
        }
        if (shouldUpdateTick) {
            it->second.lastSentTick = now;
        }
        if (sentUpdate) {
            it->second.lastSentBrightness = sentB;
        }
        if (progress >= 1.0) {
            s_gradualTransitions.erase(it);
        }
    }
}

void Tick() {
    if (!g_MonitorManager.IsDriverAvailable() || !g_MonitorManager.IsDisplayPoweredOn() ||
        g_MonitorManager.IsSessionLocked() || g_MonitorManager.IsRemoteSession()) {
        return;
    }
    if (g_OverlayWindow.HasPendingChange() || g_FlyoutWindow.IsInteracting()) {
        return;
    }
    s_initialMonitorsEvaluated = true;

    ProcessGradualTransitions();

    SYSTEMTIME st;
    GetLocalTime(&st);
    std::vector<std::pair<std::wstring, int>> osdTargets;

    // 1. Main Display / Sync Group
    const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
    if (!effMainId.empty()) {
        const auto mainCfg = g_Settings.GetEffectiveMonitorConfig(effMainId);
        int desired = -1;
        int rawTargetB = 0;
        if (!GetDesiredStateAndBrightnessForConfig(mainCfg, desired, rawTargetB)) {
            s_lastEvaluatedStates.erase(L"__SYNC__");
            ScheduleExactNextSecondIfImminent(mainCfg, st);
        } else {
            ScheduleExactNextSecondIfImminent(mainCfg, st);
            auto it = s_lastEvaluatedStates.find(L"__SYNC__");
            if (it == s_lastEvaluatedStates.end() || it->second != desired) {
                int minB = 0, maxB = 100;
                g_MonitorManager.GetTargetBounds(L"", minB, maxB);
                int targetB = (std::clamp)(rawTargetB, minB, maxB);
                auto pit = s_powerStates.find(L"__SYNC__");
                if (pit != s_powerStates.end() && (pit->second.activeByBattery || pit->second.activeByEnergySaver)) {
                    { std::lock_guard<std::mutex> lock(s_gradualMutex); s_gradualTransitions.erase(L"__SYNC__"); }
                    if (pit->second.activeByBattery) pit->second.preBatteryBrightness = targetB;
                    if (pit->second.activeByEnergySaver) pit->second.preEnergySaverBrightness = targetB;
                    PersistPrePowerBrightness(L"", pit->second.preBatteryBrightness, pit->second.preEnergySaverBrightness);
                } else {
                    int currentB = g_MonitorManager.GetTargetControlBrightness(L"");
                    bool isLiveTransition = (it != s_lastEvaluatedStates.end());
                    if (isLiveTransition && mainCfg.scheduleGradualEnabled && currentB != targetB) {
                        GradualTransition tr;
                        tr.targetId = L"";
                        tr.isMainTarget = true;
                        tr.startBrightness = (std::clamp)(currentB, minB, maxB);
                        tr.targetBrightness = targetB;
                        tr.lastSentBrightness = tr.startBrightness;
                        tr.startTick = GetTickCount64();
                        tr.durationMs = static_cast<ULONGLONG>((std::clamp)(mainCfg.scheduleGradualDurationMin, 1, 60)) * 60000ULL;
                        tr.lastSentTick = tr.startTick;
                        { std::lock_guard<std::mutex> lock(s_gradualMutex); s_gradualTransitions[L"__SYNC__"] = tr; }
                    } else {
                        { std::lock_guard<std::mutex> lock(s_gradualMutex); s_gradualTransitions.erase(L"__SYNC__"); }
                        bool showOsd = mainCfg.scheduleShowOsd && (currentB != targetB);
                        ApplyTargetBrightness(L"", targetB, showOsd, true, &osdTargets);
                    }
                }
                s_lastEvaluatedStates[L"__SYNC__"] = desired;
            }
        }
        auto pit = s_powerStates.find(L"__SYNC__");
        if (pit != s_powerStates.end() && (pit->second.activeByEnergySaver || pit->second.activeByBattery)) {
            bool govEnergy = pit->second.activeByEnergySaver;
            int govRestoreMode = govEnergy ? mainCfg.scheduleEnergySaverRestoreMode : mainCfg.scheduleBatteryRestoreMode;
            if (govRestoreMode == 2 && mainCfg.scheduleUseEnergyLevelsOnPowerRules) {
                int energyState = -1;
                int targetB = 0;
                if (GetDesiredEnergyStateAndBrightnessForConfig(mainCfg, energyState, targetB)) {
                    if (pit->second.lastSolarState != energyState) {
                        pit->second.lastSolarState = energyState;
                        int minB = 0, maxB = 100;
                        g_MonitorManager.GetTargetBounds(L"", minB, maxB);
                        targetB = (std::clamp)(targetB, minB, maxB);
                        pit->second.lastAppliedTargetBrightness = targetB;
                        int currentB = g_MonitorManager.GetTargetControlBrightness(L"");
                        if (mainCfg.scheduleGradualEnabled && currentB != targetB) {
                            GradualTransition tr;
                            tr.targetId = L"";
                            tr.isMainTarget = true;
                            tr.startBrightness = (std::clamp)(currentB, minB, maxB);
                            tr.targetBrightness = targetB;
                            tr.lastSentBrightness = tr.startBrightness;
                            tr.startTick = GetTickCount64();
                            tr.durationMs = static_cast<ULONGLONG>((std::clamp)(mainCfg.scheduleGradualDurationMin, 1, 60)) * 60000ULL;
                            tr.lastSentTick = tr.startTick;
                            { std::lock_guard<std::mutex> lock(s_gradualMutex); s_gradualTransitions[L"__SYNC__"] = tr; }
                        } else {
                            { std::lock_guard<std::mutex> lock(s_gradualMutex); s_gradualTransitions.erase(L"__SYNC__"); }
                            bool showOsd = (govEnergy ? mainCfg.scheduleEnergySaverShowOsd : mainCfg.scheduleBatteryShowOsd) && (currentB != targetB);
                            ApplyTargetBrightness(L"", targetB, showOsd, true, &osdTargets);
                        }
                    }
                }
            }
        }
    }

    // 2. Separate-mode non-main monitors
    for (const auto& mon : g_MonitorManager.GetMonitors()) {
        if (!effMainId.empty() && _wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0) {
            continue;
        }
        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
        if (!cfg || !cfg->enabled || cfg->controlMode != 1) {
            s_lastEvaluatedStates.erase(mon.id);
            continue;
        }
        int desired = -1;
        int rawTargetB = 0;
        if (!GetDesiredStateAndBrightnessForConfig(*cfg, desired, rawTargetB)) {
            s_lastEvaluatedStates.erase(mon.id);
            ScheduleExactNextSecondIfImminent(*cfg, st);
        } else {
            ScheduleExactNextSecondIfImminent(*cfg, st);
            auto it = s_lastEvaluatedStates.find(mon.id);
            if (it == s_lastEvaluatedStates.end() || it->second != desired) {
                int minB = 0, maxB = 100;
                g_MonitorManager.GetTargetBounds(mon.id, minB, maxB);
                int targetB = (std::clamp)(rawTargetB, minB, maxB);
                auto pit = s_powerStates.find(mon.id);
                if (pit != s_powerStates.end() && (pit->second.activeByBattery || pit->second.activeByEnergySaver)) {
                    { std::lock_guard<std::mutex> lock(s_gradualMutex); s_gradualTransitions.erase(mon.id); }
                    if (pit->second.activeByBattery) pit->second.preBatteryBrightness = targetB;
                    if (pit->second.activeByEnergySaver) pit->second.preEnergySaverBrightness = targetB;
                    PersistPrePowerBrightness(mon.id, pit->second.preBatteryBrightness, pit->second.preEnergySaverBrightness);
                } else {
                    int currentB = g_MonitorManager.GetTargetControlBrightness(mon.id);
                    bool isLiveTransition = (it != s_lastEvaluatedStates.end());
                    if (isLiveTransition && cfg->scheduleGradualEnabled && currentB != targetB) {
                        GradualTransition tr;
                        tr.targetId = mon.id;
                        tr.isMainTarget = false;
                        tr.startBrightness = (std::clamp)(currentB, minB, maxB);
                        tr.targetBrightness = targetB;
                        tr.lastSentBrightness = tr.startBrightness;
                        tr.startTick = GetTickCount64();
                        tr.durationMs = static_cast<ULONGLONG>((std::clamp)(cfg->scheduleGradualDurationMin, 1, 60)) * 60000ULL;
                        tr.lastSentTick = tr.startTick;
                        { std::lock_guard<std::mutex> lock(s_gradualMutex); s_gradualTransitions[mon.id] = tr; }
                    } else {
                        { std::lock_guard<std::mutex> lock(s_gradualMutex); s_gradualTransitions.erase(mon.id); }
                        bool showOsd = cfg->scheduleShowOsd && (currentB != targetB);
                        ApplyTargetBrightness(mon.id, targetB, showOsd, false, &osdTargets);
                    }
                }
                s_lastEvaluatedStates[mon.id] = desired;
            }
        }
        auto pit = s_powerStates.find(mon.id);
        if (pit != s_powerStates.end() && (pit->second.activeByEnergySaver || pit->second.activeByBattery)) {
            bool govEnergy = pit->second.activeByEnergySaver;
            int govRestoreMode = govEnergy ? cfg->scheduleEnergySaverRestoreMode : cfg->scheduleBatteryRestoreMode;
            if (govRestoreMode == 2 && cfg->scheduleUseEnergyLevelsOnPowerRules) {
                int energyState = -1;
                int targetB = 0;
                if (GetDesiredEnergyStateAndBrightnessForConfig(*cfg, energyState, targetB)) {
                    if (pit->second.lastSolarState != energyState) {
                        pit->second.lastSolarState = energyState;
                        int minB = 0, maxB = 100;
                        g_MonitorManager.GetTargetBounds(mon.id, minB, maxB);
                        targetB = (std::clamp)(targetB, minB, maxB);
                        pit->second.lastAppliedTargetBrightness = targetB;
                        int currentB = g_MonitorManager.GetTargetControlBrightness(mon.id);
                        if (cfg->scheduleGradualEnabled && currentB != targetB) {
                            GradualTransition tr;
                            tr.targetId = mon.id;
                            tr.isMainTarget = false;
                            tr.startBrightness = (std::clamp)(currentB, minB, maxB);
                            tr.targetBrightness = targetB;
                            tr.lastSentBrightness = tr.startBrightness;
                            tr.startTick = GetTickCount64();
                            tr.durationMs = static_cast<ULONGLONG>((std::clamp)(cfg->scheduleGradualDurationMin, 1, 60)) * 60000ULL;
                            tr.lastSentTick = tr.startTick;
                            { std::lock_guard<std::mutex> lock(s_gradualMutex); s_gradualTransitions[mon.id] = tr; }
                        } else {
                            { std::lock_guard<std::mutex> lock(s_gradualMutex); s_gradualTransitions.erase(mon.id); }
                            bool showOsd = (govEnergy ? cfg->scheduleEnergySaverShowOsd : cfg->scheduleBatteryShowOsd) && (currentB != targetB);
                            ApplyTargetBrightness(mon.id, targetB, showOsd, false, &osdTargets);
                        }
                    }
                }
            }
        }
    }

    if (!osdTargets.empty()) {
        g_OverlayWindow.ShowBatchOsd(osdTargets);
    }
}

void Refresh() {
    s_lastEvaluatedStates.clear();
    {
        std::lock_guard<std::mutex> lock(s_gradualMutex);
        s_gradualTransitions.clear();
    }
    Tick();
}

void CancelGradualTransition(const std::wstring& targetId) {
    bool isSyncTarget = targetId.empty() || _wcsicmp(targetId.c_str(), L"__SYNC__") == 0;
    if (!isSyncTarget) {
        const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
        isSyncTarget = (!effMainId.empty() && _wcsicmp(targetId.c_str(), effMainId.c_str()) == 0);
    }
    std::lock_guard<std::mutex> lock(s_gradualMutex);
    if (s_gradualTransitions.empty()) return;
    if (isSyncTarget) {
        s_gradualTransitions.erase(L"__SYNC__");
        return;
    }
    for (auto it = s_gradualTransitions.begin(); it != s_gradualTransitions.end(); ++it) {
        if (_wcsicmp(it->first.c_str(), targetId.c_str()) == 0) {
            s_gradualTransitions.erase(it);
            return;
        }
    }
}

bool IsApplyingGradualStep() {
    return s_applyingGradualStep.load(std::memory_order_acquire);
}

static int GetDayNightStateForConfig(const MonitorControlConfig& cfg, bool forEnergy) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    int nowM = st.wHour * 60 + st.wMinute;

    int mode = forEnergy ? cfg.scheduleEnergyMode : cfg.scheduleMode;
    int dayHour = forEnergy ? cfg.scheduleEnergyDayHour : cfg.scheduleDayHour;
    int dayMinute = forEnergy ? cfg.scheduleEnergyDayMinute : cfg.scheduleDayMinute;
    int nightHour = forEnergy ? cfg.scheduleEnergyNightHour : cfg.scheduleNightHour;
    int nightMinute = forEnergy ? cfg.scheduleEnergyNightMinute : cfg.scheduleNightMinute;

    int dayM = 0;
    int nightM = 0;
    if (mode == 2) {
        auto times = SolarCalculator::Calculate(cfg.scheduleLatitude, cfg.scheduleLongitude, st);
        if (!times.hasSunrise || !times.hasSunset) {
            if (times.isPolarNight) return 0;
            if (times.isPolarDay) return 1;
            return -1;
        }
        dayM = (times.sunriseHour * 60 + times.sunriseMinute + cfg.scheduleSunriseOffset) % 1440;
        if (dayM < 0) dayM += 1440;
        nightM = (times.sunsetHour * 60 + times.sunsetMinute + cfg.scheduleSunsetOffset) % 1440;
        if (nightM < 0) nightM += 1440;
    } else {
        dayM = dayHour * 60 + dayMinute;
        nightM = nightHour * 60 + nightMinute;
    }

    if (dayM < nightM) {
        return (nowM >= dayM && nowM < nightM) ? 1 : 0;
    } else if (nightM < dayM) {
        return (nowM >= nightM && nowM < dayM) ? 0 : 1;
    }
    return -1;
}

static int ResolveTargetBrightness(const MonitorControlConfig& cfg, int restoreMode, int defaultB) {
    if (restoreMode == 2 && cfg.scheduleUseEnergyLevelsOnPowerRules) {
        int stateId = -1;
        int scheduledB = 0;
        if (GetDesiredEnergyStateAndBrightnessForConfig(cfg, stateId, scheduledB)) {
            return scheduledB;
        }
        int state = GetDayNightStateForConfig(cfg, true);
        if (state == 1) return cfg.scheduleEnergyDayBrightness;
        if (state == 0) return cfg.scheduleEnergyNightBrightness;
    }
    return defaultB;
}

static int ResolveRestoreBrightness(const MonitorControlConfig& cfg, int restoreMode, int customB, int preSwitchB, int curB) {
    if (restoreMode == 1) {
        return customB;
    }
    if (restoreMode == 2) {
        int stateId = -1;
        int scheduledB = 0;
        if (GetDesiredStateAndBrightnessForConfig(cfg, stateId, scheduledB, true)) {
            return scheduledB;
        }
        int state = GetDayNightStateForConfig(cfg);
        if (state == 1) return cfg.scheduleDayBrightness;
        if (state == 0) return cfg.scheduleNightBrightness;
    }
    return (preSwitchB >= 0) ? preSwitchB : curB;
}

static void CheckPowerRulesForTarget(const std::wstring& targetId, const std::wstring& stateKey, const MonitorControlConfig& cfg,
                                     bool onBattery, bool energySaver, bool triggeredByToggleChange, bool allowOsd, bool isMainTarget,
                                     std::vector<std::pair<std::wstring, int>>& osdTargets) {
    PowerRuleState& st = s_powerStates[stateKey];

    bool batteryActive = cfg.scheduleBatteryEnabled && onBattery;
    bool energyActive = cfg.scheduleEnergySaverEnabled && energySaver;

    if (!st.initialized) {
        if (batteryActive && cfg.preBatteryBrightness >= 0) {
            st.preBatteryBrightness = cfg.preBatteryBrightness;
            st.activeByBattery = true;
        }
        if (energyActive && cfg.preEnergySaverBrightness >= 0) {
            st.preEnergySaverBrightness = cfg.preEnergySaverBrightness;
            st.activeByEnergySaver = true;
        }
        if ((!batteryActive && cfg.preBatteryBrightness >= 0) ||
            (!energyActive && cfg.preEnergySaverBrightness >= 0)) {
            PersistPrePowerBrightness(
                targetId,
                batteryActive ? st.preBatteryBrightness : -1,
                energyActive ? st.preEnergySaverBrightness : -1);
        }
    }

    bool batteryJustActivated = batteryActive && (!st.initialized || !st.lastOnBattery || (triggeredByToggleChange && !st.activeByBattery));
    bool energyJustActivated = energyActive && (!st.initialized || !st.lastEnergySaver || (triggeredByToggleChange && !st.activeByEnergySaver));

    bool batteryReleased = (st.initialized && !onBattery && st.lastOnBattery && cfg.scheduleBatteryEnabled) ||
                           (triggeredByToggleChange && !cfg.scheduleBatteryEnabled && st.activeByBattery);
    bool energyReleased = (st.initialized && !energySaver && st.lastEnergySaver && cfg.scheduleEnergySaverEnabled) ||
                          (triggeredByToggleChange && !cfg.scheduleEnergySaverEnabled && st.activeByEnergySaver);

    st.lastOnBattery = onBattery;
    st.lastEnergySaver = energySaver;
    st.initialized = true;

    bool showBatteryOsd = allowOsd && cfg.scheduleBatteryShowOsd;
    bool showEnergyOsd = allowOsd && cfg.scheduleEnergySaverShowOsd;
    int curB = g_MonitorManager.GetTargetControlBrightness(targetId);

    if (batteryJustActivated && !st.activeByBattery) {
        st.preBatteryBrightness = (st.activeByEnergySaver && st.preEnergySaverBrightness >= 0) ? st.preEnergySaverBrightness : curB;
        st.activeByBattery = true;
    }
    if (energyJustActivated && !st.activeByEnergySaver) {
        st.preEnergySaverBrightness = (st.activeByBattery && st.preBatteryBrightness >= 0) ? st.preBatteryBrightness : curB;
        st.activeByEnergySaver = true;
    }

    int energyTargetB = ResolveTargetBrightness(cfg, cfg.scheduleEnergySaverRestoreMode, cfg.scheduleEnergySaverBrightness);
    int batteryTargetB = ResolveTargetBrightness(cfg, cfg.scheduleBatteryRestoreMode, cfg.scheduleBatteryBrightness);
    int minB = 0, maxB = 100;
    g_MonitorManager.GetTargetBounds(targetId, minB, maxB);
    energyTargetB = (std::clamp)(energyTargetB, minB, maxB);
    batteryTargetB = (std::clamp)(batteryTargetB, minB, maxB);
    if (cfg.scheduleUseEnergyLevelsOnPowerRules &&
        (cfg.scheduleBatteryRestoreMode == 2 || cfg.scheduleEnergySaverRestoreMode == 2)) {
        if (energyJustActivated || batteryJustActivated || triggeredByToggleChange || st.lastSolarState == -1) {
            int energyState = -1;
            int dummyB = 0;
            if (GetDesiredEnergyStateAndBrightnessForConfig(cfg, energyState, dummyB)) {
                st.lastSolarState = energyState;
            } else {
                st.lastSolarState = GetDayNightStateForConfig(cfg, true);
            }
        }
    } else {
        st.lastSolarState = -1;
    }

    if (batteryReleased && st.activeByBattery && energyJustActivated) {
        st.activeByBattery = false;
        st.preBatteryBrightness = -1;
    }
    if (energyReleased && st.activeByEnergySaver && batteryJustActivated) {
        st.activeByEnergySaver = false;
        st.preEnergySaverBrightness = -1;
    }

    if (energyJustActivated) {
        st.lastAppliedTargetBrightness = energyTargetB;
        PersistPrePowerBrightness(targetId, st.preBatteryBrightness, st.preEnergySaverBrightness);
        ApplyTargetBrightness(targetId, energyTargetB, showEnergyOsd, isMainTarget, &osdTargets);
        return;
    }
    if (batteryJustActivated) {
        if (!energyActive) {
            st.lastAppliedTargetBrightness = batteryTargetB;
            PersistPrePowerBrightness(targetId, st.preBatteryBrightness, st.preEnergySaverBrightness);
            ApplyTargetBrightness(targetId, batteryTargetB, showBatteryOsd, isMainTarget, &osdTargets);
            return;
        }
        PersistPrePowerBrightness(targetId, st.preBatteryBrightness, st.preEnergySaverBrightness);
        return;
    }

    // If user adjusted the active rule's brightness/mode while already in battery/energy saver state,
    // apply the new target; skip re-applying when only the other (inactive) rule was toggled so manual
    // brightness adjustments are preserved.
    if (triggeredByToggleChange && (energyActive || batteryActive)) {
        if (energyReleased && st.activeByEnergySaver) {
            st.activeByEnergySaver = false;
            st.preEnergySaverBrightness = -1;
        }
        if (batteryReleased && st.activeByBattery) {
            st.activeByBattery = false;
            st.preBatteryBrightness = -1;
        }
        PersistPrePowerBrightness(targetId, st.preBatteryBrightness, st.preEnergySaverBrightness);
        int targetB = energyActive ? energyTargetB : batteryTargetB;
        if (st.lastAppliedTargetBrightness != targetB) {
            bool useOsd = energyActive ? showEnergyOsd : showBatteryOsd;
            st.lastAppliedTargetBrightness = targetB;
            ApplyTargetBrightness(targetId, targetB, useOsd, isMainTarget, &osdTargets);
        }
        return;
    }

    if (energyReleased && st.activeByEnergySaver) {
        st.activeByEnergySaver = false;
        int restoredB = ResolveRestoreBrightness(
            cfg,
            cfg.scheduleEnergySaverRestoreMode,
            cfg.scheduleEnergySaverRestoreBrightness,
            st.preEnergySaverBrightness,
            curB);
        st.preEnergySaverBrightness = -1;
        PersistPrePowerBrightness(targetId, st.preBatteryBrightness, st.preEnergySaverBrightness);

        if (batteryActive) {
            // Battery rule is still active: keep battery brightness (unless battery was also released
            // or the user manually adjusted brightness away from the Energy Saver target)
            if (!batteryReleased) {
                if (curB == energyTargetB) {
                    st.lastAppliedTargetBrightness = batteryTargetB;
                    ApplyTargetBrightness(targetId, batteryTargetB, showBatteryOsd, isMainTarget, &osdTargets);
                } else {
                    st.lastAppliedTargetBrightness = -1;
                }
                return;
            }
        } else if (!(batteryReleased && st.activeByBattery)) {
            st.lastAppliedTargetBrightness = -1;
            ApplyTargetBrightness(targetId, restoredB, showEnergyOsd, isMainTarget, &osdTargets);
        }
    }

    if (batteryReleased && st.activeByBattery) {
        st.activeByBattery = false;
        int restoredB = ResolveRestoreBrightness(
            cfg,
            cfg.scheduleBatteryRestoreMode,
            cfg.scheduleBatteryRestoreBrightness,
            st.preBatteryBrightness,
            curB);
        st.preBatteryBrightness = -1;
        PersistPrePowerBrightness(targetId, st.preBatteryBrightness, st.preEnergySaverBrightness);

        if (!energyActive) {
            st.lastAppliedTargetBrightness = -1;
            ApplyTargetBrightness(targetId, restoredB, showBatteryOsd, isMainTarget, &osdTargets);
        }
    }
}

void CheckPowerRules(bool triggeredByToggleChange, bool allowOsd) {
    if (!g_MonitorManager.IsDriverAvailable() || !g_MonitorManager.IsDisplayPoweredOn() ||
        g_MonitorManager.IsSessionLocked() || g_MonitorManager.IsRemoteSession()) {
        return;
    }

    bool onBattery = IsOnBatteryOnly();
    bool energySaver = IsEnergySaverEnabled();
    std::vector<std::pair<std::wstring, int>> osdTargets;

    const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
    if (!effMainId.empty()) {
        const auto mainCfg = g_Settings.GetEffectiveMonitorConfig(effMainId);
        CheckPowerRulesForTarget(L"", L"__SYNC__", mainCfg, onBattery, energySaver, triggeredByToggleChange, allowOsd, true, osdTargets);
    }

    for (const auto& mon : g_MonitorManager.GetMonitors()) {
        if (!effMainId.empty() && _wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0) {
            continue;
        }
        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
        if (!cfg || !cfg->enabled || cfg->controlMode != 1) {
            s_powerStates.erase(mon.id);
            continue;
        }
        CheckPowerRulesForTarget(mon.id, mon.id, *cfg, onBattery, energySaver, triggeredByToggleChange, allowOsd, false, osdTargets);
    }

    if (!osdTargets.empty()) {
        g_OverlayWindow.ShowBatchOsd(osdTargets);
    }
}

void OnPowerResume() {
    s_hasAcDcOverride = false;
    CheckPowerRules(false, true);
    Refresh();
}

void OnAcDcBroadcast(bool onBattery, bool allowOsd, bool applyNow) {
    s_hasAcDcOverride = true;
    s_acDcOverride = onBattery;
    if (applyNow) {
        CheckPowerRules(false, allowOsd);
    }
}

} // namespace ScheduleManager
