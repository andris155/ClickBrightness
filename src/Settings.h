#pragma once

#include <windows.h>
#include <array>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <optional>

struct ScheduleSlot {
    int hour = 12;
    int minute = 0;
    int brightness = 50;
};

struct MonitorControlConfig {
    bool enabled = true;
    std::wstring customName;
    int controlMode = 0; // 0 = Sync, 1 = Separate
    int offset = 0;      // -100 to +100 relative to Main Display when Sync
    int minBrightnessPct = 0;   // 0 to 100 minimum allowed brightness percentage
    int maxBrightnessPct = 100; // 0 to 100 maximum allowed brightness percentage
    bool syncOverscrollMax = true;     // Allow overscrolling when a synced display is already at its maximum limit
    bool syncOverscrollMin = true;     // Allow overscrolling when a synced display is already at its minimum limit
    bool forceLowLevelVcp10 = false;   // Force low-level VCP 0x10 instead of high-level Dxva2 brightness APIs
    bool blockDdcCi = false;           // Skip all DDC/CI probing and commands for this display model
    bool preferDdcOverHdr = false;     // Use DDC/CI brightness instead of Windows HDR SDR white level

    // Shortcuts (without timings)
    bool hotkeyAdjustEnabled = false;
    bool hotkeyAdjustShowOsd = true;
    UINT hotkeyUpMods = 0;
    UINT hotkeyUpKey = VK_F14;
    UINT hotkeyDownMods = 0;
    UINT hotkeyDownKey = VK_F13;

    bool hotkeyPresetsEnabled = false;
    bool hotkeyPresetsShowOsd = true;
    UINT hotkeyPreset1Mods = 0;
    UINT hotkeyPreset1Key = VK_F15;
    int hotkeyPreset1Brightness = 30;
    UINT hotkeyPreset2Mods = 0;
    UINT hotkeyPreset2Key = VK_F16;
    int hotkeyPreset2Brightness = 80;

    bool hotkeyPresetToggleEnabled = false;
    bool hotkeyPresetToggleShowOsd = true;
    UINT hotkeyPresetToggleMods = 0;
    UINT hotkeyPresetToggleKey = VK_F17;
    int hotkeyPresetToggle1Brightness = 30;
    int hotkeyPresetToggle2Brightness = 80;
    int hotkeyStep = 5;

    // OSD (without theme/timings)
    bool overlayUseWindowsAccent = true;
    COLORREF overlayAccentColor = RGB(0, 120, 212);
    bool overlayUseDualColors = false;
    COLORREF overlayAccentColorDark = RGB(96, 205, 255);

    // Tray (without timings)
    int trayPercentageMode = 0; // 0 = Follow Windows, 1 = Colored, 2 = Disabled, 3 = Hide, 4 = Custom
    COLORREF trayIconColor = RGB(0, 120, 212);
    bool trayIconUseDualColors = false;
    COLORREF trayIconColorDark = RGB(96, 205, 255);
    bool trayIconUseDualCustomIcons = false;
    std::wstring trayCustomIcon = L"preset:sun-blue";
    std::wstring trayCustomIconDark = L"preset:sun-green";
    std::wstring trayFont = L"Segoe UI Variable Text";
    int trayFontWeight = 375;
    int trayFontSize = 102;
    int trayFontSize100 = 63;
    float trayYOffset = -0.5f;
    bool trayYOffsetUseComma = false;

    bool trayWheelEnabled = false;
    int trayWheelStep = 5;
    bool trayWheelShowOsd = true;

    bool trayMainWheelEnabled = false;
    UINT trayMainWheelKey = 0;
    UINT trayMainWheelMods = 0;
    int trayMainWheelStep = 5;
    bool trayMainWheelShowOsd = true;

    bool trayMiddleClickEnabled = false;
    bool trayMiddleClickShowOsd = true;
    int trayMiddleClickBrightness = 50;

    // Flyout (without timings/keyboard toggle)
    bool flyoutUseWindowsAccent = true;
    COLORREF flyoutAccentColor = RGB(0, 120, 212);
    bool flyoutUseDualColors = false;
    COLORREF flyoutAccentColorDark = RGB(96, 205, 255);
    bool flyoutScrollEnabled = true;
    int flyoutScrollStep = 5;

    // Schedule
    bool scheduleEnabled = false;       // Automatic schedule on/off
    int scheduleMode = 1;               // 1 = Custom Time, 2 = Sunrise / Sunset
    int scheduleSunSource = 0;          // 0 = Location service, 1 = Geographic coordinates
    int scheduleDayHour = 7;
    int scheduleDayMinute = 0;
    int scheduleNightHour = 20;
    int scheduleNightMinute = 0;
    int scheduleDayBrightness = 80;
    int scheduleNightBrightness = 30;
    double scheduleLatitude = 47.4979;  // Default: Budapest
    double scheduleLongitude = 19.0402;
    int scheduleSunriseOffset = 0;      // -180 to +180 min
    int scheduleSunsetOffset = 0;       // -180 to +180 min
    bool scheduleShowOsd = true;
    bool scheduleGradualEnabled = false;
    int scheduleGradualDurationMin = 15; // 1 to 60 minutes (rate-limited >= 15s/step)
    bool scheduleMoreEnabled = false;
    int scheduleMoreCount = 1;          // 1 to 10
    std::array<ScheduleSlot, 10> scheduleExtraSlots{};
    bool scheduleBatteryEnabled = false;
    bool scheduleBatteryShowOsd = true;
    int scheduleBatteryBrightness = 30;
    int scheduleBatteryRestoreMode = 0;       // 0 = Restore previous brightness, 1 = Custom, 2 = Custom (time)
    int scheduleBatteryRestoreBrightness = 70;
    bool scheduleEnergySaverEnabled = false;
    bool scheduleEnergySaverShowOsd = true;
    int scheduleEnergySaverBrightness = 30;
    int scheduleEnergySaverRestoreMode = 0;   // 0 = Restore previous brightness, 1 = Custom, 2 = Custom (time)
    int scheduleEnergySaverRestoreBrightness = 70;
    int scheduleEnergyMode = 1;               // 1 = Custom Time Schedule, 2 = Sunrise / Sunset Sync
    int scheduleEnergyDayBrightness = 30;
    int scheduleEnergyNightBrightness = 20;
    int scheduleEnergyDayHour = 7;
    int scheduleEnergyDayMinute = 0;
    int scheduleEnergyNightHour = 19;
    int scheduleEnergyNightMinute = 0;
    bool scheduleEnergyMoreEnabled = false;
    int scheduleEnergyMoreCount = 1;          // 1 to 10
    std::array<ScheduleSlot, 10> scheduleEnergyExtraSlots{};
    bool scheduleUseEnergyLevelsOnPowerRules = false;

    int cachedBrightness = 45;
    int preBatteryBrightness = -1;
    int preEnergySaverBrightness = -1;
};

struct AppSettings {
    // Hotkey Stepping (Up/Down) Enabled
    bool hotkeyAdjustEnabled = false;  // Default: OFF
    bool hotkeyAdjustShowOsd = true;   // Default: ON (Show OSD banner on increase/decrease)

    // Hotkey Up
    UINT hotkeyUpMods = 0;             // 0 = none, MOD_CONTROL, MOD_ALT, etc.
    UINT hotkeyUpKey = VK_F14;         // Default F14
    
    // Hotkey Down
    UINT hotkeyDownMods = 0;           // 0 = none
    UINT hotkeyDownKey = VK_F13;       // Default F13

    // Hotkey Presets Enabled
    bool hotkeyPresetsEnabled = false; // Default: OFF
    bool hotkeyPresetsShowOsd = true;  // Default: ON (Show OSD banner on preset shortcuts)

    // Hotkey Presets
    UINT hotkeyPreset1Mods = 0;        // 0 = none
    UINT hotkeyPreset1Key = VK_F15;    // Default F15
    int hotkeyPreset1Brightness = 30;  // Default: 30%

    UINT hotkeyPreset2Mods = 0;        // 0 = none
    UINT hotkeyPreset2Key = VK_F16;    // Default F16
    int hotkeyPreset2Brightness = 80;  // Default: 80%

    // Hotkey Preset Toggle Enabled
    bool hotkeyPresetToggleEnabled = false; // Default: OFF
    bool hotkeyPresetToggleShowOsd = true;  // Default: ON (Show OSD banner on preset toggle shortcut)

    // Hotkey Preset Toggle
    UINT hotkeyPresetToggleMods = 0;        // 0 = none
    UINT hotkeyPresetToggleKey = VK_F17;    // Default F17
    int hotkeyPresetToggle1Brightness = 30; // Default: 30%
    int hotkeyPresetToggle2Brightness = 80; // Default: 80%

    // Hotkey Step
    int hotkeyStep = 5;                // Default 5%

    // Hotkey Debounce / Delay
    bool hotkeyDelayEnabled = true;    // Default: ON
    int hotkeyDelayMs = 1000;          // Default: 1000 ms (1 second)
    bool disableWmiDelayLimits = false; // Default: OFF (bypass debounce delays for WMI-only targets)
    bool disableHdrDelayLimits = false; // Default: OFF (bypass debounce delays for HDR SDR white level targets)

    // Hotkey Continuous Repeat / Hold Interval (throttle)
    int hotkeyRepeatIntervalMs = 90;   // Default: 90 ms (~11 steps/sec, ~1.8s for 0-100% with step=5)

    // Tray Appearance
    int trayPercentageMode = 0;                        // 0 = Follow Windows, 1 = Colored, 2 = Disabled, 3 = Hide, 4 = Custom
    COLORREF trayIconColor = RGB(0, 120, 212);         // Default: #0078D4 (used when trayPercentageMode == 1)
    bool trayIconUseDualColors = false;                // Default: OFF (Separate color for dark taskbar)
    COLORREF trayIconColorDark = RGB(96, 205, 255);    // Default: #60CDFF (used on dark taskbar when dual colors ON)
    bool trayIconUseDualCustomIcons = false;           // Default: OFF (Separate custom icon for dark taskbar)
    std::wstring trayCustomIcon = L"preset:sun-blue";  // Default: sun-blue.ico
    std::wstring trayCustomIconDark = L"preset:sun-green"; // Default dark: sun-green.ico
    std::wstring trayFont = L"Segoe UI Variable Text"; // Default font: Segoe UI Variable Text
    int trayFontWeight = 375;                          // Default: 375
    int trayFontSize = 102;                            // Default: 102% (1-2 digits)
    int trayFontSize100 = 63;                          // Default: 63% (3 digits / 100)
    float trayYOffset = -0.5f;                         // Default: -0.5 (px vertical offset, auto-scales with DPI)
    bool trayYOffsetUseComma = false;                  // True if decimal comma format preferred (e.g. 1,5)

    // Tray Mouse Wheel Scrolling
    bool trayWheelEnabled = false;                     // Default: OFF
    int trayWheelStep = 5;                             // Default: 5%
    bool trayWheelShowOsd = true;                      // Default: ON (Show OSD banner when scrolling)
    bool trayMainWheelEnabled = false;                 // Default: OFF (Scroll on main tray with key)
    UINT trayMainWheelKey = 0;                         // VK code required while scrolling on main tray
    UINT trayMainWheelMods = 0;                        // Modifier mask required while scrolling on main tray
    int trayMainWheelStep = 5;                         // Default: 5%
    bool trayMainWheelShowOsd = true;                  // Default: ON
    bool trayWheelDelayEnabled = true;                 // Default: ON
    int trayWheelDelayMs = 1000;                       // Default: 1000 ms (1 second)

    // Tray Middle-Click Quick Action
    bool trayMiddleClickEnabled = false;               // Default: OFF
    bool trayMiddleClickShowOsd = true;                // Default: ON (Show OSD banner on middle-click)
    int trayMiddleClickBrightness = 50;                // Default: 50%

    // App Theme (0 = Follow Windows (app), 1 = Dark, 2 = Light)
    int appTheme = 0;

    // Transparency Effects (Mica & Acrylic Backdrops)
    bool transparencyEnabled = true;   // Default: ON

    // Display Language ("default" = Windows display language, or "en-US", etc.)
    std::wstring language = L"default";

    // Settings Window Placement
    bool settingsWindowHasPlacement = false;
    int settingsWindowX = 0;
    int settingsWindowY = 0;
    int settingsWindowWidth = 0;
    int settingsWindowHeight = 0;
    bool settingsWindowMaximized = false;

    // Multi-Monitor Sync & Separate Configuration
    std::wstring mainMonitorId;
    bool showSeparateInMultiFlyout = true;     // Default: ON
    bool disableTurnedOffControl = false;      // Default: OFF
    std::map<std::wstring, MonitorControlConfig> monitorConfigs;

    // Schedule (active customization mirror)
    bool scheduleEnabled = false;
    int scheduleMode = 1;
    int scheduleSunSource = 0;
    int scheduleDayHour = 7;
    int scheduleDayMinute = 0;
    int scheduleNightHour = 20;
    int scheduleNightMinute = 0;
    int scheduleDayBrightness = 80;
    int scheduleNightBrightness = 30;
    double scheduleLatitude = 47.4979;
    double scheduleLongitude = 19.0402;
    int scheduleSunriseOffset = 0;
    int scheduleSunsetOffset = 0;
    bool scheduleShowOsd = true;
    bool scheduleGradualEnabled = false;
    int scheduleGradualDurationMin = 15;
    bool scheduleMoreEnabled = false;
    int scheduleMoreCount = 1;          // 1 to 10
    std::array<ScheduleSlot, 10> scheduleExtraSlots{};
    bool scheduleBatteryEnabled = false;
    bool scheduleBatteryShowOsd = true;
    int scheduleBatteryBrightness = 30;
    int scheduleBatteryRestoreMode = 0;
    int scheduleBatteryRestoreBrightness = 70;
    bool scheduleEnergySaverEnabled = false;
    bool scheduleEnergySaverShowOsd = true;
    int scheduleEnergySaverBrightness = 30;
    int scheduleEnergySaverRestoreMode = 0;
    int scheduleEnergySaverRestoreBrightness = 70;
    int scheduleEnergyMode = 1;
    int scheduleEnergyDayBrightness = 30;
    int scheduleEnergyNightBrightness = 20;
    int scheduleEnergyDayHour = 7;
    int scheduleEnergyDayMinute = 0;
    int scheduleEnergyNightHour = 19;
    int scheduleEnergyNightMinute = 0;
    bool scheduleEnergyMoreEnabled = false;
    int scheduleEnergyMoreCount = 1;
    std::array<ScheduleSlot, 10> scheduleEnergyExtraSlots{};
    bool scheduleUseEnergyLevelsOnPowerRules = false;

    // OSD & Tray Menu Theme (0 = Follow Windows (system), 1 = Dark, 2 = Light)
    int overlayTheme = 0;
    int overlayTimeoutMs = 2000;             // Default: 2000 ms (2 seconds)
    bool osdSuppressOnDnd = false;           // Default: OFF (Suppress OSD when Do Not Disturb is active)
    bool osdShowAnimation = true;            // Default: ON (Enable OSD slide show/hide animation)
    bool osdAnimateIcon = true;              // Default: ON (Animate OSD sun icon and bar; OFF uses static E706 icon)
    bool osdAboveWindowsOsd = false;         // Default: OFF (Show OSD above the default Windows 11 OSD location)
    bool overlayUseWindowsAccent = true;     // Default: Use Windows accent color
    COLORREF overlayAccentColor = RGB(0, 120, 212); // Default: #0078D4
    bool overlayUseDualColors = false;
    COLORREF overlayAccentColorDark = RGB(96, 205, 255); // Default: #60CDFF

    // Flyout Settings - Accent Color & Debounce
    bool flyoutUseWindowsAccent = true;      // Default: Use Windows accent color
    COLORREF flyoutAccentColor = RGB(0, 120, 212);  // Default: #0078D4
    bool flyoutUseDualColors = false;
    COLORREF flyoutAccentColorDark = RGB(96, 205, 255); // Default: #60CDFF
    bool flyoutScrollEnabled = true;         // Default: ON
    int flyoutScrollStep = 5;                // Default: 5%
    bool flyoutKeyboardEnabled = false;      // Default: OFF (Keyboard buttons support: Up/Down arrow, Page Up/Down, Home/End)
    bool flyoutScrollDelayEnabled = true;    // Default: ON
    int flyoutScrollDelayMs = 1000;          // Default: 1000 ms (1 second)
    bool flyoutButtonDelayEnabled = false;   // Default: OFF
    int flyoutButtonDelayMs = 500;           // Default: 500 ms (0.5 seconds)

    // Last known brightness (fallback cache)
    int cachedBrightness = 45;

    // Auto Updater (GitHub Releases)
    bool autoCheckUpdates = true;
    long long lastUpdateCheckUnix = 0;
    std::wstring skippedUpdateVersion;

    // Debug / Simulation Mode (0 = disabled, 1-16 = simulated monitors)
    int simulateMonitorsCount = 0;
    int cliSimulateMonitorsOverride = -1;
    bool cliSimulateHdr = false;
    std::wstring cliSimulateVersionOverride;

    bool IsSimulatedMode() const {
        int count = (cliSimulateMonitorsOverride >= 0) ? cliSimulateMonitorsOverride : simulateMonitorsCount;
        return count > 0;
    }

    static std::recursive_mutex& GetMutex();
    void Load();
    void ResetToDefaults();
    void Save() const;
    bool ExportToFile(const std::wstring& path) const;
    bool ImportFromFile(const std::wstring& path);
    static const std::wstring& GetIniFilePath();

    static bool IsStartWithWindowsEnabled();
    static bool SetStartWithWindows(bool enable);
    static bool IsInstalledInProgramFiles();

    static std::wstring FormatYOffset(float val, bool useComma);
    static float ParseYOffset(const std::wstring& str, bool* outUseComma = nullptr);

    static COLORREF ParseColor(const std::wstring& str, COLORREF defaultColor);
    static std::wstring FormatColor(COLORREF c);

    bool IsMonitorSelected(const std::wstring& monitorId) const;
    bool IsDdcModelBlocked(const std::wstring& modelId) const;

    static std::wstring SanitizeMonitorName(const std::wstring& name, size_t maxLen = 20);
    static void ClearHotkeys(MonitorControlConfig& cfg);
    static void ClearMatchingHotkey(MonitorControlConfig& cfg, UINT vk, UINT mods);
    static bool IsModifierVk(UINT vk);
    static UINT NormalizeScrollKeyVk(UINT vk);
    static bool IsSameScrollKey(UINT vk1, UINT mods1, UINT vk2, UINT mods2);
    static void ClearMatchingTrayWheelKey(MonitorControlConfig& cfg, UINT vk, UINT mods);
    MonitorControlConfig& GetOrCreateMonitorConfig(const std::wstring& monitorId, const std::wstring& defaultName = L"");
    std::optional<MonitorControlConfig> FindMonitorConfig(const std::wstring& monitorId) const;
    void SetMonitorCachedBrightness(const std::wstring& monitorId, int brightness);
    MonitorControlConfig GetEffectiveMonitorConfig(const std::wstring& monitorId) const;
    void CopyCustomizationToMonitor(MonitorControlConfig& dst) const;
    void ApplyMonitorCustomizationToLegacy(const MonitorControlConfig& src);
};

extern AppSettings g_Settings;
