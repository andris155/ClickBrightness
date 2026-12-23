#pragma once
#include <windows.h>
#include <string>
#include <utility>
#include <vector>

class OverlayWindow
{
public:
    OverlayWindow() = default;
    ~OverlayWindow();

    bool Create();
    void TriggerBrightnessDelta(int delta, bool showOsd = true);
    void TriggerBrightnessSet(int target, bool showOsd = true);
    void TriggerBrightnessDeltaForTarget(const std::wstring& targetMonitorId, int delta, bool showOsd = true);
    void TriggerTrayWheelForTarget(const std::wstring& targetMonitorId, int delta, int showOsdOverride = -1);
    void TriggerBrightnessSetForTarget(const std::wstring& targetMonitorId, int target, bool showOsd = true);
    void ShowBatchOsd(const std::vector<std::pair<std::wstring, int>>& targets);
    void ApplyPendingBrightness();
    void CancelPendingChangeForTarget(const std::wstring& targetMonitorId);
    bool HasPendingChange() const;
    void OnThemeChanged();
    void Hide();
    void Destroy();
    void ResetGraphicsResources();
    void RefreshOnDisplayChange();
};

extern OverlayWindow g_OverlayWindow;
