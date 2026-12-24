#pragma once

#include <windows.h>
#include <string>
#include <algorithm>
#include <cmath>
#include <vector>
#include <cwctype>
#include "MonitorManager.h"
#include "Settings.h"
#include "version.h"

enum class CliAction {
    None,
    Help,
    GetBrightness,
    SetBrightness,
    StepUp,
    StepDown,
    Preset1,
    Preset2,
    Toggle,
    ShowFlyout,
    ShowSettings,
    ListMonitors,
    SimAc,
    SimDc,
    SimHdr,
    SimSdr,
    Exit
};

struct CliCommand {
    CliAction action = CliAction::None;
    int value = -1;       // For SetBrightness (0-100) or StepUp/StepDown custom delta
    bool showOsd = true;  // Default true; set to false if --no-osd is specified
    std::wstring monitorSelector; // Empty = Main/Sync group; otherwise index (1..N), ID, or name
    bool allMonitors = false;     // Apply adjustment to Main/Sync + all enabled Separate monitors
};

inline void PrintToConsole(const std::wstring& text)
{
    HANDLE hStdOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD fileType = (hStdOut != NULL && hStdOut != INVALID_HANDLE_VALUE) ? GetFileType(hStdOut) : FILE_TYPE_UNKNOWN;

    bool attached = false;
    if (fileType == FILE_TYPE_UNKNOWN || hStdOut == NULL || hStdOut == INVALID_HANDLE_VALUE)
    {
        if (AttachConsole(ATTACH_PARENT_PROCESS))
        {
            attached = true;
            hStdOut = GetStdHandle(STD_OUTPUT_HANDLE);
        }
    }

    if (hStdOut && hStdOut != INVALID_HANDLE_VALUE)
    {
        DWORD dwMode = 0;
        if (GetConsoleMode(hStdOut, &dwMode))
        {
            DWORD written = 0;
            WriteConsoleW(hStdOut, text.c_str(), (DWORD)text.length(), &written, NULL);
        }
        else
        {
            // Output is redirected to a pipe or file: write UTF-8 bytes
            int utf8Len = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.length(), NULL, 0, NULL, NULL);
            if (utf8Len > 0)
            {
                std::string utf8Str(utf8Len, '\0');
                WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.length(), &utf8Str[0], utf8Len, NULL, NULL);
                DWORD written = 0;
                WriteFile(hStdOut, utf8Str.data(), (DWORD)utf8Str.length(), &written, NULL);
            }
        }
    }

    if (attached)
    {
        FreeConsole();
    }
}

inline std::wstring GetHelpText()
{
    return L"\r\nClickBrightness " APP_VERSION_V_WSTR L" - Hardware DDC/CI Monitor Brightness Control\r\n\r\n"
           L"Usage:\r\n"
           L"  ClickBrightness.exe [command] [options]\r\n\r\n"
           L"Commands:\r\n"
           L"  --set <0-100>, -b <0-100>   Set hardware brightness to specific percentage (e.g. --set 75)\r\n"
           L"  --up [step]                 Increase brightness by step % (default or custom, e.g. --up 10)\r\n"
           L"  --down [step]               Decrease brightness by step % (default or custom, e.g. --down 10)\r\n"
           L"  --toggle, -t                Toggle between Preset 1 and Preset 2 brightness levels\r\n"
           L"  --preset <1|2>, -p <1|2>    Jump directly to Preset 1 or Preset 2\r\n"
           L"  --get, -g                   Print current monitor brightness percentage to console\r\n"
           L"  --monitors, -m              List all detected DDC/CI physical displays and their status\r\n"
           L"  --flyout, -f                Open the Windows 11 brightness slider flyout popup\r\n"
           L"  --settings, -s              Open the Settings configuration window\r\n"
           L"  --sim-ac                    Simulate AC power mode (for battery brightness testing)\r\n"
           L"  --sim-dc, --sim-battery     Simulate DC/battery mode (for battery brightness testing)\r\n"
           L"  --sim-hdr                   Simulate HDR enabled on simulated monitors\r\n"
           L"  --sim-sdr                   Simulate HDR disabled (SDR) on simulated monitors\r\n"
           L"  --exit, -e                  Cleanly terminate running background instance\r\n"
           L"  --help, -h, /?              Show this help information\r\n\r\n"
           L"Options:\r\n"
           L"  --monitor <target>          Target a specific display by index (1..N), ID, name, or 'sync'\r\n"
           L"  --all, -a                   Apply adjustment to Main/Sync and all Separate displays\r\n"
           L"  --osd                       Display on-screen banner during adjustment (default)\r\n"
           L"  --no-osd                    Suppress on-screen banner (silent adjustment)\r\n\r\n"
           L"Examples:\r\n"
           L"  ClickBrightness.exe --set 65\r\n"
           L"  ClickBrightness.exe --monitor 2 --set 40 --no-osd\r\n"
           L"  ClickBrightness.exe --monitor \"ASUS\" --up 10\r\n"
           L"  ClickBrightness.exe --all --set 50\r\n"
           L"  ClickBrightness.exe --get --monitor 2\r\n"
           L"  ClickBrightness.exe --monitors\r\n"
           L"  ClickBrightness.exe --flyout --monitor 2\r\n\r\n";
}

inline bool ResolveCliMonitorTarget(MonitorManager& monMgr, const std::wstring& selector, std::wstring& outTargetId)
{
    if (selector.empty() || _wcsicmp(selector.c_str(), L"main") == 0 || _wcsicmp(selector.c_str(), L"sync") == 0)
    {
        outTargetId.clear();
        return true;
    }

    auto monitors = monMgr.GetMonitors();
    if (monitors.empty()) return false;

    const std::wstring effMainId = monMgr.GetEffectiveMainMonitorId();

    // 1. Check 1-based index
    bool allDigits = true;
    for (wchar_t ch : selector)
    {
        if (!iswdigit(ch)) { allDigits = false; break; }
    }
    if (allDigits)
    {
        int idx = _wtoi(selector.c_str());
        if (idx >= 1 && idx <= static_cast<int>(monitors.size()))
        {
            const auto& mon = monitors[idx - 1];
            std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
            const auto cfg = g_Settings.FindMonitorConfig(mon.id);
            bool isMain = (!effMainId.empty() && _wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
            if (isMain || !cfg || cfg->controlMode == 0)
            {
                outTargetId.clear();
            }
            else
            {
                outTargetId = mon.id;
            }
            return true;
        }
    }

    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());

    // 2. Exact monitor ID match
    for (const auto& mon : monitors)
    {
        if (_wcsicmp(mon.id.c_str(), selector.c_str()) == 0)
        {
            const auto cfg = g_Settings.FindMonitorConfig(mon.id);
            bool isMain = (!effMainId.empty() && _wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
            outTargetId = (isMain || !cfg || cfg->controlMode == 0) ? L"" : mon.id;
            return true;
        }
    }

    // 3. Substring match on custom name, friendlyName, or description
    std::wstring selLower = selector;
    std::transform(selLower.begin(), selLower.end(), selLower.begin(), ::towlower);
    for (const auto& mon : monitors)
    {
        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
        std::wstring custom = cfg ? cfg->customName : L"";
        std::wstring friendly = mon.friendlyName;
        std::wstring desc = mon.description;
        std::transform(custom.begin(), custom.end(), custom.begin(), ::towlower);
        std::transform(friendly.begin(), friendly.end(), friendly.begin(), ::towlower);
        std::transform(desc.begin(), desc.end(), desc.begin(), ::towlower);

        if ((!custom.empty() && custom.find(selLower) != std::wstring::npos) ||
            (!friendly.empty() && friendly.find(selLower) != std::wstring::npos) ||
            (!desc.empty() && desc.find(selLower) != std::wstring::npos))
        {
            bool isMain = (!effMainId.empty() && _wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
            outTargetId = (isMain || !cfg || cfg->controlMode == 0) ? L"" : mon.id;
            return true;
        }
    }

    return false;
}

inline std::wstring GetMonitorsText(MonitorManager& monMgr)
{
    auto monitors = monMgr.GetMonitors();
    if (monitors.empty())
    {
        return L"\r\nNo DDC/CI compatible monitors detected (or driver still initializing).\r\n\r\n";
    }

    const std::wstring effMainId = monMgr.GetEffectiveMainMonitorId();
    std::wstring out = L"\r\nDetected Physical Monitors:\r\n";
    int idx = 1;
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    for (const auto& mon : monitors)
    {
        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
        std::wstring dispName = (cfg && !cfg->customName.empty()) ? cfg->customName
            : (!mon.friendlyName.empty() ? mon.friendlyName : (!mon.description.empty() ? mon.description : mon.deviceName));
        bool isMain = (!effMainId.empty() && _wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
        std::wstring modeStr = isMain ? L"Main/Sync" : ((cfg && cfg->controlMode == 1) ? L"Separate" : L"Sync");

        out += L"  [" + std::to_wstring(idx++) + L"] " + dispName;
        if (mon.isPrimary) out += L" (Primary)";
        if (mon.ddcBlocked) out += L" (Blocked)";
        if (mon.isPoweredOff) out += L" (Off)";
        out += L" | ID: " + mon.id;
        out += L" | Mode: " + modeStr;
        if (mon.ddcBlocked)
        {
            out += L" | Brightness: Blocked (DDC/CI disabled)\r\n";
        }
        else
        {
            int pct = static_cast<int>(mon.currentBrightness);
            if (mon.maxBrightness > mon.minBrightness)
            {
                if (mon.currentBrightness <= mon.minBrightness) pct = 0;
                else if (mon.currentBrightness >= mon.maxBrightness) pct = 100;
                else pct = static_cast<int>((std::clamp)(std::lround(static_cast<double>(mon.currentBrightness - mon.minBrightness) * 100.0 / static_cast<double>(mon.maxBrightness - mon.minBrightness)), 0L, 100L));
            }
            out += L" | Brightness: " + std::to_wstring(pct) + L"%";
            out += L" (Range: " + std::to_wstring(mon.minBrightness) + L"-" + std::to_wstring(mon.maxBrightness) + L")\r\n";
        }
    }
    out += L"\r\n";
    return out;
}

inline CliCommand ParseCommandLine(const std::wstring& cmdLine, bool skipFirstArg = false)
{
    CliCommand cmd;
    if (cmdLine.empty()) return cmd;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(cmdLine.c_str(), &argc);
    if (!argv || argc <= 0) return cmd;

    const int startIdx = skipFirstArg ? 1 : 0;

    // Check for --no-osd / --osd / --all / --monitor anywhere in arguments
    std::vector<int> skipArgIndices;
    for (int i = startIdx; i < argc; ++i)
    {
        std::wstring arg = argv[i];
        if (_wcsicmp(arg.c_str(), L"--no-osd") == 0 || _wcsicmp(arg.c_str(), L"-no-osd") == 0 || _wcsicmp(arg.c_str(), L"/no-osd") == 0)
        {
            cmd.showOsd = false;
        }
        else if (_wcsicmp(arg.c_str(), L"--osd") == 0 || _wcsicmp(arg.c_str(), L"-osd") == 0 || _wcsicmp(arg.c_str(), L"/osd") == 0)
        {
            cmd.showOsd = true;
        }
        else if (_wcsicmp(arg.c_str(), L"--all") == 0 || _wcsicmp(arg.c_str(), L"-a") == 0)
        {
            cmd.allMonitors = true;
        }
        else if (_wcsicmp(arg.c_str(), L"--monitor") == 0 || _wcsicmp(arg.c_str(), L"-mon") == 0)
        {
            if (i + 1 < argc)
            {
                cmd.monitorSelector = argv[i + 1];
                skipArgIndices.push_back(i + 1);
                ++i;
            }
        }
        else if (_wcsicmp(arg.c_str(), L"--simulate-monitors") == 0 || _wcsicmp(arg.c_str(), L"--sim") == 0 ||
                 _wcsicmp(arg.c_str(), L"--simulate-version") == 0)
        {
            skipArgIndices.push_back(i);
            if (i + 1 < argc)
            {
                skipArgIndices.push_back(i + 1);
                ++i;
            }
        }
        else if (arg.rfind(L"--simulate-monitors=", 0) == 0 || arg.rfind(L"--sim=", 0) == 0 ||
                 arg.rfind(L"--simulate-version=", 0) == 0)
        {
            skipArgIndices.push_back(i);
        }
        else if (arg.size() > 10 && _wcsnicmp(arg.c_str(), L"--monitor=", 10) == 0)
        {
            cmd.monitorSelector = arg.substr(10);
        }
        else if (arg.size() > 5 && _wcsnicmp(arg.c_str(), L"-mon=", 5) == 0)
        {
            cmd.monitorSelector = arg.substr(5);
        }
    }

    for (int i = startIdx; i < argc; ++i)
    {
        if (std::find(skipArgIndices.begin(), skipArgIndices.end(), i) != skipArgIndices.end()) continue;
        std::wstring arg = argv[i];
        if (_wcsicmp(arg.c_str(), L"--monitor") == 0 || _wcsicmp(arg.c_str(), L"-mon") == 0 ||
            (arg.size() >= 10 && _wcsnicmp(arg.c_str(), L"--monitor=", 10) == 0) ||
            (arg.size() >= 5 && _wcsnicmp(arg.c_str(), L"-mon=", 5) == 0) ||
            _wcsicmp(arg.c_str(), L"--all") == 0 || _wcsicmp(arg.c_str(), L"-a") == 0)
        {
            continue;
        }

        // Help
        if (_wcsicmp(arg.c_str(), L"--help") == 0 || _wcsicmp(arg.c_str(), L"-h") == 0 ||
            _wcsicmp(arg.c_str(), L"/?") == 0 || _wcsicmp(arg.c_str(), L"-?") == 0)
        {
            cmd.action = CliAction::Help;
            break;
        }

        // Get brightness
        if (_wcsicmp(arg.c_str(), L"--get") == 0 || _wcsicmp(arg.c_str(), L"-g") == 0)
        {
            cmd.action = CliAction::GetBrightness;
            break;
        }

        // List monitors
        if (_wcsicmp(arg.c_str(), L"--monitors") == 0 || _wcsicmp(arg.c_str(), L"-m") == 0)
        {
            cmd.action = CliAction::ListMonitors;
            break;
        }

        // Exit
        if (_wcsicmp(arg.c_str(), L"--exit") == 0 || _wcsicmp(arg.c_str(), L"-e") == 0)
        {
            cmd.action = CliAction::Exit;
            break;
        }

        // Settings
        if (_wcsicmp(arg.c_str(), L"--settings") == 0 || _wcsicmp(arg.c_str(), L"-s") == 0)
        {
            cmd.action = CliAction::ShowSettings;
            break;
        }

        // Flyout
        if (_wcsicmp(arg.c_str(), L"--flyout") == 0 || _wcsicmp(arg.c_str(), L"-f") == 0)
        {
            cmd.action = CliAction::ShowFlyout;
            break;
        }

        // Simulate AC / DC power mode
        if (_wcsicmp(arg.c_str(), L"--sim-ac") == 0)
        {
            cmd.action = CliAction::SimAc;
            break;
        }
        if (_wcsicmp(arg.c_str(), L"--sim-dc") == 0 || _wcsicmp(arg.c_str(), L"--sim-battery") == 0)
        {
            cmd.action = CliAction::SimDc;
            break;
        }
        if (_wcsicmp(arg.c_str(), L"--sim-hdr") == 0)
        {
            cmd.action = CliAction::SimHdr;
            break;
        }
        if (_wcsicmp(arg.c_str(), L"--sim-sdr") == 0)
        {
            cmd.action = CliAction::SimSdr;
            break;
        }

        // Toggle
        if (_wcsicmp(arg.c_str(), L"--toggle") == 0 || _wcsicmp(arg.c_str(), L"-t") == 0)
        {
            cmd.action = CliAction::Toggle;
            break;
        }

        // Preset 1
        if (_wcsicmp(arg.c_str(), L"--preset1") == 0)
        {
            cmd.action = CliAction::Preset1;
            break;
        }

        // Preset 2
        if (_wcsicmp(arg.c_str(), L"--preset2") == 0)
        {
            cmd.action = CliAction::Preset2;
            break;
        }

        // Preset with argument: --preset 1, -p 2, --preset=1
        if (_wcsicmp(arg.c_str(), L"--preset") == 0 || _wcsicmp(arg.c_str(), L"-p") == 0)
        {
            if (i + 1 < argc)
            {
                int pNum = _wtoi(argv[i + 1]);
                cmd.action = (pNum == 2) ? CliAction::Preset2 : CliAction::Preset1;
            }
            else
            {
                cmd.action = CliAction::Preset1;
            }
            break;
        }
        if (arg.rfind(L"--preset=", 0) == 0)
        {
            int pNum = _wtoi(arg.c_str() + 9);
            cmd.action = (pNum == 2) ? CliAction::Preset2 : CliAction::Preset1;
            break;
        }
        if (arg.rfind(L"-p=", 0) == 0)
        {
            int pNum = _wtoi(arg.c_str() + 3);
            cmd.action = (pNum == 2) ? CliAction::Preset2 : CliAction::Preset1;
            break;
        }

        // Set brightness: --set <0-100>, -b <0-100>, --brightness <0-100>, or raw number
        auto parseBrightnessArg = [](const wchar_t* str, int& outValue) -> bool
        {
            if (!str || !*str) return false;
            const wchar_t* p = str;
            if (*p == L'+' || *p == L'-') ++p;
            if (!iswdigit(*p)) return false;
            for (const wchar_t* q = p; *q; ++q)
            {
                if (!iswdigit(*q)) return false;
            }
            outValue = (std::clamp)(_wtoi(str), 0, 100);
            return true;
        };
        if (_wcsicmp(arg.c_str(), L"--set") == 0 || _wcsicmp(arg.c_str(), L"-b") == 0 || _wcsicmp(arg.c_str(), L"--brightness") == 0)
        {
            cmd.action = CliAction::SetBrightness;
            if (i + 1 < argc)
            {
                parseBrightnessArg(argv[i + 1], cmd.value);
            }
            break;
        }
        if (arg.rfind(L"--set=", 0) == 0)
        {
            cmd.action = CliAction::SetBrightness;
            parseBrightnessArg(arg.c_str() + 6, cmd.value);
            break;
        }
        if (arg.rfind(L"-b=", 0) == 0)
        {
            cmd.action = CliAction::SetBrightness;
            parseBrightnessArg(arg.c_str() + 3, cmd.value);
            break;
        }
        if (arg.rfind(L"--brightness=", 0) == 0)
        {
            cmd.action = CliAction::SetBrightness;
            parseBrightnessArg(arg.c_str() + 13, cmd.value);
            break;
        }

        // Step Up: --up [step], --up=<step>
        if (_wcsicmp(arg.c_str(), L"--up") == 0)
        {
            cmd.action = CliAction::StepUp;
            if (i + 1 < argc && iswdigit(argv[i + 1][0]))
            {
                cmd.value = (std::clamp)(_wtoi(argv[i + 1]), 0, 100);
            }
            break;
        }
        if (arg.rfind(L"--up=", 0) == 0)
        {
            cmd.action = CliAction::StepUp;
            cmd.value = (std::clamp)(_wtoi(arg.c_str() + 5), 0, 100);
            break;
        }

        // Step Down: --down [step], --down=<step>
        if (_wcsicmp(arg.c_str(), L"--down") == 0)
        {
            cmd.action = CliAction::StepDown;
            if (i + 1 < argc && iswdigit(argv[i + 1][0]))
            {
                cmd.value = (std::clamp)(_wtoi(argv[i + 1]), 0, 100);
            }
            break;
        }
        if (arg.rfind(L"--down=", 0) == 0)
        {
            cmd.action = CliAction::StepDown;
            cmd.value = (std::clamp)(_wtoi(arg.c_str() + 7), 0, 100);
            break;
        }

        // Raw number: e.g. "ClickBrightness.exe 75"
        if (iswdigit(arg[0]))
        {
            bool allDigits = true;
            for (wchar_t ch : arg)
            {
                if (!iswdigit(ch)) { allDigits = false; break; }
            }
            if (allDigits)
            {
                cmd.action = CliAction::SetBrightness;
                cmd.value = (std::clamp)(_wtoi(arg.c_str()), 0, 100);
                break;
            }
        }
    }

    LocalFree(argv);
    return cmd;
}
