#include "Settings.h"
#include <cmath>
#include <algorithm>
#include <unordered_map>
#include <shlobj.h>
#include <filesystem>

#pragma comment(lib, "shell32.lib")

AppSettings g_Settings;

std::recursive_mutex& AppSettings::GetMutex() {
    static std::recursive_mutex s_mutex;
    return s_mutex;
}

namespace {
template <typename MapT>
auto FindMonitorConfigInsensitive(MapT& configs, const std::wstring& monitorId) {
    auto it = configs.find(monitorId);
    if (it != configs.end()) return it;
    for (auto cand = configs.begin(); cand != configs.end(); ++cand) {
        if (_wcsicmp(cand->first.c_str(), monitorId.c_str()) == 0) {
            return cand;
        }
    }
    return configs.end();
}

struct IniFile {
    std::unordered_map<std::wstring, std::unordered_map<std::wstring, std::wstring>> sections;

    static std::wstring ToLower(std::wstring s) {
        for (wchar_t& ch : s) {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
        }
        return s;
    }

    static void Trim(std::wstring& s) {
        size_t start = 0;
        while (start < s.size() && (s[start] == L' ' || s[start] == L'\t' || s[start] == L'\r' || s[start] == L'\n')) start++;
        size_t end = s.size();
        while (end > start && (s[end - 1] == L' ' || s[end - 1] == L'\t' || s[end - 1] == L'\r' || s[end - 1] == L'\n')) end--;
        if (start > 0 || end < s.size()) s = s.substr(start, end - start);
    }

    bool LoadFromFile(const std::wstring& path) {
        HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hFile == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER fileSize{};
        if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 0 || fileSize.QuadPart > 4 * 1024 * 1024) {
            CloseHandle(hFile);
            return false;
        }
        std::string raw(static_cast<size_t>(fileSize.QuadPart), '\0');
        DWORD bytesRead = 0;
        BOOL ok = ReadFile(hFile, raw.data(), static_cast<DWORD>(raw.size()), &bytesRead, NULL);
        CloseHandle(hFile);
        if (!ok || bytesRead == 0) return false;
        raw.resize(bytesRead);

        std::wstring text;
        if (raw.size() >= 2 && static_cast<unsigned char>(raw[0]) == 0xFF && static_cast<unsigned char>(raw[1]) == 0xFE) {
            size_t wcharCount = (raw.size() - 2) / sizeof(wchar_t);
            text.resize(wcharCount);
            if (wcharCount > 0) memcpy(text.data(), raw.data() + 2, wcharCount * sizeof(wchar_t));
        } else {
            int wlen = MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
            if (wlen > 0) {
                text.resize(wlen);
                MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), text.data(), wlen);
                if (!text.empty() && text[0] == L'\xFEFF') text.erase(0, 1);
            }
        }

        std::wstring currentSec;
        size_t pos = 0;
        while (pos < text.size()) {
            size_t eol = text.find(L'\n', pos);
            if (eol == std::wstring::npos) eol = text.size();
            std::wstring line = text.substr(pos, eol - pos);
            pos = eol + 1;
            Trim(line);
            if (line.empty() || line[0] == L';' || line[0] == L'#') continue;
            if (line.front() == L'[' && line.back() == L']') {
                currentSec = ToLower(line.substr(1, line.size() - 2));
                Trim(currentSec);
                continue;
            }
            size_t eq = line.find(L'=');
            if (eq != std::wstring::npos && !currentSec.empty()) {
                std::wstring key = line.substr(0, eq);
                std::wstring val = line.substr(eq + 1);
                Trim(key);
                Trim(val);
                if (!key.empty()) {
                    sections[currentSec][ToLower(std::move(key))] = std::move(val);
                }
            }
        }
        return true;
    }

    bool HasSection(const wchar_t* sec) const {
        return sections.find(ToLower(sec)) != sections.end();
    }

    int GetInt(const wchar_t* sec, const wchar_t* key, int defVal) const {
        auto sit = sections.find(ToLower(sec));
        if (sit == sections.end()) return defVal;
        auto kit = sit->second.find(ToLower(key));
        if (kit == sit->second.end() || kit->second.empty()) return defVal;
        wchar_t* endPtr = nullptr;
        long val = wcstol(kit->second.c_str(), &endPtr, 10);
        return (endPtr != kit->second.c_str()) ? static_cast<int>(val) : defVal;
    }

    std::wstring GetString(const wchar_t* sec, const wchar_t* key, const wchar_t* defVal) const {
        auto sit = sections.find(ToLower(sec));
        if (sit == sections.end()) return defVal ? defVal : L"";
        auto kit = sit->second.find(ToLower(key));
        if (kit == sit->second.end()) return defVal ? defVal : L"";
        return kit->second;
    }
};
} // namespace

const std::wstring& AppSettings::GetIniFilePath() {
    static std::wstring s_normalIniPath;
    static std::wstring s_simIniPath;
    static std::once_flag s_initFlag;
    std::call_once(s_initFlag, []() {
        // If running in portable mode (settings.ini, simulated_settings.ini, or portable.txt exists next to exe), keep settings app-local
        wchar_t exePath[MAX_PATH] = { 0 };
        DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            std::filesystem::path exeDir = std::filesystem::path(exePath).parent_path();
            std::filesystem::path localIni = exeDir / L"settings.ini";
            std::filesystem::path localSimIni = exeDir / L"simulated_settings.ini";
            std::filesystem::path portableMarker = exeDir / L"portable.txt";
            std::error_code ec;
            bool hasPortableMarker = std::filesystem::exists(portableMarker, ec);
            if (hasPortableMarker || (!AppSettings::IsInstalledInProgramFiles() &&
                (std::filesystem::exists(localIni, ec) || std::filesystem::exists(localSimIni, ec)))) {
                s_normalIniPath = localIni.wstring();
                s_simIniPath = localSimIni.wstring();
            }
        }

        if (s_normalIniPath.empty()) {
            PWSTR localAppData = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, NULL, &localAppData))) {
                std::filesystem::path dir = std::filesystem::path(localAppData) / L"ClickBrightness";
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                s_normalIniPath = (dir / L"settings.ini").wstring();
                s_simIniPath = (dir / L"simulated_settings.ini").wstring();
                CoTaskMemFree(localAppData);
            }
        }

        if (s_normalIniPath.empty()) {
            wchar_t exePath2[MAX_PATH];
            DWORD len2 = GetModuleFileNameW(NULL, exePath2, MAX_PATH);
            if (len2 > 0 && len2 < MAX_PATH) {
                exePath2[len2] = L'\0';
                wchar_t* lastSlash = wcsrchr(exePath2, L'\\');
                if (lastSlash) {
                    *(lastSlash + 1) = L'\0';
                    s_normalIniPath = std::wstring(exePath2) + L"settings.ini";
                    s_simIniPath = std::wstring(exePath2) + L"simulated_settings.ini";
                }
            }
            if (s_normalIniPath.empty()) {
                s_normalIniPath = L"settings.ini";
                s_simIniPath = L"simulated_settings.ini";
            }
        }
    });
    return g_Settings.IsSimulatedMode() ? s_simIniPath : s_normalIniPath;
}

void AppSettings::ResetToDefaults() {
    std::lock_guard<std::recursive_mutex> lock(GetMutex());
    int savedCachedBrightness = cachedBrightness;
    int savedSimCount = simulateMonitorsCount;
    int savedCliSimOverride = cliSimulateMonitorsOverride;
    bool savedCliSimHdr = cliSimulateHdr;
    std::wstring savedCliSimVersionOverride = cliSimulateVersionOverride;
    std::wstring savedMainMonitorId = mainMonitorId;
    auto savedConfigs = monitorConfigs;

    *this = AppSettings();

    cachedBrightness = savedCachedBrightness;
    simulateMonitorsCount = savedSimCount;
    cliSimulateMonitorsOverride = savedCliSimOverride;
    cliSimulateHdr = savedCliSimHdr;
    cliSimulateVersionOverride = savedCliSimVersionOverride;
    mainMonitorId = savedMainMonitorId;
    monitorConfigs = std::move(savedConfigs);

    for (auto& [monId, cfg] : monitorConfigs) {
        MonitorControlConfig fresh;
        CopyCustomizationToMonitor(fresh);
        fresh.cachedBrightness = cfg.cachedBrightness;
        if (!mainMonitorId.empty() && _wcsicmp(monId.c_str(), mainMonitorId.c_str()) != 0) {
            ClearHotkeys(fresh);
            fresh.trayPercentageMode = 0;
        }
        cfg = std::move(fresh);
    }
}

void AppSettings::Load() {
    std::wstring ini = GetIniFilePath();
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            ResetToDefaults();
            Save();
        }
        return;
    }

    if (!ImportFromFile(ini)) {
        // Only reset and overwrite settings.ini when it is actually missing or empty,
        // not on transient open/read/sharing errors or oversized files.
        HANDLE hProbe = CreateFileW(ini.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hProbe == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                return;
            }
        } else {
            LARGE_INTEGER sz{};
            bool gotSize = (GetFileSizeEx(hProbe, &sz) != FALSE);
            if (!gotSize || sz.QuadPart > 4 * 1024 * 1024) {
                CloseHandle(hProbe);
                return;
            }
            if (sz.QuadPart > 0) {
                char probeBuf[1];
                DWORD probeRead = 0;
                BOOL readOk = ReadFile(hProbe, probeBuf, 1, &probeRead, NULL);
                CloseHandle(hProbe);
                if (!readOk || probeRead == 0) {
                    return;
                }
            } else {
                CloseHandle(hProbe);
            }
        }
        ResetToDefaults();
        Save();
    }
}

bool AppSettings::ImportFromFile(const std::wstring& path) {
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }

    IniFile iniFile;
    if (!iniFile.LoadFromFile(path)) {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(GetMutex());

    const bool isImport = (_wcsicmp(path.c_str(), GetIniFilePath().c_str()) != 0);
    if (isImport) {
        bool hasKnownSection =
            iniFile.HasSection(L"General") ||
            iniFile.HasSection(L"Monitors") ||
            iniFile.HasSection(L"Hotkeys") ||
            iniFile.HasSection(L"Delay") ||
            iniFile.HasSection(L"Overlay") ||
            iniFile.HasSection(L"Tray") ||
            iniFile.HasSection(L"Flyout") ||
            iniFile.HasSection(L"State");
        if (!hasKnownSection) {
            return false;
        }
    }

    const std::wstring& ini = path;
    auto applyIni = [&](const IniFile& f, bool importMode) {
        int savedSimCount = simulateMonitorsCount;
        int savedCliSimOverride = cliSimulateMonitorsOverride;
        bool savedCliSimHdr = cliSimulateHdr;
        std::wstring savedCliSimVersionOverride = cliSimulateVersionOverride;
        bool savedHasPlacement = settingsWindowHasPlacement;
        int savedWinX = settingsWindowX;
        int savedWinY = settingsWindowY;
        int savedWinW = settingsWindowWidth;
        int savedWinH = settingsWindowHeight;
        bool savedWinMax = settingsWindowMaximized;

        if (!importMode || f.HasSection(L"Hotkeys")) {
            hotkeyAdjustEnabled = (f.GetInt(L"Hotkeys", L"AdjustEnabled", 0) != 0);
            hotkeyAdjustShowOsd = (f.GetInt(L"Hotkeys", L"AdjustShowOsd", 1) != 0);
            hotkeyUpKey = f.GetInt(L"Hotkeys", L"KeyUp", VK_F14);
            hotkeyUpMods = f.GetInt(L"Hotkeys", L"ModsUp", 0);

            hotkeyDownKey = f.GetInt(L"Hotkeys", L"KeyDown", VK_F13);
            hotkeyDownMods = f.GetInt(L"Hotkeys", L"ModsDown", 0);

            hotkeyPresetsEnabled = (f.GetInt(L"Hotkeys", L"PresetsEnabled", 0) != 0);
            hotkeyPresetsShowOsd = (f.GetInt(L"Hotkeys", L"PresetsShowOsd", 1) != 0);
            hotkeyPreset1Key = f.GetInt(L"Hotkeys", L"KeyPreset1", VK_F15);
            hotkeyPreset1Mods = f.GetInt(L"Hotkeys", L"ModsPreset1", 0);
            hotkeyPreset1Brightness = (std::clamp)(f.GetInt(L"Hotkeys", L"Preset1Brightness", 30), 0, 100);

            hotkeyPreset2Key = f.GetInt(L"Hotkeys", L"KeyPreset2", VK_F16);
            hotkeyPreset2Mods = f.GetInt(L"Hotkeys", L"ModsPreset2", 0);
            hotkeyPreset2Brightness = (std::clamp)(f.GetInt(L"Hotkeys", L"Preset2Brightness", 80), 0, 100);

            hotkeyPresetToggleEnabled = (f.GetInt(L"Hotkeys", L"PresetToggleEnabled", 0) != 0);
            hotkeyPresetToggleShowOsd = (f.GetInt(L"Hotkeys", L"PresetToggleShowOsd", 1) != 0);
            hotkeyPresetToggleKey = f.GetInt(L"Hotkeys", L"KeyPresetToggle", VK_F17);
            hotkeyPresetToggleMods = f.GetInt(L"Hotkeys", L"ModsPresetToggle", 0);
            hotkeyPresetToggle1Brightness = (std::clamp)(f.GetInt(L"Hotkeys", L"PresetToggle1Brightness", 30), 0, 100);
            hotkeyPresetToggle2Brightness = (std::clamp)(f.GetInt(L"Hotkeys", L"PresetToggle2Brightness", 80), 0, 100);

            hotkeyStep = f.GetInt(L"Hotkeys", L"Step", 5);
            if (hotkeyStep < 1 || hotkeyStep > 50) hotkeyStep = 5;

            hotkeyRepeatIntervalMs = f.GetInt(L"Hotkeys", L"RepeatIntervalMs", 90);
            if (hotkeyRepeatIntervalMs < 20 || hotkeyRepeatIntervalMs > 500) hotkeyRepeatIntervalMs = 90;
        }

        if (!importMode || f.HasSection(L"Delay")) {
            hotkeyDelayEnabled = (f.GetInt(L"Delay", L"Enabled", 1) != 0);
            hotkeyDelayMs = f.GetInt(L"Delay", L"WaitTimeMs", 1000);
            if (hotkeyDelayMs < 100 || hotkeyDelayMs > 3000) hotkeyDelayMs = 1000;
            disableWmiDelayLimits = (f.GetInt(L"Delay", L"DisableWmiLimits", 0) != 0);
            disableHdrDelayLimits = (f.GetInt(L"Delay", L"DisableHdrLimits", 0) != 0);
        }

        if (!importMode || f.HasSection(L"Tray")) {
            int pctMode = f.GetInt(L"Tray", L"PercentageMode", 0);
            trayPercentageMode = (pctMode >= 0 && pctMode <= 4) ? pctMode : 0;

            trayIconColor = ParseColor(f.GetString(L"Tray", L"IconColor", L"#0078D4"), RGB(0, 120, 212));
            trayIconUseDualColors = (f.GetInt(L"Tray", L"UseDualColors", 0) != 0);
            trayIconColorDark = ParseColor(f.GetString(L"Tray", L"IconColorDark", L"#60CDFF"), RGB(96, 205, 255));

            trayIconUseDualCustomIcons = (f.GetInt(L"Tray", L"UseDualCustomIcons", 0) != 0);
            trayCustomIcon = f.GetString(L"Tray", L"CustomIcon", L"preset:sun-blue");
            if (trayCustomIcon.empty()) trayCustomIcon = L"preset:sun-blue";
            trayCustomIconDark = f.GetString(L"Tray", L"CustomIconDark", L"preset:sun-green");
            if (trayCustomIconDark.empty()) trayCustomIconDark = L"preset:sun-green";

            trayFont = f.GetString(L"Tray", L"Font", L"Segoe UI Variable Text");
            if (trayFont.empty()) trayFont = L"Segoe UI Variable Text";

            int loadedWeight = f.GetInt(L"Tray", L"FontWeight", 375);
            trayFontWeight = (loadedWeight >= 100 && loadedWeight <= 900) ? loadedWeight : 375;

            trayFontSize = f.GetInt(L"Tray", L"FontSize", 102);
            if (trayFontSize < 40 || trayFontSize > 150) trayFontSize = 102;

            trayFontSize100 = f.GetInt(L"Tray", L"FontSize100", 63);
            if (trayFontSize100 < 30 || trayFontSize100 > 130) trayFontSize100 = 63;

            trayYOffset = ParseYOffset(f.GetString(L"Tray", L"YOffset", L"-0.5"), &trayYOffsetUseComma);

            trayWheelEnabled = (f.GetInt(L"Tray", L"WheelEnabled", 0) != 0);
            trayWheelStep = f.GetInt(L"Tray", L"WheelStep", 5);
            if (trayWheelStep < 1 || trayWheelStep > 50) trayWheelStep = 5;
            trayWheelShowOsd = (f.GetInt(L"Tray", L"WheelShowOsd", 1) != 0);
            trayMainWheelEnabled = (f.GetInt(L"Tray", L"MainWheelEnabled", 0) != 0);
            trayMainWheelKey = (UINT)f.GetInt(L"Tray", L"MainWheelKey", 0);
            trayMainWheelMods = (UINT)f.GetInt(L"Tray", L"MainWheelMods", 0);
            trayMainWheelStep = (std::clamp)(f.GetInt(L"Tray", L"MainWheelStep", 5), 1, 50);
            trayMainWheelShowOsd = (f.GetInt(L"Tray", L"MainWheelShowOsd", 1) != 0);
            trayWheelDelayEnabled = (f.GetInt(L"Tray", L"WheelDelayEnabled", 1) != 0);
            trayWheelDelayMs = f.GetInt(L"Tray", L"WheelWaitTimeMs", 1000);
            if (trayWheelDelayMs < 100 || trayWheelDelayMs > 3000) trayWheelDelayMs = 1000;

            trayMiddleClickEnabled = (f.GetInt(L"Tray", L"MiddleClickEnabled", 0) != 0);
            trayMiddleClickShowOsd = (f.GetInt(L"Tray", L"MiddleClickShowOsd", 1) != 0);
            trayMiddleClickBrightness = (std::clamp)(f.GetInt(L"Tray", L"MiddleClickBrightness", 50), 0, 100);
        }

        if (!importMode || f.HasSection(L"General")) {
            appTheme = f.GetInt(L"General", L"AppTheme", 0);
            if (appTheme < 0 || appTheme > 2) appTheme = 0;

            transparencyEnabled = (f.GetInt(L"General", L"TransparencyEnabled", 1) != 0);

            language = f.GetString(L"General", L"Language", L"default");
            if (language.empty()) language = L"default";

            autoCheckUpdates = (f.GetInt(L"General", L"AutoCheckUpdates", 1) != 0);
            {
                std::wstring lastCheckStr = f.GetString(L"General", L"LastUpdateCheck", L"0");
                wchar_t* endPtr = nullptr;
                long long parsed = _wcstoi64(lastCheckStr.c_str(), &endPtr, 10);
                lastUpdateCheckUnix = (endPtr != lastCheckStr.c_str() && parsed > 0) ? parsed : 0;
            }
            skippedUpdateVersion = f.GetString(L"General", L"SkippedUpdateVersion", L"");
        }

        if (!importMode || f.HasSection(L"Overlay")) {
            overlayTheme = f.GetInt(L"Overlay", L"Theme", 0);
            if (overlayTheme < 0 || overlayTheme > 2) overlayTheme = 0;

            overlayTimeoutMs = (std::clamp)(f.GetInt(L"Overlay", L"TimeoutMs", 2000), 500, 10000);
            osdSuppressOnDnd = (f.GetInt(L"Overlay", L"SuppressOnDnd", 0) != 0);
            osdShowAnimation = (f.GetInt(L"Overlay", L"ShowAnimation", 1) != 0);
            osdAnimateIcon = (f.GetInt(L"Overlay", L"AnimateIcon", 1) != 0);
            osdAboveWindowsOsd = (f.GetInt(L"Overlay", L"AboveWindowsOsd", 0) != 0);

            overlayUseWindowsAccent = (f.GetInt(L"Overlay", L"UseWindowsAccent", 1) != 0);
            overlayAccentColor = ParseColor(f.GetString(L"Overlay", L"AccentColor", L"#0078D4"), RGB(0, 120, 212));
            overlayUseDualColors = (f.GetInt(L"Overlay", L"UseDualColors", 0) != 0);
            overlayAccentColorDark = ParseColor(f.GetString(L"Overlay", L"AccentColorDark", L"#60CDFF"), RGB(96, 205, 255));
        }

        if (!importMode || f.HasSection(L"Flyout")) {
            flyoutUseWindowsAccent = (f.GetInt(L"Flyout", L"UseWindowsAccent", 1) != 0);
            flyoutAccentColor = ParseColor(f.GetString(L"Flyout", L"AccentColor", L"#0078D4"), RGB(0, 120, 212));
            flyoutUseDualColors = (f.GetInt(L"Flyout", L"UseDualColors", 0) != 0);
            flyoutAccentColorDark = ParseColor(f.GetString(L"Flyout", L"AccentColorDark", L"#60CDFF"), RGB(96, 205, 255));

            flyoutScrollEnabled = (f.GetInt(L"Flyout", L"ScrollEnabled", 1) != 0);
            flyoutScrollStep = f.GetInt(L"Flyout", L"ScrollStep", 5);
            if (flyoutScrollStep < 1 || flyoutScrollStep > 50) flyoutScrollStep = 5;

            flyoutKeyboardEnabled = (f.GetInt(L"Flyout", L"KeyboardEnabled", 0) != 0);

            flyoutScrollDelayEnabled = (f.GetInt(L"Flyout", L"ScrollDelayEnabled", 1) != 0);
            flyoutScrollDelayMs = f.GetInt(L"Flyout", L"ScrollWaitTimeMs", 1000);
            if (flyoutScrollDelayMs < 100 || flyoutScrollDelayMs > 3000) flyoutScrollDelayMs = 1000;

            flyoutButtonDelayEnabled = (f.GetInt(L"Flyout", L"ButtonDelayEnabled", 0) != 0);
            flyoutButtonDelayMs = f.GetInt(L"Flyout", L"ButtonWaitTimeMs", 500);
            if (flyoutButtonDelayMs < 100 || flyoutButtonDelayMs > 3000) flyoutButtonDelayMs = 500;
        }

        if (!importMode || f.HasSection(L"State")) {
            cachedBrightness = (std::clamp)(f.GetInt(L"State", L"Brightness", 45), 0, 100);
        }
        if (importMode) {
            settingsWindowHasPlacement = savedHasPlacement;
            settingsWindowX = savedWinX;
            settingsWindowY = savedWinY;
            settingsWindowWidth = savedWinW;
            settingsWindowHeight = savedWinH;
            settingsWindowMaximized = savedWinMax;
            simulateMonitorsCount = savedSimCount;
            cliSimulateMonitorsOverride = savedCliSimOverride;
            cliSimulateHdr = savedCliSimHdr;
            cliSimulateVersionOverride = savedCliSimVersionOverride;
        } else {
            settingsWindowHasPlacement = (f.GetInt(L"State", L"SettingsWindowHasPlacement", 0) != 0);
            settingsWindowX = f.GetInt(L"State", L"SettingsWindowX", 0);
            settingsWindowY = f.GetInt(L"State", L"SettingsWindowY", 0);
            settingsWindowWidth = f.GetInt(L"State", L"SettingsWindowWidth", 0);
            settingsWindowHeight = f.GetInt(L"State", L"SettingsWindowHeight", 0);
            settingsWindowMaximized = (f.GetInt(L"State", L"SettingsWindowMaximized", 0) != 0);
            simulateMonitorsCount = (std::clamp)(f.GetInt(L"Debug", L"SimulateMonitors", 0), 0, 16);
        }
    };

    applyIni(iniFile, isImport);

    if (!isImport) {
        static int s_iniForcedSimCount = 0;
        if (s_iniForcedSimCount > 0) {
            simulateMonitorsCount = s_iniForcedSimCount;
        } else if (cliSimulateMonitorsOverride < 0 && simulateMonitorsCount > 0) {
            s_iniForcedSimCount = simulateMonitorsCount;
            Load();
            return true;
        }
    }

    // Multi-Monitor Sync & Separate Configs
    if (isImport && !iniFile.HasSection(L"Monitors")) {
        return true;
    }
    std::wstring iniMainId = iniFile.GetString(L"Monitors", L"MainId", L"");
    if (!isImport || !iniMainId.empty()) {
        mainMonitorId = iniMainId;
    }
    showSeparateInMultiFlyout = (iniFile.GetInt(L"Monitors", L"ShowSeparateInMultiFlyout", showSeparateInMultiFlyout ? 1 : 0) != 0);
    disableTurnedOffControl = (iniFile.GetInt(L"Monitors", L"DisableTurnedOffControl", disableTurnedOffControl ? 1 : 0) != 0);

    std::wstring cfgIdsStr = iniFile.GetString(L"Monitors", L"ConfiguredIds", L"");
    if (isImport && cfgIdsStr.empty()) {
        return true;
    }
    monitorConfigs.clear();
    size_t pos = 0;
    while (pos < cfgIdsStr.length()) {
        size_t end = cfgIdsStr.find(L';', pos);
        if (end == std::wstring::npos) end = cfgIdsStr.length();
        std::wstring monId = cfgIdsStr.substr(pos, end - pos);
        pos = end + 1;
        if (monId.empty()) continue;

        std::wstring secStr = L"Monitor_" + monId;
        const wchar_t* sec = secStr.c_str();
        MonitorControlConfig cfg;
        CopyCustomizationToMonitor(cfg);
        if (!mainMonitorId.empty() && _wcsicmp(monId.c_str(), mainMonitorId.c_str()) != 0) {
            ClearHotkeys(cfg);
        }
        cfg.enabled = (iniFile.GetInt(sec, L"Enabled", 1) != 0);
        cfg.customName = SanitizeMonitorName(iniFile.GetString(sec, L"CustomName", L""));
        cfg.controlMode = iniFile.GetInt(sec, L"ControlMode", 0);
        if (cfg.controlMode < 0 || cfg.controlMode > 1) cfg.controlMode = 0;
        cfg.offset = (std::clamp)(iniFile.GetInt(sec, L"Offset", 0), -100, 100);
        cfg.minBrightnessPct = (std::clamp)(iniFile.GetInt(sec, L"MinBrightnessPct", 0), 0, 100);
        cfg.maxBrightnessPct = (std::clamp)(iniFile.GetInt(sec, L"MaxBrightnessPct", 100), 0, 100);
        if (cfg.minBrightnessPct > cfg.maxBrightnessPct) cfg.minBrightnessPct = cfg.maxBrightnessPct;
        cfg.syncOverscrollMax = (iniFile.GetInt(sec, L"SyncOverscrollMax", 1) != 0);
        cfg.syncOverscrollMin = (iniFile.GetInt(sec, L"SyncOverscrollMin", 1) != 0);
        cfg.forceLowLevelVcp10 = (iniFile.GetInt(sec, L"ForceLowLevelVcp10", 0) != 0);
        cfg.blockDdcCi = (iniFile.GetInt(sec, L"BlockDdcCi", 0) != 0);
        cfg.preferDdcOverHdr = (iniFile.GetInt(sec, L"PreferDdcOverHdr", 0) != 0);

        // Shortcuts
        cfg.hotkeyAdjustEnabled = (iniFile.GetInt(sec, L"HotkeyAdjustEnabled", cfg.hotkeyAdjustEnabled ? 1 : 0) != 0);
        cfg.hotkeyAdjustShowOsd = (iniFile.GetInt(sec, L"HotkeyAdjustShowOsd", cfg.hotkeyAdjustShowOsd ? 1 : 0) != 0);
        cfg.hotkeyUpMods = iniFile.GetInt(sec, L"HotkeyUpMods", cfg.hotkeyUpMods);
        cfg.hotkeyUpKey = iniFile.GetInt(sec, L"HotkeyUpKey", cfg.hotkeyUpKey);
        cfg.hotkeyDownMods = iniFile.GetInt(sec, L"HotkeyDownMods", cfg.hotkeyDownMods);
        cfg.hotkeyDownKey = iniFile.GetInt(sec, L"HotkeyDownKey", cfg.hotkeyDownKey);
        cfg.hotkeyPresetsEnabled = (iniFile.GetInt(sec, L"HotkeyPresetsEnabled", cfg.hotkeyPresetsEnabled ? 1 : 0) != 0);
        cfg.hotkeyPresetsShowOsd = (iniFile.GetInt(sec, L"HotkeyPresetsShowOsd", cfg.hotkeyPresetsShowOsd ? 1 : 0) != 0);
        cfg.hotkeyPreset1Mods = iniFile.GetInt(sec, L"HotkeyPreset1Mods", cfg.hotkeyPreset1Mods);
        cfg.hotkeyPreset1Key = iniFile.GetInt(sec, L"HotkeyPreset1Key", cfg.hotkeyPreset1Key);
        cfg.hotkeyPreset1Brightness = (std::clamp)(iniFile.GetInt(sec, L"HotkeyPreset1Brightness", cfg.hotkeyPreset1Brightness), 0, 100);
        cfg.hotkeyPreset2Mods = iniFile.GetInt(sec, L"HotkeyPreset2Mods", cfg.hotkeyPreset2Mods);
        cfg.hotkeyPreset2Key = iniFile.GetInt(sec, L"HotkeyPreset2Key", cfg.hotkeyPreset2Key);
        cfg.hotkeyPreset2Brightness = (std::clamp)(iniFile.GetInt(sec, L"HotkeyPreset2Brightness", cfg.hotkeyPreset2Brightness), 0, 100);
        cfg.hotkeyPresetToggleEnabled = (iniFile.GetInt(sec, L"HotkeyPresetToggleEnabled", cfg.hotkeyPresetToggleEnabled ? 1 : 0) != 0);
        cfg.hotkeyPresetToggleShowOsd = (iniFile.GetInt(sec, L"HotkeyPresetToggleShowOsd", cfg.hotkeyPresetToggleShowOsd ? 1 : 0) != 0);
        cfg.hotkeyPresetToggleMods = iniFile.GetInt(sec, L"HotkeyPresetToggleMods", cfg.hotkeyPresetToggleMods);
        cfg.hotkeyPresetToggleKey = iniFile.GetInt(sec, L"HotkeyPresetToggleKey", cfg.hotkeyPresetToggleKey);
        cfg.hotkeyPresetToggle1Brightness = (std::clamp)(iniFile.GetInt(sec, L"HotkeyPresetToggle1Brightness", cfg.hotkeyPresetToggle1Brightness), 0, 100);
        cfg.hotkeyPresetToggle2Brightness = (std::clamp)(iniFile.GetInt(sec, L"HotkeyPresetToggle2Brightness", cfg.hotkeyPresetToggle2Brightness), 0, 100);
        cfg.hotkeyStep = (std::clamp)(iniFile.GetInt(sec, L"HotkeyStep", cfg.hotkeyStep), 1, 50);

        // OSD
        cfg.overlayUseWindowsAccent = (iniFile.GetInt(sec, L"OsdUseWindowsAccent", cfg.overlayUseWindowsAccent ? 1 : 0) != 0);
        cfg.overlayAccentColor = ParseColor(iniFile.GetString(sec, L"OsdAccentColor", FormatColor(cfg.overlayAccentColor).c_str()), cfg.overlayAccentColor);
        cfg.overlayUseDualColors = (iniFile.GetInt(sec, L"OsdUseDualColors", cfg.overlayUseDualColors ? 1 : 0) != 0);
        cfg.overlayAccentColorDark = ParseColor(iniFile.GetString(sec, L"OsdAccentColorDark", FormatColor(cfg.overlayAccentColorDark).c_str()), cfg.overlayAccentColorDark);

        // Tray
        bool isMainMon = (!mainMonitorId.empty() && _wcsicmp(monId.c_str(), mainMonitorId.c_str()) == 0);
        if (isMainMon) {
            cfg.enabled = true;
            cfg.controlMode = 0;
        }
        int defaultPctMode = cfg.trayPercentageMode;
        cfg.trayPercentageMode = (std::clamp)(iniFile.GetInt(sec, L"TrayPercentageMode", defaultPctMode), 0, 4);
        if (isMainMon && cfg.trayPercentageMode == 3) {
            cfg.trayPercentageMode = 0;
        }
        cfg.trayIconColor = ParseColor(iniFile.GetString(sec, L"TrayIconColor", FormatColor(cfg.trayIconColor).c_str()), cfg.trayIconColor);
        cfg.trayIconUseDualColors = (iniFile.GetInt(sec, L"TrayUseDualColors", cfg.trayIconUseDualColors ? 1 : 0) != 0);
        cfg.trayIconColorDark = ParseColor(iniFile.GetString(sec, L"TrayIconColorDark", FormatColor(cfg.trayIconColorDark).c_str()), cfg.trayIconColorDark);
        cfg.trayIconUseDualCustomIcons = (iniFile.GetInt(sec, L"TrayUseDualCustomIcons", cfg.trayIconUseDualCustomIcons ? 1 : 0) != 0);
        std::wstring mIcon = iniFile.GetString(sec, L"TrayCustomIcon", cfg.trayCustomIcon.c_str());
        if (!mIcon.empty()) cfg.trayCustomIcon = mIcon;
        std::wstring mIconDark = iniFile.GetString(sec, L"TrayCustomIconDark", cfg.trayCustomIconDark.c_str());
        if (!mIconDark.empty()) cfg.trayCustomIconDark = mIconDark;
        std::wstring mFont = iniFile.GetString(sec, L"TrayFont", cfg.trayFont.c_str());
        if (!mFont.empty()) cfg.trayFont = mFont;
        cfg.trayFontWeight = (std::clamp)(iniFile.GetInt(sec, L"TrayFontWeight", cfg.trayFontWeight), 100, 900);
        cfg.trayFontSize = (std::clamp)(iniFile.GetInt(sec, L"TrayFontSize", cfg.trayFontSize), 40, 150);
        cfg.trayFontSize100 = (std::clamp)(iniFile.GetInt(sec, L"TrayFontSize100", cfg.trayFontSize100), 30, 130);
        bool uc = false;
        cfg.trayYOffset = ParseYOffset(iniFile.GetString(sec, L"TrayYOffset", FormatYOffset(cfg.trayYOffset, cfg.trayYOffsetUseComma).c_str()), &uc);
        cfg.trayYOffsetUseComma = uc;
        cfg.trayWheelEnabled = (iniFile.GetInt(sec, L"TrayWheelEnabled", cfg.trayWheelEnabled ? 1 : 0) != 0);
        cfg.trayWheelStep = (std::clamp)(iniFile.GetInt(sec, L"TrayWheelStep", cfg.trayWheelStep), 1, 50);
        cfg.trayWheelShowOsd = (iniFile.GetInt(sec, L"TrayWheelShowOsd", cfg.trayWheelShowOsd ? 1 : 0) != 0);
        cfg.trayMainWheelEnabled = (iniFile.GetInt(sec, L"TrayMainWheelEnabled", cfg.trayMainWheelEnabled ? 1 : 0) != 0);
        cfg.trayMainWheelKey = (UINT)iniFile.GetInt(sec, L"TrayMainWheelKey", (int)cfg.trayMainWheelKey);
        cfg.trayMainWheelMods = (UINT)iniFile.GetInt(sec, L"TrayMainWheelMods", (int)cfg.trayMainWheelMods);
        cfg.trayMainWheelStep = (std::clamp)(iniFile.GetInt(sec, L"TrayMainWheelStep", cfg.trayMainWheelStep), 1, 50);
        cfg.trayMainWheelShowOsd = (iniFile.GetInt(sec, L"TrayMainWheelShowOsd", cfg.trayMainWheelShowOsd ? 1 : 0) != 0);
        cfg.trayMiddleClickEnabled = (iniFile.GetInt(sec, L"TrayMiddleClickEnabled", cfg.trayMiddleClickEnabled ? 1 : 0) != 0);
        cfg.trayMiddleClickShowOsd = (iniFile.GetInt(sec, L"TrayMiddleClickShowOsd", cfg.trayMiddleClickShowOsd ? 1 : 0) != 0);
        cfg.trayMiddleClickBrightness = (std::clamp)(iniFile.GetInt(sec, L"TrayMiddleClickBrightness", cfg.trayMiddleClickBrightness), 0, 100);

        // Flyout
        cfg.flyoutUseWindowsAccent = (iniFile.GetInt(sec, L"FlyoutUseWindowsAccent", cfg.flyoutUseWindowsAccent ? 1 : 0) != 0);
        cfg.flyoutAccentColor = ParseColor(iniFile.GetString(sec, L"FlyoutAccentColor", FormatColor(cfg.flyoutAccentColor).c_str()), cfg.flyoutAccentColor);
        cfg.flyoutUseDualColors = (iniFile.GetInt(sec, L"FlyoutUseDualColors", cfg.flyoutUseDualColors ? 1 : 0) != 0);
        cfg.flyoutAccentColorDark = ParseColor(iniFile.GetString(sec, L"FlyoutAccentColorDark", FormatColor(cfg.flyoutAccentColorDark).c_str()), cfg.flyoutAccentColorDark);
        cfg.flyoutScrollEnabled = (iniFile.GetInt(sec, L"FlyoutScrollEnabled", cfg.flyoutScrollEnabled ? 1 : 0) != 0);
        cfg.flyoutScrollStep = (std::clamp)(iniFile.GetInt(sec, L"FlyoutScrollStep", cfg.flyoutScrollStep), 1, 50);

        int rawScheduleEnabled = iniFile.GetInt(sec, L"ScheduleEnabled", -1);
        int rawScheduleMode = iniFile.GetInt(sec, L"ScheduleMode", 0);
        if (rawScheduleEnabled >= 0) {
            cfg.scheduleEnabled = (rawScheduleEnabled != 0);
            cfg.scheduleMode = (rawScheduleMode == 2) ? 2 : 1;
        } else {
            cfg.scheduleEnabled = (rawScheduleMode != 0);
            cfg.scheduleMode = (rawScheduleMode == 2) ? 2 : 1;
        }
        cfg.scheduleSunSource = (std::clamp)(iniFile.GetInt(sec, L"ScheduleSunSource", 0), 0, 1);
        cfg.scheduleDayHour = (std::clamp)(iniFile.GetInt(sec, L"ScheduleDayHour", 7), 0, 23);
        cfg.scheduleDayMinute = (std::clamp)(iniFile.GetInt(sec, L"ScheduleDayMinute", 0), 0, 59);
        cfg.scheduleNightHour = (std::clamp)(iniFile.GetInt(sec, L"ScheduleNightHour", 20), 0, 23);
        cfg.scheduleNightMinute = (std::clamp)(iniFile.GetInt(sec, L"ScheduleNightMinute", 0), 0, 59);
        cfg.scheduleDayBrightness = (std::clamp)(iniFile.GetInt(sec, L"ScheduleDayBrightness", 80), 0, 100);
        cfg.scheduleNightBrightness = (std::clamp)(iniFile.GetInt(sec, L"ScheduleNightBrightness", 30), 0, 100);
        try { cfg.scheduleLatitude = std::stod(iniFile.GetString(sec, L"ScheduleLatitude", L"47.4979")); } catch (...) { cfg.scheduleLatitude = 47.4979; }
        if (!std::isfinite(cfg.scheduleLatitude) || cfg.scheduleLatitude < -90.0 || cfg.scheduleLatitude > 90.0) cfg.scheduleLatitude = 47.4979;
        try { cfg.scheduleLongitude = std::stod(iniFile.GetString(sec, L"ScheduleLongitude", L"19.0402")); } catch (...) { cfg.scheduleLongitude = 19.0402; }
        if (!std::isfinite(cfg.scheduleLongitude) || cfg.scheduleLongitude < -180.0 || cfg.scheduleLongitude > 180.0) cfg.scheduleLongitude = 19.0402;
        cfg.scheduleSunriseOffset = (std::clamp)(iniFile.GetInt(sec, L"ScheduleSunriseOffset", 0), -180, 180);
        cfg.scheduleSunsetOffset = (std::clamp)(iniFile.GetInt(sec, L"ScheduleSunsetOffset", 0), -180, 180);
        cfg.scheduleShowOsd = (iniFile.GetInt(sec, L"ScheduleShowOsd", 1) != 0);
        cfg.scheduleGradualEnabled = (iniFile.GetInt(sec, L"ScheduleGradualEnabled", 0) != 0);
        cfg.scheduleGradualDurationMin = (std::clamp)(iniFile.GetInt(sec, L"ScheduleGradualDurationMin", 15), 1, 60);
        cfg.scheduleMoreEnabled = (iniFile.GetInt(sec, L"ScheduleMoreEnabled", 0) != 0);
        cfg.scheduleMoreCount = (std::clamp)(iniFile.GetInt(sec, L"ScheduleMoreCount", 1), 1, 10);
        for (int i = 0; i < 10; ++i) {
            std::wstring prefix = L"ScheduleExtra" + std::to_wstring(i + 1);
            cfg.scheduleExtraSlots[i].hour = (std::clamp)(iniFile.GetInt(sec, (prefix + L"Hour").c_str(), 12), 0, 23);
            cfg.scheduleExtraSlots[i].minute = (std::clamp)(iniFile.GetInt(sec, (prefix + L"Minute").c_str(), 0), 0, 59);
            cfg.scheduleExtraSlots[i].brightness = (std::clamp)(iniFile.GetInt(sec, (prefix + L"Brightness").c_str(), 50), 0, 100);
        }
        cfg.scheduleBatteryEnabled = (iniFile.GetInt(sec, L"ScheduleBatteryEnabled", 0) != 0);
        cfg.scheduleBatteryShowOsd = (iniFile.GetInt(sec, L"ScheduleBatteryShowOsd", 1) != 0);
        cfg.scheduleBatteryBrightness = (std::clamp)(iniFile.GetInt(sec, L"ScheduleBatteryBrightness", 30), 0, 100);
        cfg.scheduleBatteryRestoreMode = (std::clamp)(iniFile.GetInt(sec, L"ScheduleBatteryRestoreMode", 0), 0, 2);
        cfg.scheduleBatteryRestoreBrightness = (std::clamp)(iniFile.GetInt(sec, L"ScheduleBatteryRestoreBrightness", 70), 0, 100);
        cfg.scheduleEnergySaverEnabled = (iniFile.GetInt(sec, L"ScheduleEnergySaverEnabled", 0) != 0);
        cfg.scheduleEnergySaverShowOsd = (iniFile.GetInt(sec, L"ScheduleEnergySaverShowOsd", 1) != 0);
        cfg.scheduleEnergySaverBrightness = (std::clamp)(iniFile.GetInt(sec, L"ScheduleEnergySaverBrightness", 30), 0, 100);
        cfg.scheduleEnergySaverRestoreMode = (std::clamp)(iniFile.GetInt(sec, L"ScheduleEnergySaverRestoreMode", 0), 0, 2);
        cfg.scheduleEnergySaverRestoreBrightness = (std::clamp)(iniFile.GetInt(sec, L"ScheduleEnergySaverRestoreBrightness", 70), 0, 100);
        cfg.scheduleEnergyMode = (std::clamp)(iniFile.GetInt(sec, L"ScheduleEnergyMode", 1), 1, 2);
        cfg.scheduleEnergyDayBrightness = (std::clamp)(iniFile.GetInt(sec, L"ScheduleEnergyDayBrightness", 30), 0, 100);
        cfg.scheduleEnergyNightBrightness = (std::clamp)(iniFile.GetInt(sec, L"ScheduleEnergyNightBrightness", 20), 0, 100);
        cfg.scheduleEnergyDayHour = (std::clamp)(iniFile.GetInt(sec, L"ScheduleEnergyDayHour", 7), 0, 23);
        cfg.scheduleEnergyDayMinute = (std::clamp)(iniFile.GetInt(sec, L"ScheduleEnergyDayMinute", 0), 0, 59);
        cfg.scheduleEnergyNightHour = (std::clamp)(iniFile.GetInt(sec, L"ScheduleEnergyNightHour", 19), 0, 23);
        cfg.scheduleEnergyNightMinute = (std::clamp)(iniFile.GetInt(sec, L"ScheduleEnergyNightMinute", 0), 0, 59);
        cfg.scheduleEnergyMoreEnabled = (iniFile.GetInt(sec, L"ScheduleEnergyMoreEnabled", 0) != 0);
        cfg.scheduleEnergyMoreCount = (std::clamp)(iniFile.GetInt(sec, L"ScheduleEnergyMoreCount", 1), 1, 10);
        for (int i = 0; i < 10; ++i) {
            std::wstring prefix = L"ScheduleEnergyExtra" + std::to_wstring(i + 1);
            cfg.scheduleEnergyExtraSlots[i].hour = (std::clamp)(iniFile.GetInt(sec, (prefix + L"Hour").c_str(), 12), 0, 23);
            cfg.scheduleEnergyExtraSlots[i].minute = (std::clamp)(iniFile.GetInt(sec, (prefix + L"Minute").c_str(), 0), 0, 59);
            cfg.scheduleEnergyExtraSlots[i].brightness = (std::clamp)(iniFile.GetInt(sec, (prefix + L"Brightness").c_str(), 30), 0, 100);
        }
        cfg.scheduleUseEnergyLevelsOnPowerRules = (iniFile.GetInt(sec, L"ScheduleUseEnergyLevelsOnPowerRules", 0) != 0);

        cfg.cachedBrightness = (std::clamp)(iniFile.GetInt(sec, L"CachedBrightness", cachedBrightness), 0, 100);
        cfg.preBatteryBrightness = (std::clamp)(iniFile.GetInt(sec, L"PreBatteryBrightness", -1), -1, 100);
        cfg.preEnergySaverBrightness = (std::clamp)(iniFile.GetInt(sec, L"PreEnergySaverBrightness", -1), -1, 100);
        monitorConfigs[monId] = cfg;
    }

    if (!isImport && GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Save();
    }
    return true;
}

void AppSettings::Save() const {
    ExportToFile(GetIniFilePath());
}

bool AppSettings::ExportToFile(const std::wstring& path) const {
    if (path.empty()) return false;
    std::lock_guard<std::recursive_mutex> lock(GetMutex());
    const std::wstring& ini = path;

    std::wstring out;
    out.reserve(8192);
    out.push_back(L'\xFEFF'); // UTF-16LE BOM for GetPrivateProfile*W

    auto addSec = [&](const wchar_t* secName) {
        if (out.size() > 1) out += L"\r\n";
        out += L"[";
        out += secName;
        out += L"]\r\n";
    };
    auto addLine = [&](const wchar_t* key, const std::wstring& val) {
        out += key;
        out += L"=";
        out += val;
        out += L"\r\n";
    };

    addSec(L"General");
    addLine(L"AppTheme", std::to_wstring(appTheme));
    addLine(L"TransparencyEnabled", transparencyEnabled ? L"1" : L"0");
    addLine(L"Language", language);
    addLine(L"AutoCheckUpdates", autoCheckUpdates ? L"1" : L"0");
    addLine(L"LastUpdateCheck", std::to_wstring(lastUpdateCheckUnix));
    addLine(L"SkippedUpdateVersion", skippedUpdateVersion);

    std::wstring cfgIds;
    for (const auto& kv : monitorConfigs) {
        if (!cfgIds.empty()) cfgIds += L";";
        cfgIds += kv.first;
    }

    addSec(L"Monitors");
    addLine(L"MainId", mainMonitorId);
    addLine(L"ShowSeparateInMultiFlyout", showSeparateInMultiFlyout ? L"1" : L"0");
    addLine(L"DisableTurnedOffControl", disableTurnedOffControl ? L"1" : L"0");
    addLine(L"ConfiguredIds", cfgIds);

    addSec(L"Hotkeys");
    addLine(L"AdjustEnabled", hotkeyAdjustEnabled ? L"1" : L"0");
    addLine(L"AdjustShowOsd", hotkeyAdjustShowOsd ? L"1" : L"0");
    addLine(L"KeyUp", std::to_wstring(hotkeyUpKey));
    addLine(L"ModsUp", std::to_wstring(hotkeyUpMods));
    addLine(L"KeyDown", std::to_wstring(hotkeyDownKey));
    addLine(L"ModsDown", std::to_wstring(hotkeyDownMods));
    addLine(L"PresetsEnabled", hotkeyPresetsEnabled ? L"1" : L"0");
    addLine(L"PresetsShowOsd", hotkeyPresetsShowOsd ? L"1" : L"0");
    addLine(L"KeyPreset1", std::to_wstring(hotkeyPreset1Key));
    addLine(L"ModsPreset1", std::to_wstring(hotkeyPreset1Mods));
    addLine(L"Preset1Brightness", std::to_wstring(hotkeyPreset1Brightness));
    addLine(L"KeyPreset2", std::to_wstring(hotkeyPreset2Key));
    addLine(L"ModsPreset2", std::to_wstring(hotkeyPreset2Mods));
    addLine(L"Preset2Brightness", std::to_wstring(hotkeyPreset2Brightness));
    addLine(L"PresetToggleEnabled", hotkeyPresetToggleEnabled ? L"1" : L"0");
    addLine(L"PresetToggleShowOsd", hotkeyPresetToggleShowOsd ? L"1" : L"0");
    addLine(L"KeyPresetToggle", std::to_wstring(hotkeyPresetToggleKey));
    addLine(L"ModsPresetToggle", std::to_wstring(hotkeyPresetToggleMods));
    addLine(L"PresetToggle1Brightness", std::to_wstring(hotkeyPresetToggle1Brightness));
    addLine(L"PresetToggle2Brightness", std::to_wstring(hotkeyPresetToggle2Brightness));
    addLine(L"Step", std::to_wstring(hotkeyStep));
    addLine(L"RepeatIntervalMs", std::to_wstring(hotkeyRepeatIntervalMs));

    addSec(L"Delay");
    addLine(L"Enabled", hotkeyDelayEnabled ? L"1" : L"0");
    addLine(L"WaitTimeMs", std::to_wstring(hotkeyDelayMs));
    addLine(L"DisableWmiLimits", disableWmiDelayLimits ? L"1" : L"0");
    addLine(L"DisableHdrLimits", disableHdrDelayLimits ? L"1" : L"0");

    addSec(L"Overlay");
    addLine(L"Theme", std::to_wstring(overlayTheme));
    addLine(L"TimeoutMs", std::to_wstring(overlayTimeoutMs));
    addLine(L"SuppressOnDnd", osdSuppressOnDnd ? L"1" : L"0");
    addLine(L"ShowAnimation", osdShowAnimation ? L"1" : L"0");
    addLine(L"AnimateIcon", osdAnimateIcon ? L"1" : L"0");
    addLine(L"AboveWindowsOsd", osdAboveWindowsOsd ? L"1" : L"0");
    addLine(L"UseWindowsAccent", overlayUseWindowsAccent ? L"1" : L"0");
    addLine(L"AccentColor", FormatColor(overlayAccentColor));
    addLine(L"UseDualColors", overlayUseDualColors ? L"1" : L"0");
    addLine(L"AccentColorDark", FormatColor(overlayAccentColorDark));

    addSec(L"Tray");
    addLine(L"PercentageMode", std::to_wstring(trayPercentageMode));
    addLine(L"IconColor", FormatColor(trayIconColor));
    addLine(L"UseDualColors", trayIconUseDualColors ? L"1" : L"0");
    addLine(L"IconColorDark", FormatColor(trayIconColorDark));
    addLine(L"UseDualCustomIcons", trayIconUseDualCustomIcons ? L"1" : L"0");
    addLine(L"CustomIcon", trayCustomIcon);
    addLine(L"CustomIconDark", trayCustomIconDark);
    addLine(L"Font", trayFont);
    addLine(L"FontWeight", std::to_wstring(trayFontWeight));
    addLine(L"FontSize", std::to_wstring(trayFontSize));
    addLine(L"FontSize100", std::to_wstring(trayFontSize100));
    addLine(L"YOffset", FormatYOffset(trayYOffset, trayYOffsetUseComma));
    addLine(L"WheelEnabled", trayWheelEnabled ? L"1" : L"0");
    addLine(L"WheelStep", std::to_wstring(trayWheelStep));
    addLine(L"WheelShowOsd", trayWheelShowOsd ? L"1" : L"0");
    addLine(L"MainWheelEnabled", trayMainWheelEnabled ? L"1" : L"0");
    addLine(L"MainWheelKey", std::to_wstring(trayMainWheelKey));
    addLine(L"MainWheelMods", std::to_wstring(trayMainWheelMods));
    addLine(L"MainWheelStep", std::to_wstring(trayMainWheelStep));
    addLine(L"MainWheelShowOsd", trayMainWheelShowOsd ? L"1" : L"0");
    addLine(L"WheelDelayEnabled", trayWheelDelayEnabled ? L"1" : L"0");
    addLine(L"WheelWaitTimeMs", std::to_wstring(trayWheelDelayMs));
    addLine(L"MiddleClickEnabled", trayMiddleClickEnabled ? L"1" : L"0");
    addLine(L"MiddleClickShowOsd", trayMiddleClickShowOsd ? L"1" : L"0");
    addLine(L"MiddleClickBrightness", std::to_wstring(trayMiddleClickBrightness));

    addSec(L"Flyout");
    addLine(L"UseWindowsAccent", flyoutUseWindowsAccent ? L"1" : L"0");
    addLine(L"AccentColor", FormatColor(flyoutAccentColor));
    addLine(L"UseDualColors", flyoutUseDualColors ? L"1" : L"0");
    addLine(L"AccentColorDark", FormatColor(flyoutAccentColorDark));
    addLine(L"ScrollEnabled", flyoutScrollEnabled ? L"1" : L"0");
    addLine(L"ScrollStep", std::to_wstring(flyoutScrollStep));
    addLine(L"KeyboardEnabled", flyoutKeyboardEnabled ? L"1" : L"0");
    addLine(L"ScrollDelayEnabled", flyoutScrollDelayEnabled ? L"1" : L"0");
    addLine(L"ScrollWaitTimeMs", std::to_wstring(flyoutScrollDelayMs));
    addLine(L"ButtonDelayEnabled", flyoutButtonDelayEnabled ? L"1" : L"0");
    addLine(L"ButtonWaitTimeMs", std::to_wstring(flyoutButtonDelayMs));

    addSec(L"State");
    addLine(L"Brightness", std::to_wstring(cachedBrightness));
    addLine(L"SettingsWindowHasPlacement", settingsWindowHasPlacement ? L"1" : L"0");
    addLine(L"SettingsWindowX", std::to_wstring(settingsWindowX));
    addLine(L"SettingsWindowY", std::to_wstring(settingsWindowY));
    addLine(L"SettingsWindowWidth", std::to_wstring(settingsWindowWidth));
    addLine(L"SettingsWindowHeight", std::to_wstring(settingsWindowHeight));
    addLine(L"SettingsWindowMaximized", settingsWindowMaximized ? L"1" : L"0");

    for (const auto& kv : monitorConfigs) {
        const std::wstring sec = L"Monitor_" + kv.first;
        const MonitorControlConfig& cfg = kv.second;
        addSec(sec.c_str());
        addLine(L"Enabled", cfg.enabled ? L"1" : L"0");
        addLine(L"CustomName", cfg.customName);
        addLine(L"ControlMode", std::to_wstring(cfg.controlMode));
        addLine(L"Offset", std::to_wstring(cfg.offset));
        addLine(L"MinBrightnessPct", std::to_wstring(cfg.minBrightnessPct));
        addLine(L"MaxBrightnessPct", std::to_wstring(cfg.maxBrightnessPct));
        addLine(L"SyncOverscrollMax", cfg.syncOverscrollMax ? L"1" : L"0");
        addLine(L"SyncOverscrollMin", cfg.syncOverscrollMin ? L"1" : L"0");
        addLine(L"ForceLowLevelVcp10", cfg.forceLowLevelVcp10 ? L"1" : L"0");
        addLine(L"BlockDdcCi", cfg.blockDdcCi ? L"1" : L"0");
        addLine(L"PreferDdcOverHdr", cfg.preferDdcOverHdr ? L"1" : L"0");
        addLine(L"HotkeyAdjustEnabled", cfg.hotkeyAdjustEnabled ? L"1" : L"0");
        addLine(L"HotkeyAdjustShowOsd", cfg.hotkeyAdjustShowOsd ? L"1" : L"0");
        addLine(L"HotkeyUpMods", std::to_wstring(cfg.hotkeyUpMods));
        addLine(L"HotkeyUpKey", std::to_wstring(cfg.hotkeyUpKey));
        addLine(L"HotkeyDownMods", std::to_wstring(cfg.hotkeyDownMods));
        addLine(L"HotkeyDownKey", std::to_wstring(cfg.hotkeyDownKey));
        addLine(L"HotkeyPresetsEnabled", cfg.hotkeyPresetsEnabled ? L"1" : L"0");
        addLine(L"HotkeyPresetsShowOsd", cfg.hotkeyPresetsShowOsd ? L"1" : L"0");
        addLine(L"HotkeyPreset1Mods", std::to_wstring(cfg.hotkeyPreset1Mods));
        addLine(L"HotkeyPreset1Key", std::to_wstring(cfg.hotkeyPreset1Key));
        addLine(L"HotkeyPreset1Brightness", std::to_wstring(cfg.hotkeyPreset1Brightness));
        addLine(L"HotkeyPreset2Mods", std::to_wstring(cfg.hotkeyPreset2Mods));
        addLine(L"HotkeyPreset2Key", std::to_wstring(cfg.hotkeyPreset2Key));
        addLine(L"HotkeyPreset2Brightness", std::to_wstring(cfg.hotkeyPreset2Brightness));
        addLine(L"HotkeyPresetToggleEnabled", cfg.hotkeyPresetToggleEnabled ? L"1" : L"0");
        addLine(L"HotkeyPresetToggleShowOsd", cfg.hotkeyPresetToggleShowOsd ? L"1" : L"0");
        addLine(L"HotkeyPresetToggleMods", std::to_wstring(cfg.hotkeyPresetToggleMods));
        addLine(L"HotkeyPresetToggleKey", std::to_wstring(cfg.hotkeyPresetToggleKey));
        addLine(L"HotkeyPresetToggle1Brightness", std::to_wstring(cfg.hotkeyPresetToggle1Brightness));
        addLine(L"HotkeyPresetToggle2Brightness", std::to_wstring(cfg.hotkeyPresetToggle2Brightness));
        addLine(L"HotkeyStep", std::to_wstring(cfg.hotkeyStep));
        addLine(L"OsdUseWindowsAccent", cfg.overlayUseWindowsAccent ? L"1" : L"0");
        addLine(L"OsdAccentColor", FormatColor(cfg.overlayAccentColor));
        addLine(L"OsdUseDualColors", cfg.overlayUseDualColors ? L"1" : L"0");
        addLine(L"OsdAccentColorDark", FormatColor(cfg.overlayAccentColorDark));
        addLine(L"TrayPercentageMode", std::to_wstring(cfg.trayPercentageMode));
        addLine(L"TrayIconColor", FormatColor(cfg.trayIconColor));
        addLine(L"TrayUseDualColors", cfg.trayIconUseDualColors ? L"1" : L"0");
        addLine(L"TrayIconColorDark", FormatColor(cfg.trayIconColorDark));
        addLine(L"TrayUseDualCustomIcons", cfg.trayIconUseDualCustomIcons ? L"1" : L"0");
        addLine(L"TrayCustomIcon", cfg.trayCustomIcon);
        addLine(L"TrayCustomIconDark", cfg.trayCustomIconDark);
        addLine(L"TrayFont", cfg.trayFont);
        addLine(L"TrayFontWeight", std::to_wstring(cfg.trayFontWeight));
        addLine(L"TrayFontSize", std::to_wstring(cfg.trayFontSize));
        addLine(L"TrayFontSize100", std::to_wstring(cfg.trayFontSize100));
        addLine(L"TrayYOffset", FormatYOffset(cfg.trayYOffset, cfg.trayYOffsetUseComma));
        addLine(L"TrayWheelEnabled", cfg.trayWheelEnabled ? L"1" : L"0");
        addLine(L"TrayWheelStep", std::to_wstring(cfg.trayWheelStep));
        addLine(L"TrayWheelShowOsd", cfg.trayWheelShowOsd ? L"1" : L"0");
        addLine(L"TrayMainWheelEnabled", cfg.trayMainWheelEnabled ? L"1" : L"0");
        addLine(L"TrayMainWheelKey", std::to_wstring(cfg.trayMainWheelKey));
        addLine(L"TrayMainWheelMods", std::to_wstring(cfg.trayMainWheelMods));
        addLine(L"TrayMainWheelStep", std::to_wstring(cfg.trayMainWheelStep));
        addLine(L"TrayMainWheelShowOsd", cfg.trayMainWheelShowOsd ? L"1" : L"0");
        addLine(L"TrayMiddleClickEnabled", cfg.trayMiddleClickEnabled ? L"1" : L"0");
        addLine(L"TrayMiddleClickShowOsd", cfg.trayMiddleClickShowOsd ? L"1" : L"0");
        addLine(L"TrayMiddleClickBrightness", std::to_wstring(cfg.trayMiddleClickBrightness));
        addLine(L"FlyoutUseWindowsAccent", cfg.flyoutUseWindowsAccent ? L"1" : L"0");
        addLine(L"FlyoutAccentColor", FormatColor(cfg.flyoutAccentColor));
        addLine(L"FlyoutUseDualColors", cfg.flyoutUseDualColors ? L"1" : L"0");
        addLine(L"FlyoutAccentColorDark", FormatColor(cfg.flyoutAccentColorDark));
        addLine(L"FlyoutScrollEnabled", cfg.flyoutScrollEnabled ? L"1" : L"0");
        addLine(L"FlyoutScrollStep", std::to_wstring(cfg.flyoutScrollStep));
        addLine(L"ScheduleEnabled", cfg.scheduleEnabled ? L"1" : L"0");
        addLine(L"ScheduleMode", std::to_wstring((cfg.scheduleMode == 2) ? 2 : 1));
        addLine(L"ScheduleSunSource", std::to_wstring(cfg.scheduleSunSource));
        addLine(L"ScheduleDayHour", std::to_wstring(cfg.scheduleDayHour));
        addLine(L"ScheduleDayMinute", std::to_wstring(cfg.scheduleDayMinute));
        addLine(L"ScheduleNightHour", std::to_wstring(cfg.scheduleNightHour));
        addLine(L"ScheduleNightMinute", std::to_wstring(cfg.scheduleNightMinute));
        addLine(L"ScheduleDayBrightness", std::to_wstring(cfg.scheduleDayBrightness));
        addLine(L"ScheduleNightBrightness", std::to_wstring(cfg.scheduleNightBrightness));
        addLine(L"ScheduleLatitude", std::to_wstring(cfg.scheduleLatitude));
        addLine(L"ScheduleLongitude", std::to_wstring(cfg.scheduleLongitude));
        addLine(L"ScheduleSunriseOffset", std::to_wstring(cfg.scheduleSunriseOffset));
        addLine(L"ScheduleSunsetOffset", std::to_wstring(cfg.scheduleSunsetOffset));
        addLine(L"ScheduleShowOsd", cfg.scheduleShowOsd ? L"1" : L"0");
        addLine(L"ScheduleGradualEnabled", cfg.scheduleGradualEnabled ? L"1" : L"0");
        addLine(L"ScheduleGradualDurationMin", std::to_wstring((std::clamp)(cfg.scheduleGradualDurationMin, 1, 60)));
        addLine(L"ScheduleMoreEnabled", cfg.scheduleMoreEnabled ? L"1" : L"0");
        addLine(L"ScheduleMoreCount", std::to_wstring((std::clamp)(cfg.scheduleMoreCount, 1, 10)));
        for (int i = 0; i < 10; ++i) {
            std::wstring prefix = L"ScheduleExtra" + std::to_wstring(i + 1);
            addLine((prefix + L"Hour").c_str(), std::to_wstring(cfg.scheduleExtraSlots[i].hour));
            addLine((prefix + L"Minute").c_str(), std::to_wstring(cfg.scheduleExtraSlots[i].minute));
            addLine((prefix + L"Brightness").c_str(), std::to_wstring(cfg.scheduleExtraSlots[i].brightness));
        }
        addLine(L"ScheduleBatteryEnabled", cfg.scheduleBatteryEnabled ? L"1" : L"0");
        addLine(L"ScheduleBatteryShowOsd", cfg.scheduleBatteryShowOsd ? L"1" : L"0");
        addLine(L"ScheduleBatteryBrightness", std::to_wstring(cfg.scheduleBatteryBrightness));
        addLine(L"ScheduleBatteryRestoreMode", std::to_wstring(cfg.scheduleBatteryRestoreMode));
        addLine(L"ScheduleBatteryRestoreBrightness", std::to_wstring(cfg.scheduleBatteryRestoreBrightness));
        addLine(L"ScheduleEnergySaverEnabled", cfg.scheduleEnergySaverEnabled ? L"1" : L"0");
        addLine(L"ScheduleEnergySaverShowOsd", cfg.scheduleEnergySaverShowOsd ? L"1" : L"0");
        addLine(L"ScheduleEnergySaverBrightness", std::to_wstring(cfg.scheduleEnergySaverBrightness));
        addLine(L"ScheduleEnergySaverRestoreMode", std::to_wstring(cfg.scheduleEnergySaverRestoreMode));
        addLine(L"ScheduleEnergySaverRestoreBrightness", std::to_wstring(cfg.scheduleEnergySaverRestoreBrightness));
        addLine(L"ScheduleEnergyMode", std::to_wstring(cfg.scheduleEnergyMode));
        addLine(L"ScheduleEnergyDayBrightness", std::to_wstring(cfg.scheduleEnergyDayBrightness));
        addLine(L"ScheduleEnergyNightBrightness", std::to_wstring(cfg.scheduleEnergyNightBrightness));
        addLine(L"ScheduleEnergyDayHour", std::to_wstring(cfg.scheduleEnergyDayHour));
        addLine(L"ScheduleEnergyDayMinute", std::to_wstring(cfg.scheduleEnergyDayMinute));
        addLine(L"ScheduleEnergyNightHour", std::to_wstring(cfg.scheduleEnergyNightHour));
        addLine(L"ScheduleEnergyNightMinute", std::to_wstring(cfg.scheduleEnergyNightMinute));
        addLine(L"ScheduleEnergyMoreEnabled", cfg.scheduleEnergyMoreEnabled ? L"1" : L"0");
        addLine(L"ScheduleEnergyMoreCount", std::to_wstring((std::clamp)(cfg.scheduleEnergyMoreCount, 1, 10)));
        for (int i = 0; i < 10; ++i) {
            std::wstring prefix = L"ScheduleEnergyExtra" + std::to_wstring(i + 1);
            addLine((prefix + L"Hour").c_str(), std::to_wstring(cfg.scheduleEnergyExtraSlots[i].hour));
            addLine((prefix + L"Minute").c_str(), std::to_wstring(cfg.scheduleEnergyExtraSlots[i].minute));
            addLine((prefix + L"Brightness").c_str(), std::to_wstring(cfg.scheduleEnergyExtraSlots[i].brightness));
        }
        addLine(L"ScheduleUseEnergyLevelsOnPowerRules", cfg.scheduleUseEnergyLevelsOnPowerRules ? L"1" : L"0");
        addLine(L"CachedBrightness", std::to_wstring(cfg.cachedBrightness));
        if (cfg.preBatteryBrightness >= 0) {
            addLine(L"PreBatteryBrightness", std::to_wstring(cfg.preBatteryBrightness));
        }
        if (cfg.preEnergySaverBrightness >= 0) {
            addLine(L"PreEnergySaverBrightness", std::to_wstring(cfg.preEnergySaverBrightness));
        }
    }

    std::wstring tmpIni = ini + L".tmp";
    HANDLE hFile = CreateFileW(tmpIni.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD bytesToWrite = static_cast<DWORD>(out.size() * sizeof(wchar_t));
    DWORD written = 0;
    BOOL ok = WriteFile(hFile, out.data(), bytesToWrite, &written, NULL);
    BOOL flushed = (ok != FALSE && written == bytesToWrite) ? FlushFileBuffers(hFile) : FALSE;
    CloseHandle(hFile);
    if (!flushed) {
        DeleteFileW(tmpIni.c_str());
        return false;
    }
    if (!MoveFileExW(tmpIni.c_str(), ini.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpIni.c_str());
        return false;
    }
    return true;
}

bool AppSettings::IsStartWithWindowsEnabled() {
    HKEY hKey = NULL;
    LONG res = RegOpenKeyExW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
        0,
        KEY_READ,
        &hKey
    );
    if (res != ERROR_SUCCESS) return false;

    DWORD type = 0;
    DWORD dataSize = 0;
    res = RegQueryValueExW(hKey, L"ClickBrightness", NULL, &type, NULL, &dataSize);
    RegCloseKey(hKey);

    return (res == ERROR_SUCCESS);
}

bool AppSettings::IsInstalledInProgramFiles() {
    wchar_t exePath[MAX_PATH] = { 0 };
    DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;

    auto checkFolder = [&](REFKNOWNFOLDERID rfid) -> bool {
        PWSTR pPath = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(rfid, 0, NULL, &pPath)) && pPath) {
            std::wstring folder = pPath;
            CoTaskMemFree(pPath);
            if (!folder.empty() && folder.back() != L'\\') folder += L'\\';
            if (folder.length() <= wcslen(exePath) && _wcsnicmp(exePath, folder.c_str(), folder.length()) == 0) {
                return true;
            }
        }
        return false;
    };

    if (checkFolder(FOLDERID_ProgramFiles)) return true;
    if (checkFolder(FOLDERID_ProgramFilesX86)) return true;
    if (checkFolder(FOLDERID_ProgramFilesX64)) return true;

    // Fallback: check environment variables ProgramFiles, ProgramFiles(x86), ProgramW6432
    auto checkEnvVar = [&](const wchar_t* name) -> bool {
        wchar_t envBuf[MAX_PATH] = { 0 };
        DWORD envLen = GetEnvironmentVariableW(name, envBuf, MAX_PATH);
        if (envLen > 0 && envLen < MAX_PATH && envBuf[0] != L'\0') {
            std::wstring pf(envBuf, envLen);
            if (!pf.empty() && pf.back() != L'\\') pf += L'\\';
            if (pf.length() <= wcslen(exePath) && _wcsnicmp(exePath, pf.c_str(), pf.length()) == 0) {
                return true;
            }
        }
        return false;
    };
    if (checkEnvVar(L"ProgramFiles")) return true;
    if (checkEnvVar(L"ProgramFiles(x86)")) return true;
    if (checkEnvVar(L"ProgramW6432")) return true;

    // Also recognize custom MSI install directories recorded by the installer.
    auto checkInstalledRegDir = [&](REGSAM viewFlag) -> bool {
        HKEY hKey = NULL;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\andris155\\ClickBrightness", 0, KEY_READ | viewFlag, &hKey) != ERROR_SUCCESS) {
            return false;
        }
        DWORD type = 0;
        DWORD size = 0;
        LONG res = RegQueryValueExW(hKey, L"InstallDir", NULL, &type, NULL, &size);
        if (res != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || size < sizeof(wchar_t)) {
            RegCloseKey(hKey);
            return false;
        }
        std::wstring installDir(size / sizeof(wchar_t), L'\0');
        res = RegQueryValueExW(hKey, L"InstallDir", NULL, &type, reinterpret_cast<LPBYTE>(installDir.data()), &size);
        RegCloseKey(hKey);
        if (res != ERROR_SUCCESS) {
            return false;
        }
        while (!installDir.empty() && installDir.back() == L'\0') installDir.pop_back();
        if (installDir.empty()) return false;
        if (installDir.back() != L'\\' && installDir.back() != L'/') installDir += L'\\';

        std::wstring exeDir(exePath, len);
        size_t slash = exeDir.find_last_of(L"\\/");
        if (slash == std::wstring::npos) return false;
        exeDir.resize(slash + 1);
        return (_wcsicmp(exeDir.c_str(), installDir.c_str()) == 0);
    };
    if (checkInstalledRegDir(KEY_WOW64_64KEY)) return true;
    if (checkInstalledRegDir(0)) return true;

    return false;
}

bool AppSettings::SetStartWithWindows(bool enable) {
    if (!IsInstalledInProgramFiles() || g_Settings.IsSimulatedMode()) {
        // Block changes when not installed in Program Files without touching existing registry entries
        return false;
    }

    HKEY hKey = NULL;
    LONG res = RegOpenKeyExW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
        0,
        KEY_SET_VALUE,
        &hKey
    );
    if (res != ERROR_SUCCESS) return false;

    if (enable) {
        wchar_t exePath[MAX_PATH];
        DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            std::wstring quoted = L"\"" + std::wstring(exePath) + L"\"";
            res = RegSetValueExW(
                hKey,
                L"ClickBrightness",
                0,
                REG_SZ,
                reinterpret_cast<const BYTE*>(quoted.c_str()),
                static_cast<DWORD>((quoted.length() + 1) * sizeof(wchar_t))
            );
        } else {
            res = ERROR_BAD_PATHNAME;
        }
    } else {
        res = RegDeleteValueW(hKey, L"ClickBrightness");
        if (res == ERROR_FILE_NOT_FOUND) {
            res = ERROR_SUCCESS;
        }
    }

    RegCloseKey(hKey);
    return (res == ERROR_SUCCESS);
}

std::wstring AppSettings::FormatYOffset(float val, bool useComma) {
    wchar_t buf[32];
    if (std::abs(val - std::round(val)) < 0.005f) {
        swprintf_s(buf, L"%d", (int)std::round(val));
    } else {
        swprintf_s(buf, L"%.2f", val);
        size_t len = wcslen(buf);
        while (len > 0 && buf[len - 1] == L'0') {
            buf[--len] = L'\0';
        }
        if (len > 0 && buf[len - 1] == L'.') {
            buf[--len] = L'\0';
        }
    }
    std::wstring res = buf;
    if (useComma) {
        for (wchar_t& ch : res) {
            if (ch == L'.') ch = L',';
        }
    }
    return res;
}

float AppSettings::ParseYOffset(const std::wstring& str, bool* outUseComma) {
    if (str.empty()) return 0.0f;
    bool hasComma = (str.find(L',') != std::wstring::npos);
    if (outUseComma) {
        if (hasComma) {
            *outUseComma = true;
        } else if (str.find(L'.') != std::wstring::npos) {
            *outUseComma = false;
        }
    }
    std::wstring normalized = str;
    for (wchar_t& ch : normalized) {
        if (ch == L',') ch = L'.';
    }
    wchar_t* endPtr = nullptr;
    float val = wcstof(normalized.c_str(), &endPtr);
    if (endPtr == normalized.c_str() || !std::isfinite(val)) return 0.0f;
    if (val < -10.0f) val = -10.0f;
    if (val > 10.0f) val = 10.0f;
    return val;
}

COLORREF AppSettings::ParseColor(const std::wstring& str, COLORREF defaultColor) {
    if (str.empty()) return defaultColor;

    size_t first = str.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return defaultColor;
    size_t last = str.find_last_not_of(L" \t\r\n");
    std::wstring s = str.substr(first, last - first + 1);

    if (s.find(L',') != std::wstring::npos) {
        int r = 0, g = 0, b = 0;
        if (swscanf_s(s.c_str(), L"%d , %d , %d", &r, &g, &b) == 3) {
            r = (std::max)(0, (std::min)(255, r));
            g = (std::max)(0, (std::min)(255, g));
            b = (std::max)(0, (std::min)(255, b));
            return RGB(r, g, b);
        }
    }

    if (s.rfind(L"#", 0) == 0) {
        s = s.substr(1);
    } else if (s.rfind(L"0x", 0) == 0 || s.rfind(L"0X", 0) == 0) {
        s = s.substr(2);
    }

    if (s.length() == 6) {
        wchar_t* endPtr = nullptr;
        unsigned long val = wcstoul(s.c_str(), &endPtr, 16);
        if (endPtr == s.c_str() + s.length()) {
            int r = (val >> 16) & 0xFF;
            int g = (val >> 8) & 0xFF;
            int b = val & 0xFF;
            return RGB(r, g, b);
        }
    } else if (s.length() == 3) {
        wchar_t* endPtr = nullptr;
        unsigned long val = wcstoul(s.c_str(), &endPtr, 16);
        if (endPtr == s.c_str() + s.length()) {
            int r = ((val >> 8) & 0xF) * 17;
            int g = ((val >> 4) & 0xF) * 17;
            int b = (val & 0xF) * 17;
            return RGB(r, g, b);
        }
    }

    return defaultColor;
}

std::wstring AppSettings::FormatColor(COLORREF c) {
    wchar_t buf[16];
    swprintf_s(buf, L"#%02X%02X%02X", GetRValue(c), GetGValue(c), GetBValue(c));
    return buf;
}

bool AppSettings::IsMonitorSelected(const std::wstring& monitorId) const {
    std::lock_guard<std::recursive_mutex> lock(GetMutex());
    auto it = FindMonitorConfigInsensitive(monitorConfigs, monitorId);
    if (it != monitorConfigs.end()) {
        return it->second.enabled;
    }
    return true;
}

bool AppSettings::IsDdcModelBlocked(const std::wstring& modelId) const {
    if (modelId.empty()) return false;
    std::lock_guard<std::recursive_mutex> lock(GetMutex());
    for (const auto& kv : monitorConfigs) {
        if (!kv.second.blockDdcCi) continue;
        std::wstring key = kv.first;
        size_t hashPos = key.find(L'#');
        if (hashPos != std::wstring::npos) {
            key = key.substr(0, hashPos);
        }
        if (!key.empty() && _wcsicmp(key.c_str(), modelId.c_str()) == 0) {
            return true;
        }
    }
    return false;
}

std::wstring AppSettings::SanitizeMonitorName(const std::wstring& name, size_t maxLen) {
    std::wstring s;
    s.reserve(name.size());
    for (wchar_t ch : name) {
        if (ch != L'\r' && ch != L'\n') {
            s.push_back(ch);
        }
    }
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    if (maxLen > 0 && s.length() > maxLen) {
        s.resize(maxLen);
    }
    return s;
}

MonitorControlConfig& AppSettings::GetOrCreateMonitorConfig(const std::wstring& monitorId, const std::wstring& defaultName) {
    std::lock_guard<std::recursive_mutex> lock(GetMutex());
    auto it = FindMonitorConfigInsensitive(monitorConfigs, monitorId);
    if (it != monitorConfigs.end()) {
        if (it->second.customName.empty() && !defaultName.empty()) {
            it->second.customName = SanitizeMonitorName(defaultName);
        }
        return it->second;
    }
    MonitorControlConfig cfg;
    CopyCustomizationToMonitor(cfg);
    if (!mainMonitorId.empty() && _wcsicmp(monitorId.c_str(), mainMonitorId.c_str()) != 0) {
        ClearHotkeys(cfg);
        cfg.trayPercentageMode = 0; // Non-main Sync monitors default to Follow Windows tray icon
    }
    cfg.enabled = true;
    cfg.customName = SanitizeMonitorName(defaultName);
    cfg.controlMode = 0;
    cfg.offset = 0;
    monitorConfigs[monitorId] = cfg;
    return monitorConfigs[monitorId];
}

std::optional<MonitorControlConfig> AppSettings::FindMonitorConfig(const std::wstring& monitorId) const {
    std::lock_guard<std::recursive_mutex> lock(GetMutex());
    auto it = FindMonitorConfigInsensitive(monitorConfigs, monitorId);
    if (it != monitorConfigs.end()) {
        return it->second;
    }
    return std::nullopt;
}

void AppSettings::SetMonitorCachedBrightness(const std::wstring& monitorId, int brightness) {
    std::lock_guard<std::recursive_mutex> lock(GetMutex());
    auto it = FindMonitorConfigInsensitive(monitorConfigs, monitorId);
    if (it != monitorConfigs.end()) {
        it->second.cachedBrightness = (std::clamp)(brightness, 0, 100);
    }
}

void AppSettings::ClearHotkeys(MonitorControlConfig& cfg) {
    cfg.hotkeyUpKey = 0;
    cfg.hotkeyUpMods = 0;
    cfg.hotkeyDownKey = 0;
    cfg.hotkeyDownMods = 0;
    cfg.hotkeyPreset1Key = 0;
    cfg.hotkeyPreset1Mods = 0;
    cfg.hotkeyPreset2Key = 0;
    cfg.hotkeyPreset2Mods = 0;
    cfg.hotkeyPresetToggleKey = 0;
    cfg.hotkeyPresetToggleMods = 0;
}

void AppSettings::ClearMatchingHotkey(MonitorControlConfig& cfg, UINT vk, UINT mods) {
    if (vk == 0) return;
    if (cfg.hotkeyUpKey == vk && cfg.hotkeyUpMods == mods) { cfg.hotkeyUpKey = 0; cfg.hotkeyUpMods = 0; }
    if (cfg.hotkeyDownKey == vk && cfg.hotkeyDownMods == mods) { cfg.hotkeyDownKey = 0; cfg.hotkeyDownMods = 0; }
    if (cfg.hotkeyPreset1Key == vk && cfg.hotkeyPreset1Mods == mods) { cfg.hotkeyPreset1Key = 0; cfg.hotkeyPreset1Mods = 0; }
    if (cfg.hotkeyPreset2Key == vk && cfg.hotkeyPreset2Mods == mods) { cfg.hotkeyPreset2Key = 0; cfg.hotkeyPreset2Mods = 0; }
    if (cfg.hotkeyPresetToggleKey == vk && cfg.hotkeyPresetToggleMods == mods) { cfg.hotkeyPresetToggleKey = 0; cfg.hotkeyPresetToggleMods = 0; }
}

bool AppSettings::IsModifierVk(UINT vk) {
    return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
           vk == VK_MENU    || vk == VK_LMENU    || vk == VK_RMENU    ||
           vk == VK_SHIFT   || vk == VK_LSHIFT   || vk == VK_RSHIFT   ||
           vk == VK_LWIN    || vk == VK_RWIN;
}

UINT AppSettings::NormalizeScrollKeyVk(UINT vk) {
    if (vk == VK_LCONTROL || vk == VK_RCONTROL) return VK_CONTROL;
    if (vk == VK_LMENU || vk == VK_RMENU)       return VK_MENU;
    if (vk == VK_LSHIFT || vk == VK_RSHIFT)     return VK_SHIFT;
    if (vk == VK_RWIN)                          return VK_LWIN;
    return vk;
}

bool AppSettings::IsSameScrollKey(UINT vk1, UINT mods1, UINT vk2, UINT mods2) {
    if (vk1 == 0 || vk2 == 0) return false;
    UINT n1 = NormalizeScrollKeyVk(vk1);
    UINT n2 = NormalizeScrollKeyVk(vk2);
    if (IsModifierVk(n1) && IsModifierVk(n2)) {
        auto toMask = [](UINT vk, UINT mods) -> UINT {
            if (vk == VK_CONTROL) return mods | MOD_CONTROL;
            if (vk == VK_MENU)    return mods | MOD_ALT;
            if (vk == VK_SHIFT)   return mods | MOD_SHIFT;
            if (vk == VK_LWIN)    return mods | MOD_WIN;
            return mods;
        };
        return toMask(n1, mods1) == toMask(n2, mods2);
    }
    return n1 == n2 && mods1 == mods2;
}

void AppSettings::ClearMatchingTrayWheelKey(MonitorControlConfig& cfg, UINT vk, UINT mods) {
    if (vk == 0) return;
    if (IsSameScrollKey(cfg.trayMainWheelKey, cfg.trayMainWheelMods, vk, mods)) {
        cfg.trayMainWheelKey = 0;
        cfg.trayMainWheelMods = 0;
    }
}

MonitorControlConfig AppSettings::GetEffectiveMonitorConfig(const std::wstring& monitorId) const {
    std::lock_guard<std::recursive_mutex> lock(GetMutex());
    auto it = FindMonitorConfigInsensitive(monitorConfigs, monitorId);
    if (it != monitorConfigs.end() && it->second.controlMode == 1) {
        return it->second;
    }
    MonitorControlConfig result;
    if (!mainMonitorId.empty()) {
        auto mainIt = FindMonitorConfigInsensitive(monitorConfigs, mainMonitorId);
        if (mainIt != monitorConfigs.end()) {
            result = mainIt->second;
        }
    } else if (it != monitorConfigs.end()) {
        result = it->second;
    }

    bool isMain = (mainMonitorId.empty() || _wcsicmp(monitorId.c_str(), mainMonitorId.c_str()) == 0);
    if (it != monitorConfigs.end() && !isMain) {
        const auto& own = it->second;
        result.enabled = own.enabled;
        result.customName = own.customName;
        result.controlMode = own.controlMode;
        result.offset = own.offset;
        result.minBrightnessPct = own.minBrightnessPct;
        result.maxBrightnessPct = own.maxBrightnessPct;
        result.syncOverscrollMax = own.syncOverscrollMax;
        result.syncOverscrollMin = own.syncOverscrollMin;
        result.forceLowLevelVcp10 = own.forceLowLevelVcp10;
        result.blockDdcCi = own.blockDdcCi;
        result.preferDdcOverHdr = own.preferDdcOverHdr;
        result.overlayUseWindowsAccent = own.overlayUseWindowsAccent;
        result.overlayAccentColor = own.overlayAccentColor;
        result.overlayUseDualColors = own.overlayUseDualColors;
        result.overlayAccentColorDark = own.overlayAccentColorDark;
        result.flyoutUseWindowsAccent = own.flyoutUseWindowsAccent;
        result.flyoutAccentColor = own.flyoutAccentColor;
        result.flyoutUseDualColors = own.flyoutUseDualColors;
        result.flyoutAccentColorDark = own.flyoutAccentColorDark;
        result.trayPercentageMode = own.trayPercentageMode;
        result.trayIconColor = own.trayIconColor;
        result.trayIconUseDualColors = own.trayIconUseDualColors;
        result.trayIconColorDark = own.trayIconColorDark;
        result.trayIconUseDualCustomIcons = own.trayIconUseDualCustomIcons;
        result.trayCustomIcon = own.trayCustomIcon;
        result.trayCustomIconDark = own.trayCustomIconDark;
        result.trayFont = own.trayFont;
        result.trayFontWeight = own.trayFontWeight;
        result.trayFontSize = own.trayFontSize;
        result.trayFontSize100 = own.trayFontSize100;
        result.trayYOffset = own.trayYOffset;
        result.trayYOffsetUseComma = own.trayYOffsetUseComma;
        result.scheduleEnabled = own.scheduleEnabled;
        result.scheduleMode = own.scheduleMode;
        result.scheduleSunSource = own.scheduleSunSource;
        result.scheduleDayHour = own.scheduleDayHour;
        result.scheduleDayMinute = own.scheduleDayMinute;
        result.scheduleNightHour = own.scheduleNightHour;
        result.scheduleNightMinute = own.scheduleNightMinute;
        result.scheduleDayBrightness = own.scheduleDayBrightness;
        result.scheduleNightBrightness = own.scheduleNightBrightness;
        result.scheduleLatitude = own.scheduleLatitude;
        result.scheduleLongitude = own.scheduleLongitude;
        result.scheduleSunriseOffset = own.scheduleSunriseOffset;
        result.scheduleSunsetOffset = own.scheduleSunsetOffset;
        result.scheduleShowOsd = own.scheduleShowOsd;
        result.scheduleGradualEnabled = own.scheduleGradualEnabled;
        result.scheduleGradualDurationMin = own.scheduleGradualDurationMin;
        result.scheduleMoreEnabled = own.scheduleMoreEnabled;
        result.scheduleMoreCount = own.scheduleMoreCount;
        result.scheduleExtraSlots = own.scheduleExtraSlots;
        result.scheduleBatteryEnabled = own.scheduleBatteryEnabled;
        result.scheduleBatteryShowOsd = own.scheduleBatteryShowOsd;
        result.scheduleBatteryBrightness = own.scheduleBatteryBrightness;
        result.scheduleBatteryRestoreMode = own.scheduleBatteryRestoreMode;
        result.scheduleBatteryRestoreBrightness = own.scheduleBatteryRestoreBrightness;
        result.scheduleEnergySaverEnabled = own.scheduleEnergySaverEnabled;
        result.scheduleEnergySaverShowOsd = own.scheduleEnergySaverShowOsd;
        result.scheduleEnergySaverBrightness = own.scheduleEnergySaverBrightness;
        result.scheduleEnergySaverRestoreMode = own.scheduleEnergySaverRestoreMode;
        result.scheduleEnergySaverRestoreBrightness = own.scheduleEnergySaverRestoreBrightness;
        result.scheduleEnergyMode = own.scheduleEnergyMode;
        result.scheduleEnergyDayBrightness = own.scheduleEnergyDayBrightness;
        result.scheduleEnergyNightBrightness = own.scheduleEnergyNightBrightness;
        result.scheduleEnergyDayHour = own.scheduleEnergyDayHour;
        result.scheduleEnergyDayMinute = own.scheduleEnergyDayMinute;
        result.scheduleEnergyNightHour = own.scheduleEnergyNightHour;
        result.scheduleEnergyNightMinute = own.scheduleEnergyNightMinute;
        result.scheduleEnergyMoreEnabled = own.scheduleEnergyMoreEnabled;
        result.scheduleEnergyMoreCount = own.scheduleEnergyMoreCount;
        result.scheduleEnergyExtraSlots = own.scheduleEnergyExtraSlots;
        result.scheduleUseEnergyLevelsOnPowerRules = own.scheduleUseEnergyLevelsOnPowerRules;
        result.cachedBrightness = own.cachedBrightness;
    }
    if (isMain && result.trayPercentageMode == 3) {
        result.trayPercentageMode = 0;
    }
    return result;
}

void AppSettings::CopyCustomizationToMonitor(MonitorControlConfig& dst) const {
    dst.hotkeyAdjustEnabled = hotkeyAdjustEnabled;
    dst.hotkeyAdjustShowOsd = hotkeyAdjustShowOsd;
    dst.hotkeyUpMods = hotkeyUpMods;
    dst.hotkeyUpKey = hotkeyUpKey;
    dst.hotkeyDownMods = hotkeyDownMods;
    dst.hotkeyDownKey = hotkeyDownKey;
    dst.hotkeyPresetsEnabled = hotkeyPresetsEnabled;
    dst.hotkeyPresetsShowOsd = hotkeyPresetsShowOsd;
    dst.hotkeyPreset1Mods = hotkeyPreset1Mods;
    dst.hotkeyPreset1Key = hotkeyPreset1Key;
    dst.hotkeyPreset1Brightness = hotkeyPreset1Brightness;
    dst.hotkeyPreset2Mods = hotkeyPreset2Mods;
    dst.hotkeyPreset2Key = hotkeyPreset2Key;
    dst.hotkeyPreset2Brightness = hotkeyPreset2Brightness;
    dst.hotkeyPresetToggleEnabled = hotkeyPresetToggleEnabled;
    dst.hotkeyPresetToggleShowOsd = hotkeyPresetToggleShowOsd;
    dst.hotkeyPresetToggleMods = hotkeyPresetToggleMods;
    dst.hotkeyPresetToggleKey = hotkeyPresetToggleKey;
    dst.hotkeyPresetToggle1Brightness = hotkeyPresetToggle1Brightness;
    dst.hotkeyPresetToggle2Brightness = hotkeyPresetToggle2Brightness;
    dst.hotkeyStep = hotkeyStep;

    dst.overlayUseWindowsAccent = overlayUseWindowsAccent;
    dst.overlayAccentColor = overlayAccentColor;
    dst.overlayUseDualColors = overlayUseDualColors;
    dst.overlayAccentColorDark = overlayAccentColorDark;

    dst.trayPercentageMode = trayPercentageMode;
    dst.trayIconColor = trayIconColor;
    dst.trayIconUseDualColors = trayIconUseDualColors;
    dst.trayIconColorDark = trayIconColorDark;
    dst.trayIconUseDualCustomIcons = trayIconUseDualCustomIcons;
    dst.trayCustomIcon = trayCustomIcon;
    dst.trayCustomIconDark = trayCustomIconDark;
    dst.trayFont = trayFont;
    dst.trayFontWeight = trayFontWeight;
    dst.trayFontSize = trayFontSize;
    dst.trayFontSize100 = trayFontSize100;
    dst.trayYOffset = trayYOffset;
    dst.trayYOffsetUseComma = trayYOffsetUseComma;
    dst.trayWheelEnabled = trayWheelEnabled;
    dst.trayWheelStep = trayWheelStep;
    dst.trayWheelShowOsd = trayWheelShowOsd;
    dst.trayMainWheelEnabled = trayMainWheelEnabled;
    dst.trayMainWheelKey = trayMainWheelKey;
    dst.trayMainWheelMods = trayMainWheelMods;
    dst.trayMainWheelStep = trayMainWheelStep;
    dst.trayMainWheelShowOsd = trayMainWheelShowOsd;
    dst.trayMiddleClickEnabled = trayMiddleClickEnabled;
    dst.trayMiddleClickShowOsd = trayMiddleClickShowOsd;
    dst.trayMiddleClickBrightness = trayMiddleClickBrightness;

    dst.flyoutUseWindowsAccent = flyoutUseWindowsAccent;
    dst.flyoutAccentColor = flyoutAccentColor;
    dst.flyoutUseDualColors = flyoutUseDualColors;
    dst.flyoutAccentColorDark = flyoutAccentColorDark;
    dst.flyoutScrollEnabled = flyoutScrollEnabled;
    dst.flyoutScrollStep = flyoutScrollStep;
    dst.scheduleEnabled = scheduleEnabled;
    dst.scheduleMode = scheduleMode;
    dst.scheduleSunSource = scheduleSunSource;
    dst.scheduleDayHour = scheduleDayHour;
    dst.scheduleDayMinute = scheduleDayMinute;
    dst.scheduleNightHour = scheduleNightHour;
    dst.scheduleNightMinute = scheduleNightMinute;
    dst.scheduleDayBrightness = scheduleDayBrightness;
    dst.scheduleNightBrightness = scheduleNightBrightness;
    dst.scheduleLatitude = scheduleLatitude;
    dst.scheduleLongitude = scheduleLongitude;
    dst.scheduleSunriseOffset = scheduleSunriseOffset;
    dst.scheduleSunsetOffset = scheduleSunsetOffset;
    dst.scheduleShowOsd = scheduleShowOsd;
    dst.scheduleGradualEnabled = scheduleGradualEnabled;
    dst.scheduleGradualDurationMin = scheduleGradualDurationMin;
    dst.scheduleMoreEnabled = scheduleMoreEnabled;
    dst.scheduleMoreCount = scheduleMoreCount;
    dst.scheduleExtraSlots = scheduleExtraSlots;
    dst.scheduleBatteryEnabled = scheduleBatteryEnabled;
    dst.scheduleBatteryShowOsd = scheduleBatteryShowOsd;
    dst.scheduleBatteryBrightness = scheduleBatteryBrightness;
    dst.scheduleBatteryRestoreMode = scheduleBatteryRestoreMode;
    dst.scheduleBatteryRestoreBrightness = scheduleBatteryRestoreBrightness;
    dst.scheduleEnergySaverEnabled = scheduleEnergySaverEnabled;
    dst.scheduleEnergySaverShowOsd = scheduleEnergySaverShowOsd;
    dst.scheduleEnergySaverBrightness = scheduleEnergySaverBrightness;
    dst.scheduleEnergySaverRestoreMode = scheduleEnergySaverRestoreMode;
    dst.scheduleEnergySaverRestoreBrightness = scheduleEnergySaverRestoreBrightness;
    dst.scheduleEnergyMode = scheduleEnergyMode;
    dst.scheduleEnergyDayBrightness = scheduleEnergyDayBrightness;
    dst.scheduleEnergyNightBrightness = scheduleEnergyNightBrightness;
    dst.scheduleEnergyDayHour = scheduleEnergyDayHour;
    dst.scheduleEnergyDayMinute = scheduleEnergyDayMinute;
    dst.scheduleEnergyNightHour = scheduleEnergyNightHour;
    dst.scheduleEnergyNightMinute = scheduleEnergyNightMinute;
    dst.scheduleEnergyMoreEnabled = scheduleEnergyMoreEnabled;
    dst.scheduleEnergyMoreCount = scheduleEnergyMoreCount;
    dst.scheduleEnergyExtraSlots = scheduleEnergyExtraSlots;
    dst.scheduleUseEnergyLevelsOnPowerRules = scheduleUseEnergyLevelsOnPowerRules;
    dst.cachedBrightness = cachedBrightness;
}

void AppSettings::ApplyMonitorCustomizationToLegacy(const MonitorControlConfig& src) {
    hotkeyAdjustEnabled = src.hotkeyAdjustEnabled;
    hotkeyAdjustShowOsd = src.hotkeyAdjustShowOsd;
    hotkeyUpMods = src.hotkeyUpMods;
    hotkeyUpKey = src.hotkeyUpKey;
    hotkeyDownMods = src.hotkeyDownMods;
    hotkeyDownKey = src.hotkeyDownKey;
    hotkeyPresetsEnabled = src.hotkeyPresetsEnabled;
    hotkeyPresetsShowOsd = src.hotkeyPresetsShowOsd;
    hotkeyPreset1Mods = src.hotkeyPreset1Mods;
    hotkeyPreset1Key = src.hotkeyPreset1Key;
    hotkeyPreset1Brightness = src.hotkeyPreset1Brightness;
    hotkeyPreset2Mods = src.hotkeyPreset2Mods;
    hotkeyPreset2Key = src.hotkeyPreset2Key;
    hotkeyPreset2Brightness = src.hotkeyPreset2Brightness;
    hotkeyPresetToggleEnabled = src.hotkeyPresetToggleEnabled;
    hotkeyPresetToggleShowOsd = src.hotkeyPresetToggleShowOsd;
    hotkeyPresetToggleMods = src.hotkeyPresetToggleMods;
    hotkeyPresetToggleKey = src.hotkeyPresetToggleKey;
    hotkeyPresetToggle1Brightness = src.hotkeyPresetToggle1Brightness;
    hotkeyPresetToggle2Brightness = src.hotkeyPresetToggle2Brightness;
    hotkeyStep = src.hotkeyStep;

    overlayUseWindowsAccent = src.overlayUseWindowsAccent;
    overlayAccentColor = src.overlayAccentColor;
    overlayUseDualColors = src.overlayUseDualColors;
    overlayAccentColorDark = src.overlayAccentColorDark;

    trayPercentageMode = src.trayPercentageMode;
    trayIconColor = src.trayIconColor;
    trayIconUseDualColors = src.trayIconUseDualColors;
    trayIconColorDark = src.trayIconColorDark;
    trayIconUseDualCustomIcons = src.trayIconUseDualCustomIcons;
    trayCustomIcon = src.trayCustomIcon;
    trayCustomIconDark = src.trayCustomIconDark;
    trayFont = src.trayFont;
    trayFontWeight = src.trayFontWeight;
    trayFontSize = src.trayFontSize;
    trayFontSize100 = src.trayFontSize100;
    trayYOffset = src.trayYOffset;
    trayYOffsetUseComma = src.trayYOffsetUseComma;
    trayWheelEnabled = src.trayWheelEnabled;
    trayWheelStep = src.trayWheelStep;
    trayWheelShowOsd = src.trayWheelShowOsd;
    trayMainWheelEnabled = src.trayMainWheelEnabled;
    trayMainWheelKey = src.trayMainWheelKey;
    trayMainWheelMods = src.trayMainWheelMods;
    trayMainWheelStep = src.trayMainWheelStep;
    trayMainWheelShowOsd = src.trayMainWheelShowOsd;
    trayMiddleClickEnabled = src.trayMiddleClickEnabled;
    trayMiddleClickShowOsd = src.trayMiddleClickShowOsd;
    trayMiddleClickBrightness = src.trayMiddleClickBrightness;

    flyoutUseWindowsAccent = src.flyoutUseWindowsAccent;
    flyoutAccentColor = src.flyoutAccentColor;
    flyoutUseDualColors = src.flyoutUseDualColors;
    flyoutAccentColorDark = src.flyoutAccentColorDark;
    flyoutScrollEnabled = src.flyoutScrollEnabled;
    flyoutScrollStep = src.flyoutScrollStep;
    scheduleEnabled = src.scheduleEnabled;
    scheduleMode = src.scheduleMode;
    scheduleSunSource = src.scheduleSunSource;
    scheduleDayHour = src.scheduleDayHour;
    scheduleDayMinute = src.scheduleDayMinute;
    scheduleNightHour = src.scheduleNightHour;
    scheduleNightMinute = src.scheduleNightMinute;
    scheduleDayBrightness = src.scheduleDayBrightness;
    scheduleNightBrightness = src.scheduleNightBrightness;
    scheduleLatitude = src.scheduleLatitude;
    scheduleLongitude = src.scheduleLongitude;
    scheduleSunriseOffset = src.scheduleSunriseOffset;
    scheduleSunsetOffset = src.scheduleSunsetOffset;
    scheduleShowOsd = src.scheduleShowOsd;
    scheduleGradualEnabled = src.scheduleGradualEnabled;
    scheduleGradualDurationMin = src.scheduleGradualDurationMin;
    scheduleMoreEnabled = src.scheduleMoreEnabled;
    scheduleMoreCount = src.scheduleMoreCount;
    scheduleExtraSlots = src.scheduleExtraSlots;
    scheduleBatteryEnabled = src.scheduleBatteryEnabled;
    scheduleBatteryShowOsd = src.scheduleBatteryShowOsd;
    scheduleBatteryBrightness = src.scheduleBatteryBrightness;
    scheduleBatteryRestoreMode = src.scheduleBatteryRestoreMode;
    scheduleBatteryRestoreBrightness = src.scheduleBatteryRestoreBrightness;
    scheduleEnergySaverEnabled = src.scheduleEnergySaverEnabled;
    scheduleEnergySaverShowOsd = src.scheduleEnergySaverShowOsd;
    scheduleEnergySaverBrightness = src.scheduleEnergySaverBrightness;
    scheduleEnergySaverRestoreMode = src.scheduleEnergySaverRestoreMode;
    scheduleEnergySaverRestoreBrightness = src.scheduleEnergySaverRestoreBrightness;
    scheduleEnergyMode = src.scheduleEnergyMode;
    scheduleEnergyDayBrightness = src.scheduleEnergyDayBrightness;
    scheduleEnergyNightBrightness = src.scheduleEnergyNightBrightness;
    scheduleEnergyDayHour = src.scheduleEnergyDayHour;
    scheduleEnergyDayMinute = src.scheduleEnergyDayMinute;
    scheduleEnergyNightHour = src.scheduleEnergyNightHour;
    scheduleEnergyNightMinute = src.scheduleEnergyNightMinute;
    scheduleEnergyMoreEnabled = src.scheduleEnergyMoreEnabled;
    scheduleEnergyMoreCount = src.scheduleEnergyMoreCount;
    scheduleEnergyExtraSlots = src.scheduleEnergyExtraSlots;
    scheduleUseEnergyLevelsOnPowerRules = src.scheduleUseEnergyLevelsOnPowerRules;
}


