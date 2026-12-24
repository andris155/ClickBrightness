#include "pch.h"
#include "App.xaml.h"
#include "resource.h"
#include "CliParser.h"
#include "MonitorManager.h"
#include "Settings.h"
#include "UpdateManager.h"
#include "version.h"
#include <winrt/Microsoft.Windows.AppLifecycle.h>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "dxva2.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance, _In_ PWSTR pCmdLine, _In_ int nCmdShow)
{
    UNREFERENCED_PARAMETER(hInstance);
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(pCmdLine);
    UNREFERENCED_PARAMETER(nCmdShow);

    // Ensure Per-Monitor V2 DPI awareness is active
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Parse optional --simulate-monitors=N / --simulate-monitors N / --sim=N before GUI or CLI monitor actions
    std::wstring fullCmd = (pCmdLine ? pCmdLine : L"");
    {
        auto tryParseSim = [&](const std::wstring& cmdStr) {
            std::wstring lower = cmdStr;
            if (!lower.empty()) CharLowerBuffW(&lower[0], (DWORD)lower.size());
            const wchar_t* keys[] = { L"--simulate-monitors=", L"--simulate-monitors ", L"--sim=", L"--sim " };
            for (const wchar_t* k : keys) {
                size_t pos = lower.find(k);
                if (pos != std::wstring::npos) {
                    size_t valPos = pos + wcslen(k);
                    while (valPos < cmdStr.size() && cmdStr[valPos] == L' ') valPos++;
                    int val = _wtoi(cmdStr.c_str() + valPos);
                    if (val >= 0 && val <= 16) {
                        g_Settings.cliSimulateMonitorsOverride = val;
                    }
                    break;
                }
            }
        };
        tryParseSim(fullCmd);

        // Parse optional --simulate-version=X.Y.Z / --simulate-version X.Y.Z for updater testing
        auto tryParseSimVersion = [&](const std::wstring& cmdStr) {
            std::wstring lower = cmdStr;
            if (!lower.empty()) CharLowerBuffW(&lower[0], (DWORD)lower.size());
            const wchar_t* keys[] = { L"--simulate-version=", L"--simulate-version " };
            for (const wchar_t* k : keys) {
                size_t pos = lower.find(k);
                if (pos != std::wstring::npos) {
                    size_t valPos = pos + wcslen(k);
                    while (valPos < cmdStr.size() && cmdStr[valPos] == L' ') valPos++;
                    size_t endPos = valPos;
                    while (endPos < cmdStr.size() && cmdStr[endPos] != L' ' && cmdStr[endPos] != L'\t' && cmdStr[endPos] != L'"') endPos++;
                    std::wstring verStr = cmdStr.substr(valPos, endPos - valPos);
                    if (!verStr.empty() && (verStr[0] == L'v' || verStr[0] == L'V')) verStr.erase(0, 1);
                    int maj = 0, min = 0, pat = 0;
                    if (!verStr.empty() && UpdateManager::ParseSemVer(verStr, maj, min, pat)) {
                        g_Settings.cliSimulateVersionOverride = std::to_wstring(maj) + L"." + std::to_wstring(min) + L"." + std::to_wstring(pat);
                    }
                    break;
                }
            }
        };
        tryParseSimVersion(fullCmd);

        std::wstring lowerCmd = fullCmd;
        if (!lowerCmd.empty()) CharLowerBuffW(&lowerCmd[0], (DWORD)lowerCmd.size());
        if (lowerCmd.find(L"--sim-hdr") != std::wstring::npos) {
            g_Settings.cliSimulateHdr = true;
        } else if (lowerCmd.find(L"--sim-sdr") != std::wstring::npos) {
            g_Settings.cliSimulateHdr = false;
        }
    }

    // Initialize WinRT apartment early for AppLifecycle single-instance check
    bool apartmentInitialized = false;
    try
    {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        apartmentInitialized = true;
    }
    catch (...)
    {
    }

    // Single instance check via Windows App SDK AppInstance (with named mutex fallback)
    HANDLE hMutex = NULL;
    bool alreadyRunning = false;
    bool usedAppInstance = false;
    try
    {
        auto mainInstance = winrt::Microsoft::Windows::AppLifecycle::AppInstance::FindOrRegisterForKey(L"ClickBrightness_SingleInstance");
        usedAppInstance = true;
        if (!mainInstance.IsCurrent())
        {
            alreadyRunning = true;
        }
    }
    catch (...)
    {
        hMutex = CreateMutexW(NULL, TRUE, L"ClickBrightness_SingleInstance_Mutex");
        alreadyRunning = (GetLastError() == ERROR_ALREADY_EXISTS);
    }

    if (alreadyRunning)
    {
        CliCommand cmd = ParseCommandLine(fullCmd);

        if (cmd.action == CliAction::Help)
        {
            PrintToConsole(GetHelpText());
            if (hMutex) CloseHandle(hMutex);
            return 0;
        }

        if (cmd.action == CliAction::ListMonitors)
        {
            g_Settings.Load();
            MonitorManager monMgr;
            monMgr.SetUseDiscoveryLock(false);
            monMgr.Reinitialize();
            PrintToConsole(GetMonitorsText(monMgr));
            monMgr.Cleanup();
            if (hMutex) CloseHandle(hMutex);
            return 0;
        }

        HWND hExisting = FindWindowW(L"ClickBrightness_MessageWndClass", L"ClickBrightness_HiddenMsgWindow");
        if (!hExisting)
        {
            hExisting = FindWindowW(L"ClickBrightness_MessageWndClass", NULL);
        }

        if (hExisting)
        {
            COPYDATASTRUCT cds;
            cds.dwData = 0xCB01;
            cds.cbData = (DWORD)((fullCmd.length() + 1) * sizeof(wchar_t));
            cds.lpData = (PVOID)fullCmd.c_str();

            DWORD_PTR dwResult = 0;
            LRESULT sent = SendMessageTimeoutW(hExisting, WM_COPYDATA, (WPARAM)NULL, (LPARAM)&cds, SMTO_ABORTIFHUNG, 5000, &dwResult);
            LRESULT lr = sent ? static_cast<LRESULT>(dwResult) : 0;

            if (cmd.action == CliAction::GetBrightness)
            {
                if (!sent)
                {
                    PrintToConsole(L"Error: Failed to query running ClickBrightness instance.\r\n");
                    if (hMutex) CloseHandle(hMutex);
                    return 1;
                }
                if (lr > 0)
                {
                    int b = (int)lr - 1;
                    PrintToConsole(L"Current Brightness: " + std::to_wstring(b) + L"%\r\n");
                    if (hMutex) CloseHandle(hMutex);
                    return b;
                }
                if (!cmd.monitorSelector.empty())
                {
                    PrintToConsole(L"Error: Monitor not found: " + cmd.monitorSelector + L"\r\n");
                    if (hMutex) CloseHandle(hMutex);
                    return 1;
                }
                PrintToConsole(L"Error: Failed to read current brightness.\r\n");
                if (hMutex) CloseHandle(hMutex);
                return 1;
            }
        }
        else
        {
            // Fallback: signal named IPC event (cross-desktop compatible)
            const wchar_t* targetEvent = nullptr;
            if (cmd.action == CliAction::Exit) targetEvent = EVENT_NAME_EXIT;
            else if (cmd.action == CliAction::StepUp) targetEvent = EVENT_NAME_BRIGHTNESS_UP;
            else if (cmd.action == CliAction::StepDown) targetEvent = EVENT_NAME_BRIGHTNESS_DOWN;
            else targetEvent = EVENT_NAME_SHOW_SETTINGS;

            HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, targetEvent);
            if (hEvt)
            {
                SetEvent(hEvt);
                CloseHandle(hEvt);
            }
        }

        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    // App is NOT running: handle standalone CLI-only requests before starting GUI
    CliCommand cmd = ParseCommandLine(fullCmd);

    if (cmd.action == CliAction::Help)
    {
        PrintToConsole(GetHelpText());
        if (hMutex) { ReleaseMutex(hMutex); CloseHandle(hMutex); }
        return 0;
    }

    if (cmd.action == CliAction::GetBrightness)
    {
        g_Settings.Load();
        MonitorManager monMgr;
        monMgr.SetUseDiscoveryLock(false);
        monMgr.Reinitialize();
        int b = 0;
        if (!cmd.monitorSelector.empty())
        {
            std::wstring targetId;
            if (!ResolveCliMonitorTarget(monMgr, cmd.monitorSelector, targetId))
            {
                PrintToConsole(L"Error: Monitor not found: " + cmd.monitorSelector + L"\r\n");
                monMgr.Cleanup();
                if (hMutex) { ReleaseMutex(hMutex); CloseHandle(hMutex); }
                return 1;
            }
            b = monMgr.GetTargetControlBrightness(targetId);
        }
        else
        {
            b = monMgr.GetCurrentBrightness();
        }
        PrintToConsole(L"Current Brightness: " + std::to_wstring(b) + L"%\r\n");
        monMgr.Cleanup();
        if (hMutex) { ReleaseMutex(hMutex); CloseHandle(hMutex); }
        return b;
    }

    if (cmd.action == CliAction::ListMonitors)
    {
        g_Settings.Load();
        MonitorManager monMgr;
        monMgr.SetUseDiscoveryLock(false);
        monMgr.Reinitialize();
        PrintToConsole(GetMonitorsText(monMgr));
        monMgr.Cleanup();
        if (hMutex) { ReleaseMutex(hMutex); CloseHandle(hMutex); }
        return 0;
    }

    if (cmd.action == CliAction::SimHdr || cmd.action == CliAction::SimSdr)
    {
        g_Settings.Load();
    }

    if (cmd.action == CliAction::Exit || cmd.action == CliAction::SimAc || cmd.action == CliAction::SimDc ||
        ((cmd.action == CliAction::SimHdr || cmd.action == CliAction::SimSdr) && !g_Settings.IsSimulatedMode()))
    {
        PrintToConsole(L"ClickBrightness is not running.\r\n");
        if (hMutex) { ReleaseMutex(hMutex); CloseHandle(hMutex); }
        return 0;
    }

    try
    {
        if (!apartmentInitialized)
        {
            winrt::init_apartment(winrt::apartment_type::single_threaded);
        }

        // Start WinUI 3 Application
        winrt::Microsoft::UI::Xaml::Application::Start([](auto&&)
        {
            winrt::make<winrt::ClickBrightness::implementation::App>();
        });
    }
    catch (...)
    {
    }

    if (hMutex)
    {
        ReleaseMutex(hMutex);
        CloseHandle(hMutex);
    }

    // Clean, instant exit without DLL unload stalls
    ExitProcess(0);
    return 0;
}
