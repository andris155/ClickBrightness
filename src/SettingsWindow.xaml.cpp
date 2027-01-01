#include "pch.h"
#include "SettingsWindow.xaml.h"
#if __has_include("SettingsWindow.g.cpp")
#include "SettingsWindow.g.cpp"
#endif
#if __has_include("SettingsWindow.xaml.g.hpp")
#include "SettingsWindow.xaml.g.hpp"
#endif
#if __has_include("SettingsWindow.xaml.g.cpp")
#include "SettingsWindow.xaml.g.cpp"
#endif

#include "Settings.h"
#include "HotkeyManager.h"
#include "MonitorManager.h"
#include "version.h"
#include "TrayIcon.h"
#include "OverlayWindow.h"
#include "FlyoutWindow.h"
#include "DpiHelper.h"
#include "ThemeHelper.h"
#include "LocalizationManager.h"
#include "ScheduleManager.h"

extern void ExitApp();
extern void SyncPowerStatePollTimer();

#include <microsoft.ui.xaml.window.h>
#include <winrt/Microsoft.UI.Composition.SystemBackdrops.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Peers.h>
#include <winrt/Microsoft.UI.Xaml.Documents.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>
#include <winrt/Microsoft.Windows.Storage.Pickers.h>
#include <winrt/Windows.Devices.Geolocation.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Text.h>
#include <robuffer.h>
#include <cmath>

namespace
{
    static std::mutex s_settingsReinitMutex;
    static bool s_settingsReinitInFlight = false;
    static bool s_settingsReinitRerun = false;
    static std::atomic<bool> s_settingsReinitStopping{ false };
    static std::thread s_settingsReinitThread;
    static std::vector<std::function<void()>> s_settingsReinitPendingCbs;

    static void RunMonitorReinitAsync(
        winrt::Microsoft::UI::Dispatching::DispatcherQueue const& dq,
        std::shared_ptr<std::atomic<bool>> exitingFlag,
        std::function<void()> onDone)
    {
        if (!dq || s_settingsReinitStopping.load(std::memory_order_acquire))
        {
            return;
        }
        std::vector<std::function<void()>> initialCbs;
        if (onDone)
        {
            initialCbs.push_back(std::move(onDone));
        }

        std::lock_guard<std::mutex> lock(s_settingsReinitMutex);
        if (s_settingsReinitStopping.load(std::memory_order_acquire))
        {
            return;
        }
        if (s_settingsReinitInFlight)
        {
            s_settingsReinitRerun = true;
            for (auto& cb : initialCbs)
            {
                s_settingsReinitPendingCbs.push_back(std::move(cb));
            }
            return;
        }
        s_settingsReinitInFlight = true;
        s_settingsReinitRerun = false;
        s_settingsReinitPendingCbs.clear();
        if (s_settingsReinitThread.joinable())
        {
            s_settingsReinitThread.join();
        }

        s_settingsReinitThread = std::thread([dq, exitingFlag, currentCbs = std::move(initialCbs)]() mutable
        {
            for (;;)
            {
                if (s_settingsReinitStopping.load(std::memory_order_acquire) ||
                    (exitingFlag && exitingFlag->load(std::memory_order_acquire)))
                {
                    std::lock_guard<std::mutex> innerLock(s_settingsReinitMutex);
                    s_settingsReinitInFlight = false;
                    s_settingsReinitRerun = false;
                    s_settingsReinitPendingCbs.clear();
                    return;
                }

                g_MonitorManager.Reinitialize();
                if (!s_settingsReinitStopping.load(std::memory_order_acquire) &&
                    !(exitingFlag && exitingFlag->load(std::memory_order_acquire)))
                {
                    g_MonitorManager.UpdateFnSyncListener();
                }

                std::vector<std::function<void()>> doneCbs = std::move(currentCbs);
                bool rerun = false;
                {
                    std::lock_guard<std::mutex> innerLock(s_settingsReinitMutex);
                    if (s_settingsReinitRerun && !s_settingsReinitStopping.load(std::memory_order_acquire))
                    {
                        s_settingsReinitRerun = false;
                        currentCbs.swap(s_settingsReinitPendingCbs);
                        s_settingsReinitPendingCbs.clear();
                        rerun = true;
                    }
                    else
                    {
                        s_settingsReinitRerun = false;
                        s_settingsReinitPendingCbs.clear();
                        s_settingsReinitInFlight = false;
                    }
                }

                if (!doneCbs.empty() &&
                    !s_settingsReinitStopping.load(std::memory_order_acquire) &&
                    !(exitingFlag && exitingFlag->load(std::memory_order_acquire)))
                {
                    dq.TryEnqueue([exitingFlag, cbs = std::move(doneCbs)]() mutable
                    {
                        if (s_settingsReinitStopping.load(std::memory_order_acquire) ||
                            (exitingFlag && exitingFlag->load(std::memory_order_acquire))) return;
                        for (auto& fn : cbs)
                        {
                            if (fn) fn();
                        }
                    });
                }

                if (!rerun)
                {
                    break;
                }
            }
        });
    }

    static std::wstring FormatIntPlaceholder(std::wstring text, int value)
    {
        std::wstring rep = std::to_wstring(value);
        size_t pos = 0;
        while ((pos = text.find(L"%d", pos)) != std::wstring::npos)
        {
            text.replace(pos, 2, rep);
            pos += rep.size();
        }
        return text;
    }

    struct SunIconPreset
    {
        const wchar_t* spec;
        const wchar_t* locKey;
        const wchar_t* label;
    };

    static const SunIconPreset kSunIconPresets[] = {
        { L"preset:sun",        L"Preset_Sun_Default", L"Sun (Default)" },
        { L"preset:sun-dark",   L"Preset_Sun_Dark",    L"Sun (Dark)" },
        { L"preset:sun-black",  L"Preset_Sun_Black",   L"Sun (Black)" },
        { L"preset:sun-white",  L"Preset_Sun_White",   L"Sun (White)" },
        { L"preset:sun-red",    L"Preset_Sun_Red",     L"Sun (Red)" },
        { L"preset:sun-orange", L"Preset_Sun_Orange",  L"Sun (Orange)" },
        { L"preset:sun-green",  L"Preset_Sun_Green",   L"Sun (Green)" },
        { L"preset:sun-teal",   L"Preset_Sun_Teal",    L"Sun (Teal)" },
        { L"preset:sun-blue",   L"Preset_Sun_Blue",    L"Sun (Blue)" },
        { L"preset:sun-purple", L"Preset_Sun_Purple",  L"Sun (Purple)" },
        { L"preset:sun-pink",   L"Preset_Sun_Pink",    L"Sun (Pink)" },
        { L"preset:sun-gray",   L"Preset_Sun_Gray",    L"Sun (Gray)" },
    };

    static void PopulateSunPresetComboBox(winrt::Microsoft::UI::Xaml::Controls::ComboBox const& cb, bool forceRefresh = false)
    {
        if (!cb) return;
        if (cb.Items().Size() > 0 && !forceRefresh) return;
        int prevIdx = cb.SelectedIndex();
        cb.Items().Clear();
        for (const auto& p : kSunIconPresets)
        {
            cb.Items().Append(winrt::box_value(winrt::hstring(g_Loc.Get(p.locKey, p.label))));
        }
        cb.Items().Append(winrt::box_value(winrt::hstring(g_Loc.Get(L"Preset_CustomFile", L"Custom File..."))));
        if (prevIdx >= 0 && prevIdx < static_cast<int>(cb.Items().Size()))
        {
            cb.SelectedIndex(prevIdx);
        }
    }

    static void SelectSunPresetInComboBox(winrt::Microsoft::UI::Xaml::Controls::ComboBox const& cb, const std::wstring& spec)
    {
        if (!cb) return;
        PopulateSunPresetComboBox(cb);
        int presetCount = static_cast<int>(std::size(kSunIconPresets));
        for (int i = 0; i < presetCount; ++i)
        {
            if (_wcsicmp(spec.c_str(), kSunIconPresets[i].spec) == 0)
            {
                cb.SelectedIndex(i);
                return;
            }
        }
        if (!spec.empty() && spec.rfind(L"preset:", 0) != 0)
        {
            cb.SelectedIndex(presetCount); // "Custom File..."
        }
        else
        {
            cb.SelectedIndex(0);
        }
    }

    static void UpdateCustomIconPreview(winrt::Microsoft::UI::Xaml::Controls::Image const& img, const std::wstring& spec)
    {
        if (!img) return;
        const int sz = 32;
        HICON hIcon = TrayIcon::LoadCustomIconForSpec(spec, sz);
        if (!hIcon)
        {
            hIcon = TrayIcon::LoadCustomIconForSpec(L"preset:sun-blue", sz);
        }
        if (!hIcon) return;

        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = sz;
        bmi.bmiHeader.biHeight = -sz; // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HDC hdcScreen = GetDC(NULL);
        HDC hdcMem = CreateCompatibleDC(hdcScreen);
        HBITMAP hBmp = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (hBmp && bits)
        {
            HGDIOBJ oldObj = SelectObject(hdcMem, hBmp);
            memset(bits, 0, sz * sz * 4);
            DrawIconEx(hdcMem, 0, 0, hIcon, sz, sz, 0, NULL, DI_NORMAL);
            SelectObject(hdcMem, oldObj);

            uint32_t* pPixels = reinterpret_cast<uint32_t*>(bits);
            int totalPixels = sz * sz;
            bool hasAlpha = false;
            for (int i = 0; i < totalPixels; ++i)
            {
                if ((pPixels[i] & 0xFF000000) != 0)
                {
                    hasAlpha = true;
                    break;
                }
            }
            if (!hasAlpha)
            {
                for (int i = 0; i < totalPixels; ++i)
                {
                    if ((pPixels[i] & 0x00FFFFFF) != 0)
                    {
                        pPixels[i] |= 0xFF000000;
                    }
                }
            }

            winrt::Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap wb(sz, sz);
            auto buf = wb.PixelBuffer();
            auto byteAccess = buf.as<Windows::Storage::Streams::IBufferByteAccess>();
            byte* dst = nullptr;
            if (SUCCEEDED(byteAccess->Buffer(&dst)) && dst)
            {
                memcpy(dst, bits, sz * sz * 4);
            }
            wb.Invalidate();
            img.Source(wb);
        }
        if (hBmp) DeleteObject(hBmp);
        if (hdcMem) DeleteDC(hdcMem);
        if (hdcScreen) ReleaseDC(NULL, hdcScreen);
        DestroyIcon(hIcon);
    }
}
#include "../resources/resource.h"
#include <functional>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;

static HHOOK s_hKeyboardHook = NULL;
static winrt::ClickBrightness::implementation::SettingsWindow* s_currentCaptureInstance = nullptr;
static UINT s_captureMods = 0;
static UINT s_captureModMask = 0; // Individual L/R modifier bits for accurate release tracking
static UINT s_capturePeakMods = 0;
static bool s_captureModOnly = false;
static UINT s_captureLastModVk = 0;
static winrt::ClickBrightness::SettingsWindow s_settingsWindow{ nullptr };

static winrt::Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap HIconToWriteableBitmap(HICON hIcon, int width, int height)
{
    if (!hIcon) return nullptr;

    HDC hdcScreen = GetDC(NULL);
    HDC hdcMem = CreateCompatibleDC(hdcScreen);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // Top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* pBits = nullptr;
    HBITMAP hbm = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, &pBits, NULL, 0);
    if (!hbm || !pBits)
    {
        if (hbm) DeleteObject(hbm);
        DeleteDC(hdcMem);
        ReleaseDC(NULL, hdcScreen);
        return nullptr;
    }

    HBITMAP hOldBm = (HBITMAP)SelectObject(hdcMem, hbm);
    memset(pBits, 0, width * height * 4);

    DrawIconEx(hdcMem, 0, 0, hIcon, width, height, 0, NULL, DI_NORMAL);

    uint32_t* pPixels = reinterpret_cast<uint32_t*>(pBits);
    int totalPixels = width * height;
    bool hasAlpha = false;
    for (int i = 0; i < totalPixels; ++i)
    {
        if ((pPixels[i] & 0xFF000000) != 0)
        {
            hasAlpha = true;
            break;
        }
    }

    if (!hasAlpha)
    {
        for (int i = 0; i < totalPixels; ++i)
        {
            if ((pPixels[i] & 0x00FFFFFF) != 0)
            {
                pPixels[i] |= 0xFF000000;
            }
        }
    }

    winrt::Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap wb(width, height);
    auto buffer = wb.PixelBuffer();
    auto byteAccess = buffer.as<::Windows::Storage::Streams::IBufferByteAccess>();
    byte* destPixels = nullptr;
    if (SUCCEEDED(byteAccess->Buffer(&destPixels)) && destPixels)
    {
        memcpy(destPixels, pBits, width * height * 4);
    }

    SelectObject(hdcMem, hOldBm);
    DeleteObject(hbm);
    DeleteDC(hdcMem);
    ReleaseDC(NULL, hdcScreen);

    wb.Invalidate();
    return wb;
}

namespace winrt::ClickBrightness::implementation
{
    namespace
    {
        winrt::Microsoft::UI::Xaml::Media::Brush TryGetThemeBrush(const wchar_t* key);
    }

    SettingsWindow::SettingsWindow()
    {
        InitializeComponent();
        bool isDark = ThemeHelper::IsAppInDarkMode(g_Settings.appTheme);
        RootGrid().RequestedTheme(isDark ? ElementTheme::Dark : ElementTheme::Light);
        SetupWindow();
        SetupBackdrop();
        UpdateLocalizedStrings();
        InitializeControls();
        PopulateLanguageList();
        LoadSettingsToUI();
        ApplyTheme();
    }

    SettingsWindow::~SettingsWindow()
    {
        StopCapture(false);
        if (m_saveDebounceTimer)
        {
            m_saveDebounceTimer.Stop();
            if (m_saveDebounceTimerToken.value != 0)
            {
                m_saveDebounceTimer.Tick(m_saveDebounceTimerToken);
                m_saveDebounceTimerToken = {};
            }
            m_saveDebounceTimer = nullptr;
        }
        if (m_scheduleTimelineTimer)
        {
            m_scheduleTimelineTimer.Stop();
            if (m_scheduleTimelineTimerToken.value != 0)
            {
                m_scheduleTimelineTimer.Tick(m_scheduleTimelineTimerToken);
                m_scheduleTimelineTimerToken = {};
            }
            m_scheduleTimelineTimer = nullptr;
        }
        if (m_hwnd)
        {
            RemoveWindowSubclass(m_hwnd, SubclassProc, 1);
        }
        if (m_hIconBig)
        {
            ::DestroyIcon(m_hIconBig);
            m_hIconBig = nullptr;
        }
        if (m_hIconSmall)
        {
            ::DestroyIcon(m_hIconSmall);
            m_hIconSmall = nullptr;
        }
    }

    void SettingsWindow::SetupWindow()
    {
        auto windowNative = this->try_as<::IWindowNative>();
        if (windowNative)
        {
            windowNative->get_WindowHandle(&m_hwnd);
        }

        if (m_hwnd)
        {
            SetWindowSubclass(m_hwnd, SubclassProc, 1, reinterpret_cast<DWORD_PTR>(this));

            bool isDark = ThemeHelper::IsAppInDarkMode(g_Settings.appTheme);
            BOOL darkMode = isDark ? TRUE : FALSE;
            DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkMode, sizeof(darkMode));

            COLORREF captionColor = isDark ? RGB(32, 32, 32) : RGB(243, 243, 243);
            DwmSetWindowAttribute(m_hwnd, DWMWA_CAPTION_COLOR, &captionColor, sizeof(captionColor));

            BOOL forceDisableTransitions = FALSE;
            DwmSetWindowAttribute(m_hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &forceDisableTransitions, sizeof(forceDisableTransitions));

            // Load and apply application icons for window titlebar, taskbar button, preview thumbnail, and Alt-Tab
            HINSTANCE hInst = ::GetModuleHandleW(NULL);
            UINT dpi = GetDpiForWindow(m_hwnd);
            if (dpi == 0) dpi = 96;

            int iconBigSize = ::GetSystemMetricsForDpi(SM_CXICON, dpi);
            int iconSmallSize = ::GetSystemMetricsForDpi(SM_CXSMICON, dpi);
            if (iconBigSize <= 0) iconBigSize = 32;
            if (iconSmallSize <= 0) iconSmallSize = 16;

            m_hIconBig = (HICON)::LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                iconBigSize, iconBigSize, LR_DEFAULTCOLOR);
            if (!m_hIconBig)
            {
                m_hIconBig = (HICON)::LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR);
            }

            m_hIconSmall = (HICON)::LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                iconSmallSize, iconSmallSize, LR_DEFAULTCOLOR);
            if (!m_hIconSmall)
            {
                m_hIconSmall = (HICON)::LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
            }

            std::wstring icoFullPath;
            wchar_t exePath[MAX_PATH];
            if (::GetModuleFileNameW(NULL, exePath, MAX_PATH))
            {
                std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
                std::filesystem::path icoPath = dir / L"resources" / L"program.ico";
                if (std::filesystem::exists(icoPath))
                {
                    icoFullPath = icoPath.wstring();
                    if (!m_hIconBig)
                    {
                        m_hIconBig = (HICON)::LoadImageW(NULL, icoFullPath.c_str(), IMAGE_ICON, iconBigSize, iconBigSize, LR_LOADFROMFILE);
                    }
                    if (!m_hIconSmall)
                    {
                        m_hIconSmall = (HICON)::LoadImageW(NULL, icoFullPath.c_str(), IMAGE_ICON, iconSmallSize, iconSmallSize, LR_LOADFROMFILE);
                    }
                }
            }

            if (m_hIconBig)
            {
                ::SendMessageW(m_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(m_hIconBig));
            }
            if (m_hIconSmall)
            {
                ::SendMessageW(m_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(m_hIconSmall));
            }

            auto windowId = Microsoft::UI::GetWindowIdFromWindow(m_hwnd);
            m_appWindow = Microsoft::UI::Windowing::AppWindow::GetFromWindowId(windowId);

            if (m_appWindow)
            {
                m_appWindow.Title(L"ClickBrightness");
                if (!icoFullPath.empty())
                {
                    m_appWindow.SetIcon(icoFullPath);
                }
                else if (m_hIconSmall || m_hIconBig)
                {
                    HICON hIconForApp = m_hIconSmall ? m_hIconSmall : m_hIconBig;
                    m_appWindow.SetIcon(winrt::Microsoft::UI::IconId{ reinterpret_cast<uint64_t>(hIconForApp) });
                }

                // Set size and center on screen
                dpi = GetCurrentDpi();

                auto displayArea = Microsoft::UI::Windowing::DisplayArea::GetFromWindowId(
                    windowId, Microsoft::UI::Windowing::DisplayAreaFallback::Nearest);
                auto workArea = displayArea.WorkArea();
                int screenW = workArea.Width;
                int screenH = workArea.Height;

                int minW = MulDiv(640, dpi, 96);
                int minH = MulDiv(500, dpi, 96);

                bool restoredPlacement = false;
                if (g_Settings.settingsWindowHasPlacement &&
                    g_Settings.settingsWindowWidth > 0 &&
                    g_Settings.settingsWindowHeight > 0)
                {
                    winrt::Windows::Graphics::RectInt32 savedRc = {
                        g_Settings.settingsWindowX,
                        g_Settings.settingsWindowY,
                        g_Settings.settingsWindowWidth,
                        g_Settings.settingsWindowHeight
                    };
                    auto savedArea = Microsoft::UI::Windowing::DisplayArea::GetFromRect(
                        savedRc, Microsoft::UI::Windowing::DisplayAreaFallback::Nearest);
                    UINT savedDpi = DpiHelper::GetDpiForDisplayArea(savedArea);
                    if (savedDpi == 0) savedDpi = dpi;
                    int savedMinW = MulDiv(640, savedDpi, 96);
                    int savedMinH = MulDiv(500, savedDpi, 96);

                    if (g_Settings.settingsWindowWidth >= savedMinW &&
                        g_Settings.settingsWindowHeight >= savedMinH)
                    {
                        auto savedWork = savedArea.WorkArea();
                        int monW = savedWork.Width;
                        int monH = savedWork.Height;

                        int width = (std::clamp)(g_Settings.settingsWindowWidth, savedMinW, (std::max)(savedMinW, monW));
                        int height = (std::clamp)(g_Settings.settingsWindowHeight, savedMinH, (std::max)(savedMinH, monH));
                        int x = (std::clamp)(g_Settings.settingsWindowX, savedWork.X, (std::max)(savedWork.X, savedWork.X + savedWork.Width - width));
                        int y = (std::clamp)(g_Settings.settingsWindowY, savedWork.Y, (std::max)(savedWork.Y, savedWork.Y + savedWork.Height - height));

                        m_appWindow.MoveAndResize({ x, y, width, height });
                        restoredPlacement = true;
                    }
                }

                if (!restoredPlacement)
                {
                    int width = DpiHelper::Scale(1130, dpi);
                    int height = DpiHelper::Scale(750, dpi);
                    if (width > screenW - DpiHelper::Scale(50, dpi))
                    {
                        width = screenW - DpiHelper::Scale(50, dpi);
                    }
                    if (height > screenH - DpiHelper::Scale(50, dpi))
                    {
                        height = screenH - DpiHelper::Scale(50, dpi);
                    }
                    width = (std::max)(width, minW);
                    height = (std::max)(height, minH);

                    int x = workArea.X + (screenW - width) / 2;
                    int y = workArea.Y + (screenH - height) / 2;

                    m_appWindow.MoveAndResize({ x, y, width, height });
                }

                if (g_Settings.settingsWindowMaximized)
                {
                    if (auto presenter = m_appWindow.Presenter().try_as<Microsoft::UI::Windowing::OverlappedPresenter>())
                    {
                        presenter.Maximize();
                    }
                }

                // Workaround for WinUI issue #9934:
                // https://github.com/microsoft/microsoft-ui-xaml/issues/9934
                if (auto presenter = m_appWindow.Presenter().try_as<Microsoft::UI::Windowing::OverlappedPresenter>())
                {
                    m_windowPresenter = presenter;
                    m_currentWindowState = m_windowPresenter.State();
                    AdjustNavigationViewMargin(true);
                }

                m_appWindow.Changed([this](Microsoft::UI::Windowing::AppWindow const& sender, Microsoft::UI::Windowing::AppWindowChangedEventArgs const& args)
                {
                    if (m_isClosing) return;
                    AdjustNavigationViewMargin();
                    if (!args.DidPositionChange() && !args.DidSizeChange()) return;
                    if (auto presenter = sender.Presenter().try_as<Microsoft::UI::Windowing::OverlappedPresenter>())
                    {
                        auto state = presenter.State();
                        if (state == Microsoft::UI::Windowing::OverlappedPresenterState::Restored)
                        {
                            auto pos = sender.Position();
                            auto sz = sender.Size();
                            if (sz.Width > 0 && sz.Height > 0)
                            {
                                g_Settings.settingsWindowHasPlacement = true;
                                g_Settings.settingsWindowX = pos.X;
                                g_Settings.settingsWindowY = pos.Y;
                                g_Settings.settingsWindowWidth = sz.Width;
                                g_Settings.settingsWindowHeight = sz.Height;
                                g_Settings.settingsWindowMaximized = false;
                                ScheduleSave();
                            }
                        }
                        else if (state == Microsoft::UI::Windowing::OverlappedPresenterState::Maximized)
                        {
                            g_Settings.settingsWindowMaximized = true;
                            ScheduleSave();
                        }
                    }
                });

                m_appWindow.Closing([this](auto&&, Microsoft::UI::Windowing::AppWindowClosingEventArgs const&)
                {
                    m_isClosing = true;
                    StopCapture(false);
                    if (m_saveDebounceTimer) m_saveDebounceTimer.Stop();
                    FlushPendingSave();
                    if (g_Settings.settingsWindowHasPlacement || g_Settings.settingsWindowMaximized)
                    {
                        g_Settings.Save();
                    }

                    bool isDark = ThemeHelper::IsAppInDarkMode(g_Settings.appTheme);
                    winrt::Windows::UI::Color solidBg = isDark
                        ? winrt::Microsoft::UI::ColorHelper::FromArgb(255, 32, 32, 32)
                        : winrt::Microsoft::UI::ColorHelper::FromArgb(255, 243, 243, 243);
                    RootGrid().Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(solidBg));
                    try { SystemBackdrop(nullptr); } catch (...) {}

                    s_settingsWindow = nullptr;
                });
            }
        }

        this->Activated([this](auto&&, winrt::Microsoft::UI::Xaml::WindowActivatedEventArgs const& args)
        {
            if (args.WindowActivationState() == winrt::Microsoft::UI::Xaml::WindowActivationState::Deactivated)
            {
                if (m_captureTarget != 0)
                {
                    StopCapture(false);
                }
            }
        });

        this->Closed([this](auto&&, auto&&)
        {
            if (m_saveDebounceTimer) m_saveDebounceTimer.Stop();
            if (m_scheduleTimelineTimer) m_scheduleTimelineTimer.Stop();
            FlushPendingSave();
            StopCapture(false);
            try { SystemBackdrop(nullptr); } catch (...) {}
            s_settingsWindow = nullptr;
        });

        ExtendsContentIntoTitleBar(true);
        SetTitleBar(AppTitleBar());

        if (m_appWindow && m_appWindow.TitleBar())
        {
            try
            {
                m_appWindow.TitleBar().PreferredHeightOption(Microsoft::UI::Windowing::TitleBarHeightOption::Tall);
            }
            catch (...)
            {
            }
        }

        RootGrid().ActualThemeChanged([this](auto&&, auto&&)
        {
            UpdateTitleBarButtons(RootGrid().ActualTheme() == ElementTheme::Dark);
        });
        RootGrid().Loaded([this](auto&&, auto&&)
        {
            UpdateTitleBarButtons(RootGrid().ActualTheme() == ElementTheme::Dark);
        });
        RootGrid().PointerPressed([this](auto&&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e)
        {
            auto props = e.GetCurrentPoint(nullptr).Properties();
                if (props.IsXButton1Pressed())
                {
                    if (m_isShowingSearchResults)
                    {
                        ExitSearchResults();
                        e.Handled(true);
                    }
                    else if (m_currentMonitorsSubpage == L"Schedule_Location" && !m_scheduleLocationReturnSubpage.empty())
                    {
                        std::wstring backTarget = std::move(m_scheduleLocationReturnSubpage);
                        m_scheduleLocationReturnSubpage.clear();
                        OpenMonitorsSubpage(backTarget);
                        e.Handled(true);
                    }
                    else if (m_currentMonitorsSubpage == L"Schedule_Levels" && !m_scheduleLevelsReturnSubpage.empty())
                    {
                        std::wstring backTarget = std::move(m_scheduleLevelsReturnSubpage);
                        m_scheduleLevelsReturnSubpage.clear();
                        OpenMonitorsSubpage(backTarget);
                        e.Handled(true);
                    }
                    else if (m_currentMonitorsSubpage == L"Schedule_EnergyLevels" && !m_scheduleEnergyLevelsReturnSubpage.empty())
                    {
                        std::wstring backTarget = std::move(m_scheduleEnergyLevelsReturnSubpage);
                        m_scheduleEnergyLevelsReturnSubpage.clear();
                        OpenMonitorsSubpage(backTarget);
                        e.Handled(true);
                    }
                    else if (m_currentMonitorsSubpage.rfind(L"Schedule_", 0) == 0)
                    {
                        OpenMonitorsSubpage(L"Schedule");
                        e.Handled(true);
                    }
                    else if (!m_currentMonitorsSubpage.empty())
                    {
                        OpenMonitorsSubpage(L"");
                        e.Handled(true);
                    }
                    else if (!m_currentTimingsSubpage.empty())
                    {
                        OpenTimingsSubpage(L"");
                        e.Handled(true);
                    }
                }
        });
    }

    // Adjusts the NavigationView margin based on the window state
    // to fix the gap between the caption buttons and the NavigationView.
    void SettingsWindow::AdjustNavigationViewMargin(bool force)
    {
        if (!m_windowPresenter || !NavView()) return;
        auto state = m_windowPresenter.State();
        if (state == m_currentWindowState && !force) return;

        NavView().Margin(state == Microsoft::UI::Windowing::OverlappedPresenterState::Maximized
            ? winrt::Microsoft::UI::Xaml::Thickness{ 0, -1, 0, 0 }
            : winrt::Microsoft::UI::Xaml::Thickness{ 0, -2, 0, 0 });
        m_currentWindowState = state;
    }

    void SettingsWindow::SetBackButtonUsable(bool usable)
    {
        AppTitleBar().IsBackButtonEnabled(usable);
        AppTitleBar().IsBackButtonVisible(usable);
    }

    void SettingsWindow::ExitSearchResults()
    {
        if (!m_isShowingSearchResults) return;
        m_isShowingSearchResults = false;

        auto children = SubmenuContainer().Children();
        children.Clear();

        if (m_lastNavTag == L"Monitors")
        {
            EnsureTrayTabLoaded();
            m_monitorsPanel.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
            children.Append(m_monitorsPanel);
            SetBackButtonUsable(!m_currentMonitorsSubpage.empty());
        }
        else if (m_lastNavTag == L"Timings")
        {
            m_timingsPanel.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
            children.Append(m_timingsPanel);
            SetBackButtonUsable(!m_currentTimingsSubpage.empty());
        }
        else if (m_lastNavTag == L"About")
        {
            EnsureAboutTabLoaded();
            m_aboutPanel.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
            children.Append(m_aboutPanel);
            SetBackButtonUsable(false);
        }
        else
        {
            m_generalPanel.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
            children.Append(m_generalPanel);
            SetBackButtonUsable(false);
        }
    }

    void SettingsWindow::SetupBackdrop()
    {
        try
        {
            if (g_Settings.transparencyEnabled)
            {
                SystemBackdrop(winrt::Microsoft::UI::Xaml::Media::MicaBackdrop());
            }
            else
            {
                SystemBackdrop(nullptr);
            }
        }
        catch (...)
        {
        }
    }

    void SettingsWindow::UpdateTitleBarButtons(bool isDark)
    {
        if (m_appWindow && m_appWindow.TitleBar())
        {
            auto tb = m_appWindow.TitleBar();
            tb.ButtonBackgroundColor(Microsoft::UI::Colors::Transparent());
            tb.ButtonInactiveBackgroundColor(Microsoft::UI::Colors::Transparent());
            if (isDark)
            {
                tb.ButtonForegroundColor(Microsoft::UI::Colors::White());
                tb.ButtonHoverForegroundColor(Microsoft::UI::Colors::White());
                tb.ButtonPressedForegroundColor(Microsoft::UI::Colors::White());
                tb.ButtonInactiveForegroundColor(winrt::Microsoft::UI::ColorHelper::FromArgb(255, 160, 160, 160));
                tb.ButtonHoverBackgroundColor(winrt::Microsoft::UI::ColorHelper::FromArgb(40, 255, 255, 255));
                tb.ButtonPressedBackgroundColor(winrt::Microsoft::UI::ColorHelper::FromArgb(60, 255, 255, 255));
            }
            else
            {
                tb.ButtonForegroundColor(Microsoft::UI::Colors::Black());
                tb.ButtonHoverForegroundColor(Microsoft::UI::Colors::Black());
                tb.ButtonPressedForegroundColor(Microsoft::UI::Colors::Black());
                tb.ButtonInactiveForegroundColor(winrt::Microsoft::UI::ColorHelper::FromArgb(255, 120, 120, 120));
                tb.ButtonHoverBackgroundColor(winrt::Microsoft::UI::ColorHelper::FromArgb(25, 0, 0, 0));
                tb.ButtonPressedBackgroundColor(winrt::Microsoft::UI::ColorHelper::FromArgb(50, 0, 0, 0));
            }
        }
    }

    void SettingsWindow::ApplyTheme()
    {
        bool isDark = ThemeHelper::IsAppInDarkMode(g_Settings.appTheme);
        auto targetTheme = isDark ? Microsoft::UI::Xaml::ElementTheme::Dark : Microsoft::UI::Xaml::ElementTheme::Light;
        RootGrid().RequestedTheme(targetTheme);
        auto navRes = NavView().Resources();
        if (g_Settings.transparencyEnabled)
        {
            RootGrid().Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(winrt::Microsoft::UI::Colors::Transparent()));
            navRes.Remove(winrt::box_value(L"NavigationViewExpandedPaneBackground"));
            navRes.Remove(winrt::box_value(L"NavigationViewDefaultPaneBackground"));
        }
        else
        {
            winrt::Windows::UI::Color solidBg = isDark
                ? winrt::Microsoft::UI::ColorHelper::FromArgb(255, 32, 32, 32)
                : winrt::Microsoft::UI::ColorHelper::FromArgb(255, 243, 243, 243);
            auto solidBrush = winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(solidBg);
            RootGrid().Background(solidBrush);
            navRes.Insert(winrt::box_value(L"NavigationViewExpandedPaneBackground"), solidBrush);
            navRes.Insert(winrt::box_value(L"NavigationViewDefaultPaneBackground"), solidBrush);
        }
        // Force NavigationView to re-resolve pane background brushes immediately
        NavView().RequestedTheme(Microsoft::UI::Xaml::ElementTheme::Default);
        NavView().RequestedTheme(targetTheme);

        if (m_hwnd)
        {
            BOOL darkMode = isDark ? TRUE : FALSE;
            DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkMode, sizeof(darkMode));

            COLORREF captionColor = isDark ? RGB(32, 32, 32) : RGB(243, 243, 243);
            DwmSetWindowAttribute(m_hwnd, DWMWA_CAPTION_COLOR, &captionColor, sizeof(captionColor));
        }

        UpdateTitleBarButtons(isDark);
        UpdateScheduleTimeline();

        // Update dynamically created extra schedule slot cards (their brushes were captured at construction)
        {
            auto makeBrush = [](uint8_t a, uint8_t r, uint8_t g, uint8_t b)
            {
                return winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(
                    winrt::Microsoft::UI::ColorHelper::FromArgb(a, r, g, b));
            };
            auto cardBg = isDark ? makeBrush(13, 255, 255, 255) : makeBrush(179, 255, 255, 255);
            auto cardBorder = isDark ? makeBrush(26, 0, 0, 0) : makeBrush(15, 0, 0, 0);
            auto secFg = isDark ? makeBrush(200, 255, 255, 255) : makeBrush(158, 0, 0, 0);

            auto rethemeSlotList = [&](auto const& slots)
            {
                for (const auto& slot : slots)
                {
                    if (!slot.container) continue;
                    if (slot.timeDescText) slot.timeDescText.Foreground(secFg);
                    if (slot.brightDescText) slot.brightDescText.Foreground(secFg);
                    for (auto const& child : slot.container.Children())
                    {
                        if (auto card = child.try_as<winrt::Microsoft::UI::Xaml::Controls::Border>())
                        {
                            card.Background(cardBg);
                            card.BorderBrush(cardBorder);
                            if (auto grid = card.Child().try_as<winrt::Microsoft::UI::Xaml::Controls::Grid>())
                            {
                                for (auto const& gc : grid.Children())
                                {
                                    if (auto icon = gc.try_as<winrt::Microsoft::UI::Xaml::Controls::FontIcon>())
                                    {
                                        icon.Foreground(secFg);
                                    }
                                }
                            }
                        }
                    }
                }
            };
            rethemeSlotList(m_scheduleExtraSlotsUI);
            rethemeSlotList(m_scheduleEnergyExtraSlotsUI);
        }

        if (m_isShowingSearchResults && SearchResultsListPanel())
        {
            auto cardBg = TryGetThemeBrush(L"CardBackgroundFillColorDefaultBrush");
            auto cardStroke = TryGetThemeBrush(L"CardStrokeColorDefaultBrush");
            auto secondaryBrush = TryGetThemeBrush(L"TextFillColorSecondaryBrush");
            for (auto const& child : SearchResultsListPanel().Children())
            {
                if (auto card = child.try_as<winrt::Microsoft::UI::Xaml::Controls::Button>())
                {
                    if (cardBg) card.Background(cardBg);
                    if (cardStroke) card.BorderBrush(cardStroke);
                    if (auto grid = card.Content().try_as<winrt::Microsoft::UI::Xaml::Controls::Grid>())
                    {
                        for (auto const& gc : grid.Children())
                        {
                            if (auto stack = gc.try_as<winrt::Microsoft::UI::Xaml::Controls::StackPanel>())
                            {
                                if (stack.Children().Size() >= 2)
                                {
                                    if (auto catText = stack.Children().GetAt(1).try_as<winrt::Microsoft::UI::Xaml::Controls::TextBlock>())
                                    {
                                        if (secondaryBrush) catText.Foreground(secondaryBrush);
                                    }
                                }
                            }
                            else if (auto chevron = gc.try_as<winrt::Microsoft::UI::Xaml::Controls::FontIcon>())
                            {
                                if (secondaryBrush) chevron.Foreground(secondaryBrush);
                            }
                        }
                    }
                }
            }
        }

        if (m_hasAvailableUpdate && !m_availableUpdate.releaseNotes.empty() && !m_updateDownloadInProgress)
        {
            ShowUpdateAvailableUI(m_availableUpdate);
        }
    }

    UINT SettingsWindow::GetCurrentDpi()
    {
        try
        {
            if (auto root = RootGrid().XamlRoot())
            {
                double scale = root.RasterizationScale();
                if (scale > 0.0)
                {
                    return static_cast<UINT>(scale * 96.0 + 0.5);
                }
            }
        }
        catch (...) {}
        UINT dpi = m_hwnd ? GetDpiForWindow(m_hwnd) : 96;
        return (dpi == 0) ? 96 : dpi;
    }

    void SettingsWindow::EnsureTimersInitialized()
    {
        auto dq = this->DispatcherQueue();
        if (!dq) return;

        if (!m_saveDebounceTimer)
        {
            m_saveDebounceTimer = dq.CreateTimer();
            m_saveDebounceTimer.IsRepeating(false);
            m_saveDebounceTimer.Interval(std::chrono::milliseconds(250));
            m_saveDebounceTimerToken = m_saveDebounceTimer.Tick([weak = get_weak()](auto&&, auto&&)
            {
                if (auto strong = weak.get())
                {
                    strong->FlushPendingSave();
                }
            });
        }
        if (!m_scheduleTimelineTimer)
        {
            m_scheduleTimelineTimer = dq.CreateTimer();
            m_scheduleTimelineTimer.IsRepeating(true);
            m_scheduleTimelineTimer.Interval(std::chrono::seconds(15));
            m_scheduleTimelineTimerToken = m_scheduleTimelineTimer.Tick([weak = get_weak()](auto&&, auto&&)
            {
                auto strong = weak.get();
                if (!strong) return;
                if (strong->m_hwnd && IsWindowVisible(strong->m_hwnd) &&
                    strong->ScheduleTimelineCard().Visibility() == winrt::Microsoft::UI::Xaml::Visibility::Visible)
                {
                    strong->UpdateScheduleTimeline();
                }
            });
        }
    }

    void SettingsWindow::UpdateScheduleTimelineTimer()
    {
        if (m_hwnd && IsWindowVisible(m_hwnd) &&
            ScheduleTimelineCard().Visibility() == winrt::Microsoft::UI::Xaml::Visibility::Visible)
        {
            EnsureTimersInitialized();
            if (m_scheduleTimelineTimer) m_scheduleTimelineTimer.Start();
        }
        else if (m_scheduleTimelineTimer)
        {
            m_scheduleTimelineTimer.Stop();
        }
    }

    void SettingsWindow::ApplyAndSave()
    {
        if (m_isUpdatingUI) return;

        if (m_saveDebounceTimer)
        {
            m_saveDebounceTimer.Stop();
        }
        bool doTray = m_pendingSaveTray;
        bool doPowerRules = m_pendingSavePowerRules;
        bool doTrayTheme = m_pendingSaveTrayTheme;
        bool doRefreshSchedule = m_pendingSaveRefreshSchedule;
        m_pendingSave = false;
        m_pendingSaveHotkeys = false;
        m_pendingSaveTray = false;
        m_pendingSavePowerRules = false;
        m_pendingSaveTrayTheme = false;
        m_pendingSaveRefreshSchedule = false;

        SaveCurrentMonitorConfigFromUI();
        g_Settings.Save();
        HWND hMain = FindWindowW(L"ClickBrightness_MessageWndClass", NULL);
        if (hMain && !g_MonitorManager.IsRemoteSession())
        {
            g_HotkeyManager.RegisterAll(hMain);
        }
        if (doTrayTheme)
        {
            g_TrayIcon.OnThemeChanged();
        }
        g_TrayIcon.SyncExtraTrayIcons(doTray);
        if (doTray)
        {
            g_FlyoutWindow.RefreshOnDisplayChange();
        }
        if (doPowerRules)
        {
            ScheduleManager::CheckPowerRules(true);
        }
        if (doRefreshSchedule)
        {
            ScheduleManager::Refresh();
        }
    }

    void SettingsWindow::ScheduleSave(bool reRegisterHotkeys, bool syncTray, bool checkPowerRules, bool refreshTrayTheme, bool refreshSchedule)
    {
        if (m_isUpdatingUI) return;
        m_pendingSave = true;
        m_pendingSaveHotkeys |= reRegisterHotkeys;
        m_pendingSaveTray |= syncTray;
        m_pendingSavePowerRules |= checkPowerRules;
        m_pendingSaveTrayTheme |= refreshTrayTheme;
        m_pendingSaveRefreshSchedule |= refreshSchedule;
        EnsureTimersInitialized();
        if (m_saveDebounceTimer)
        {
            m_saveDebounceTimer.Stop();
            m_saveDebounceTimer.Interval(std::chrono::milliseconds(250));
            m_saveDebounceTimer.Start();
        }
        else
        {
            FlushPendingSave();
        }
    }

    void SettingsWindow::FlushPendingSave()
    {
        if (m_saveDebounceTimer)
        {
            m_saveDebounceTimer.Stop();
        }
        if (!m_pendingSave) return;
        bool doHotkeys = m_pendingSaveHotkeys;
        bool doTray = m_pendingSaveTray;
        bool doPowerRules = m_pendingSavePowerRules;
        bool doTrayTheme = m_pendingSaveTrayTheme;
        bool doRefreshSchedule = m_pendingSaveRefreshSchedule;
        m_pendingSave = false;
        m_pendingSaveHotkeys = false;
        m_pendingSaveTray = false;
        m_pendingSavePowerRules = false;
        m_pendingSaveTrayTheme = false;
        m_pendingSaveRefreshSchedule = false;

        SaveCurrentMonitorConfigFromUI();
        g_Settings.Save();
        if (doHotkeys)
        {
            HWND hMain = FindWindowW(L"ClickBrightness_MessageWndClass", NULL);
            if (hMain && !g_MonitorManager.IsRemoteSession())
            {
                g_HotkeyManager.RegisterAll(hMain);
            }
        }
        if (doTrayTheme)
        {
            g_TrayIcon.OnThemeChanged();
        }
        if (doTray)
        {
            g_TrayIcon.SyncExtraTrayIcons(true);
            g_FlyoutWindow.RefreshOnDisplayChange();
        }
        if (doPowerRules)
        {
            ScheduleManager::CheckPowerRules(true);
        }
        if (doRefreshSchedule)
        {
            ScheduleManager::Refresh();
        }
    }

    void SettingsWindow::InitializeControls()
    {
        // Cache panels initially
        m_generalPanel = GeneralPanel();
        m_monitorsPanel = MonitorsPanel();
        m_monitorsMainView = MonitorsMainView();
        m_monitorsSubpageView = MonitorsSubpageView();
        m_scheduleMenuView = ScheduleMenuSection();
        m_scheduleTimeView = ScheduleTimeSection();
        m_scheduleLevelsView = ScheduleLevelsSection();
        m_scheduleEnergyLevelsView = ScheduleEnergySaverLevelsSection();
        m_scheduleLocationView = SunScheduleSection();
        m_scheduleBatteryView = ScheduleBatterySection();
        m_scheduleEnergySaverView = ScheduleEnergySaverSection();
        m_timingsPanel = TimingsPanel();
        m_timingsMainView = TimingsMainView();
        m_timingsSubpageView = TimingsSubpageView();
        m_aboutPanel = AboutPanel();
        m_searchResultsPanel = SearchResultsPanel();

        // Load actual program icon for Titlebar and About page
        try
        {
            HICON hTitleIcon = m_hIconSmall;
            bool destroyTitleIcon = false;
            if (!hTitleIcon)
            {
                hTitleIcon = (HICON)::LoadImageW(::GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
                if (hTitleIcon) destroyTitleIcon = true;
            }
            if (!hTitleIcon)
            {
                wchar_t exePath[MAX_PATH];
                if (GetModuleFileNameW(NULL, exePath, MAX_PATH))
                {
                    std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
                    std::filesystem::path icoPath = dir / L"resources" / L"program.ico";
                    if (std::filesystem::exists(icoPath))
                    {
                        hTitleIcon = (HICON)::LoadImageW(NULL, icoPath.c_str(), IMAGE_ICON, 16, 16, LR_LOADFROMFILE);
                        if (hTitleIcon) destroyTitleIcon = true;
                    }
                }
            }
            if (hTitleIcon)
            {
                UINT dpi = GetCurrentDpi();
                int smIconSize = ::GetSystemMetricsForDpi(SM_CXSMICON, dpi);
                if (smIconSize <= 0) smIconSize = 16;
                auto wbTitle = HIconToWriteableBitmap(hTitleIcon, smIconSize, smIconSize);
                if (wbTitle)
                {
                    AppTitleBarIconSource().ImageSource(wbTitle);
                }
                if (destroyTitleIcon)
                {
                    ::DestroyIcon(hTitleIcon);
                }
            }
        }
        catch (...) {}

        // Start with only GeneralPanel attached to SubmenuContainer
        auto initialChildren = SubmenuContainer().Children();
        initialChildren.Clear();
        m_generalPanel.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
        initialChildren.Append(m_generalPanel);

        // Navigation Pane Submenus
        auto showNavTag = [this](winrt::hstring const& tag)
        {
            if (m_captureTarget != 0)
            {
                StopCapture(false);
            }
            auto children = SubmenuContainer().Children();
            children.Clear();
            m_isShowingSearchResults = false;
            m_lastNavTag = tag.c_str();

            if (tag == L"General")
            {
                m_generalPanel.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
                children.Append(m_generalPanel);
                SetBackButtonUsable(false);
            }
            else if (tag == L"Monitors")
            {
                EnsureTrayTabLoaded();
                m_monitorsPanel.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
                children.Append(m_monitorsPanel);
                OpenMonitorsSubpage(L"");
            }
            else if (tag == L"Timings")
            {
                m_timingsPanel.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
                children.Append(m_timingsPanel);
                OpenTimingsSubpage(L"");
            }
            else if (tag == L"About")
            {
                EnsureAboutTabLoaded();
                m_aboutPanel.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
                children.Append(m_aboutPanel);
                SetBackButtonUsable(false);
            }

            SettingsScrollViewer().ChangeView(nullptr, 0.0, nullptr, true);
        };

        NavView().SelectionChanged([showNavTag](winrt::Microsoft::UI::Xaml::Controls::NavigationView const&, winrt::Microsoft::UI::Xaml::Controls::NavigationViewSelectionChangedEventArgs const& args)
        {
            auto selectedItem = args.SelectedItem().try_as<winrt::Microsoft::UI::Xaml::Controls::NavigationViewItem>();
            if (!selectedItem) return;
            showNavTag(winrt::unbox_value_or<winrt::hstring>(selectedItem.Tag(), L""));
        });

        NavView().ItemInvoked([this, showNavTag](winrt::Microsoft::UI::Xaml::Controls::NavigationView const&, winrt::Microsoft::UI::Xaml::Controls::NavigationViewItemInvokedEventArgs const& args)
        {
            if (!m_isShowingSearchResults) return;
            auto invokedItem = args.InvokedItemContainer().try_as<winrt::Microsoft::UI::Xaml::Controls::NavigationViewItem>();
            if (!invokedItem) return;
            auto tag = winrt::unbox_value_or<winrt::hstring>(invokedItem.Tag(), L"");
            if (!tag.empty() && tag == m_lastNavTag)
            {
                showNavTag(tag);
            }
        });

        // Settings Search AutoSuggestBox
        struct SettingSearchEntry
        {
            std::wstring title;
            std::wstring category;
            std::wstring keywords;
            std::wstring navTag;
            winrt::Microsoft::UI::Xaml::FrameworkElement targetControl{ nullptr };
            std::wstring monitorId;
        };

        auto toLower = [](std::wstring s) -> std::wstring
        {
            if (!s.empty())
            {
                CharLowerBuffW(&s[0], static_cast<DWORD>(s.size()));
            }
            return s;
        };

        auto buildSearchEntries = [this, toLower]() -> std::vector<SettingSearchEntry>
        {
            std::wstring catGen = g_Loc.Get(L"Nav_General", L"General").c_str();
            std::wstring catMon = g_Loc.Get(L"Nav_Monitors", L"Monitors").c_str();
            std::wstring catTim = g_Loc.Get(L"Nav_Timings", L"Timings & Global").c_str();

            std::vector<SettingSearchEntry> entries = {
                // General
                { g_Loc.Get(L"Opt_Language", L"Language").c_str(), catGen, L"language locale english translate", L"General", LanguageComboBox() },
                { g_Loc.Get(L"Opt_AppTheme", L"App Theme").c_str(), catGen, L"theme dark light windows appearance", L"General", AppThemeComboBox() },
                { g_Loc.Get(L"Opt_TransparencyEffects", L"Transparency Effects").c_str(), catGen, L"transparency mica acrylic blur solid opaque backdrop", L"General", TransparencyEffectsToggle() },
                { g_Loc.Get(L"Opt_StartWithWindows", L"Start with Windows").c_str(), catGen, L"startup boot autostart logon windows", L"General", StartWithWindowsToggle() },
                { g_Loc.Get(L"Opt_PhysicalMonitors", L"Physical Monitors").c_str(), catGen, L"detect redetect hardware ddc/ci driver", L"General", RedetectMonitorsButton() },
                { g_Loc.Get(L"Opt_ImportExport", L"Import & Export Settings").c_str(), catGen, L"import export backup restore save load ini file config", L"General", ImportSettingsButton() },
                { g_Loc.Get(L"Opt_ResetDefaults", L"Reset Settings").c_str(), catGen, L"reset defaults restore factory", L"General", ResetDefaultsButton() },

                // Global Monitor Settings
                { g_Loc.Get(L"Opt_MainMonitor", L"Main Display").c_str(), catMon, L"main display primary monitor reference sync", L"Monitors", MainMonitorComboBox() },
                { g_Loc.Get(L"Opt_ShowSeparateInMultiFlyout", L"Show Separate Monitors in Multi-Monitor Flyout").c_str(), catMon, L"separate monitors multi monitor flyout show hide sliders", L"Monitors", ShowSeparateInMultiFlyoutToggle() },
                { g_Loc.Get(L"Opt_DisableTurnedOffControl", L"Disable Control for Turned-Off Monitors").c_str(), catMon, L"disable turned off monitor powered off standby brightness control", L"Monitors", DisableTurnedOffControlToggle() },
                { g_Loc.Get(L"Opt_SyncOverscrollMax", L"Overscroll at maximum limit").c_str(), catMon, L"overscroll 100 max limit sync offset range", L"Monitors_Brightness", SyncOverscrollMaxToggle() },
                { g_Loc.Get(L"Opt_SyncOverscrollMin", L"Overscroll at minimum limit").c_str(), catMon, L"overscroll 0 min limit sync offset range", L"Monitors_Brightness", SyncOverscrollMinToggle() },
                { g_Loc.Get(L"Opt_ConfigMonitor", L"Selected Display").c_str(), catMon, L"monitor display select configure", L"Monitors", ConfigMonitorComboBox() },
            };

            std::vector<SettingSearchEntry> perMonitorTemplates = {
                // Per-Monitor Controls
                { g_Loc.Get(L"Opt_MonitorEnabled", L"Brightness Control").c_str(), L"", L"enable disable monitor brightness control", L"Monitors", MonitorEnabledToggle() },
                { g_Loc.Get(L"Opt_MonitorCustomName", L"Monitor Name").c_str(), L"", L"monitor name label rename osd flyout", L"Monitors", MonitorCustomNameTextBox() },
                { g_Loc.Get(L"Opt_MonitorControlMode", L"Control Mode").c_str(), L"", L"control mode sync separate independent", L"Monitors", MonitorControlModeComboBox() },
                { g_Loc.Get(L"Opt_MonitorMinBrightness", L"Minimum Brightness (%)").c_str(), L"", L"minimum min brightness range clamp limit", L"Monitors_Brightness", MonitorMinBrightnessSlider() },
                { g_Loc.Get(L"Opt_MonitorMaxBrightness", L"Maximum Brightness (%)").c_str(), L"", L"maximum max brightness range clamp limit", L"Monitors_Brightness", MonitorMaxBrightnessSlider() },
                { g_Loc.Get(L"Opt_MonitorForceVcp10", L"Force Low-Level DDC/CI (VCP 0x10)").c_str(), L"", L"vcp 0x10 low level ddcci force compatibility", L"Monitors_Brightness", MonitorForceVcp10Toggle() },
                { g_Loc.Get(L"Opt_MonitorBlockDdcCi", L"Block DDC/CI Communication").c_str(), L"", L"block disable ddcci i2c probe stall freeze adapter cable", L"Monitors_Brightness", MonitorBlockDdcCiToggle() },
                { g_Loc.Get(L"Opt_MonitorPreferDdcOverHdr", L"Prefer DDC/CI in HDR Mode").c_str(), L"", L"hdr sdr white level ddcci brightness oled prefer", L"Monitors_Brightness", MonitorPreferDdcOverHdrToggle() },
                { g_Loc.Get(L"Opt_MonitorOffset", L"Brightness Offset (%)").c_str(), L"", L"offset relative sync main display", L"Monitors_Brightness", MonitorOffsetSlider() },

                // Shortcuts (under Monitors)
                { g_Loc.Get(L"Opt_HotkeyAdjust", L"Increase & Decrease Shortcuts").c_str(), L"", L"enable disable stepping shortcuts hotkeys", L"Monitors_Shortcuts", HotkeyAdjustToggle() },
                { g_Loc.Get(L"Opt_KeyUp", L"Increase Brightness").c_str(), L"", L"hotkey shortcut up raise f14", L"Monitors_Shortcuts", KeyUpButton() },
                { g_Loc.Get(L"Opt_KeyDown", L"Decrease Brightness").c_str(), L"", L"hotkey shortcut down lower f13", L"Monitors_Shortcuts", KeyDownButton() },
                { g_Loc.Get(L"Opt_Step", L"Brightness Step").c_str(), L"", L"step percentage increment shortcut", L"Monitors_Shortcuts", StepComboBox() },
                { g_Loc.Get(L"Opt_HotkeyAdjustShowOsd", L"Show OSD Banner").c_str(), L"", L"show osd banner stepping hotkeys", L"Monitors_Shortcuts", HotkeyAdjustShowOsdToggle() },
                { g_Loc.Get(L"Opt_HotkeyPresets", L"Preset Shortcuts").c_str(), L"", L"enable disable preset shortcuts hotkeys", L"Monitors_Shortcuts", HotkeyPresetsToggle() },
                { g_Loc.Get(L"Opt_KeyPreset1", L"Preset 1 Shortcut").c_str(), L"", L"preset 1 shortcut hotkey f15", L"Monitors_Shortcuts", KeyPreset1Button() },
                { g_Loc.Get(L"Opt_Preset1Brightness", L"Preset 1 Brightness (%)").c_str(), L"", L"preset 1 brightness target level", L"Monitors_Shortcuts", Preset1BrightnessSlider() },
                { g_Loc.Get(L"Opt_KeyPreset2", L"Preset 2 Shortcut").c_str(), L"", L"preset 2 shortcut hotkey f16", L"Monitors_Shortcuts", KeyPreset2Button() },
                { g_Loc.Get(L"Opt_Preset2Brightness", L"Preset 2 Brightness (%)").c_str(), L"", L"preset 2 brightness target level", L"Monitors_Shortcuts", Preset2BrightnessSlider() },
                { g_Loc.Get(L"Opt_HotkeyPresetsShowOsd", L"Show OSD Banner").c_str(), L"", L"show osd banner preset shortcuts", L"Monitors_Shortcuts", HotkeyPresetsShowOsdToggle() },
                { g_Loc.Get(L"Opt_HotkeyPresetToggle", L"Preset Toggle Shortcut").c_str(), L"", L"enable disable preset toggle shortcut hotkey f17", L"Monitors_Shortcuts", HotkeyPresetToggleToggle() },
                { g_Loc.Get(L"Opt_KeyPresetToggle", L"Preset Toggle Shortcut").c_str(), L"", L"preset toggle shortcut hotkey f17", L"Monitors_Shortcuts", KeyPresetToggleButton() },
                { g_Loc.Get(L"Opt_PresetToggle1Brightness", L"Preset 1 Brightness (%)").c_str(), L"", L"preset toggle 1 brightness target level", L"Monitors_Shortcuts", PresetToggle1BrightnessSlider() },
                { g_Loc.Get(L"Opt_PresetToggle2Brightness", L"Preset 2 Brightness (%)").c_str(), L"", L"preset toggle 2 brightness target level", L"Monitors_Shortcuts", PresetToggle2BrightnessSlider() },
                { g_Loc.Get(L"Opt_HotkeyPresetToggleShowOsd", L"Show OSD Banner").c_str(), L"", L"show osd banner preset toggle shortcut", L"Monitors_Shortcuts", HotkeyPresetToggleShowOsdToggle() },
                { g_Loc.Get(L"Opt_ResetShortcuts", L"Reset Shortcuts").c_str(), L"", L"reset hotkeys shortcuts", L"Monitors_Shortcuts", ResetHotkeysButton() },

                // OSD Accent (under Monitors)
                { g_Loc.Get(L"Opt_OverlayUseWindowsAccent", L"Use Windows Accent Color").c_str(), L"", L"osd overlay accent windows color", L"Monitors_OSD", OverlayUseWindowsAccentToggle() },
                { g_Loc.Get(L"Opt_OverlayCustomAccent", L"Custom Accent Color").c_str(), L"", L"osd overlay custom accent color picker", L"Monitors_OSD", OverlayAccentColorPickerButton() },

                // System Tray (under Monitors)
                { g_Loc.Get(L"Opt_TrayShowPercentage", L"Tray Icon").c_str(), L"", L"tray icon percentage show disable colored hide follow windows font number live", L"Monitors_Tray", TrayPercentageModeComboBox() },
                { g_Loc.Get(L"Opt_TrayIconColor", L"Icon Color").c_str(), L"", L"tray icon percentage custom color picker light mode", L"Monitors_Tray", TrayIconColorPickerButton() },
                { g_Loc.Get(L"Opt_TrayIconDualColor", L"Separate Dark & Light Colors").c_str(), L"", L"tray icon percentage dual separate dark light color", L"Monitors_Tray", TrayIconDualColorToggle() },
                { g_Loc.Get(L"Opt_TrayIconColorDark", L"Dark Mode Color").c_str(), L"", L"tray icon percentage custom dark mode color picker", L"Monitors_Tray", TrayIconDarkColorPickerButton() },
                { g_Loc.Get(L"Opt_TrayCustomIcon", L"Custom Icon").c_str(), L"", L"tray custom icon preset sun browse ico", L"Monitors_Tray", TrayCustomIconPresetComboBox() },
                { g_Loc.Get(L"Opt_TrayIconDualCustomIcons", L"Separate Dark & Light Icons").c_str(), L"", L"tray custom icon dual separate dark light mode", L"Monitors_Tray", TrayIconDualCustomIconToggle() },
                { g_Loc.Get(L"Opt_TrayCustomIconDark", L"Dark Mode Icon").c_str(), L"", L"tray custom dark mode icon preset sun blue browse ico", L"Monitors_Tray", TrayCustomIconDarkPresetComboBox() },
                { g_Loc.Get(L"Opt_TrayFont", L"Tray Icon Font").c_str(), L"", L"tray font family typography", L"Monitors_Tray", TrayFontComboBox() },
                { g_Loc.Get(L"Opt_TrayFontWeight", L"Font Weight").c_str(), L"", L"tray font weight bold light semilight thin", L"Monitors_Tray", TrayFontWeightSlider() },
                { g_Loc.Get(L"Opt_TrayFontSize", L"Tray Font Size (%)").c_str(), L"", L"tray font size scale", L"Monitors_Tray", TrayFontSizeSlider() },
                { g_Loc.Get(L"Opt_TrayFontSize100", L"100% Width (%)").c_str(), L"", L"tray 100 width scale", L"Monitors_Tray", TrayFontSize100Slider() },
                { g_Loc.Get(L"Opt_TrayYOffset", L"Vertical Offset (px)").c_str(), L"", L"tray vertical offset y baseline", L"Monitors_Tray", TrayYOffsetSlider() },
                { g_Loc.Get(L"Opt_TrayWheel", L"Scroll on Tray Icon").c_str(), L"", L"tray scroll wheel mouse", L"Monitors_Tray", TrayWheelToggle() },
                { g_Loc.Get(L"Opt_TrayWheelStep", L"Brightness Step").c_str(), L"", L"tray scroll wheel step percentage", L"Monitors_Tray", TrayWheelStepComboBox() },
                { g_Loc.Get(L"Opt_TrayWheelShowOsd", L"Show OSD When Scrolling").c_str(), L"", L"tray scroll osd banner", L"Monitors_Tray", TrayWheelShowOsdToggle() },
                { g_Loc.Get(L"Opt_TrayMainWheel", L"Scroll on Main Tray Icon with Key").c_str(), L"", L"scroll main tray icon key modifier step", L"Monitors_Tray", TrayMainWheelToggle() },
                { g_Loc.Get(L"Opt_TrayMainWheelKey", L"Scroll Key").c_str(), L"", L"main tray scroll key modifier", L"Monitors_Tray", TrayMainWheelKeyButton() },
                { g_Loc.Get(L"Opt_TrayMiddleClick", L"Middle-Click Quick Action").c_str(), L"", L"tray middle click quick action", L"Monitors_Tray", TrayMiddleClickToggle() },
                { g_Loc.Get(L"Opt_TrayMiddleClickShowOsd", L"Show OSD On Middle-Click").c_str(), L"", L"tray middle click osd banner", L"Monitors_Tray", TrayMiddleClickShowOsdToggle() },
                { g_Loc.Get(L"Opt_TrayMiddleClickBrightness", L"Target Brightness (%)").c_str(), L"", L"tray middle click brightness target", L"Monitors_Tray", TrayMiddleClickSlider() },

                // Flyout Slider (under Monitors)
                { g_Loc.Get(L"Opt_FlyoutScrollEnabled", L"Slider Scrolling").c_str(), L"", L"flyout slider scroll wheel mouse enable", L"Monitors_Flyout", FlyoutScrollEnabledToggle() },
                { g_Loc.Get(L"Opt_FlyoutScrollStep", L"Scrolling Brightness Step").c_str(), L"", L"flyout slider scroll step percentage", L"Monitors_Flyout", FlyoutScrollStepComboBox() },
                { g_Loc.Get(L"Opt_FlyoutUseWindowsAccent", L"Use Windows Accent Color").c_str(), L"", L"flyout accent windows color", L"Monitors_Flyout", FlyoutUseWindowsAccentToggle() },
                { g_Loc.Get(L"Opt_FlyoutCustomAccent", L"Custom Accent Color").c_str(), L"", L"flyout custom accent color picker", L"Monitors_Flyout", FlyoutAccentColorPickerButton() },

                // Schedule (under Monitors)
                { g_Loc.Get(L"Opt_ScheduleMode", L"Automatic Schedule").c_str(), L"", L"schedule automatic enable toggle on off", L"Monitors_Schedule_Time", ScheduleEnabledToggle() },
                { g_Loc.Get(L"Opt_ScheduleGradual", L"Gradual Transitions").c_str(), L"", L"schedule gradual smooth fade transition ramp", L"Monitors_Schedule_Time", ScheduleGradualToggle() },
                { g_Loc.Get(L"Opt_ScheduleGradualDuration", L"Transition Duration").c_str(), L"", L"schedule gradual duration minutes fade", L"Monitors_Schedule_Time", ScheduleGradualDurationComboBox() },
                { g_Loc.Get(L"Opt_ScheduleUseEnergyLevels", L"Use Energy Saver levels on battery / Energy Saver").c_str(), L"", L"schedule energy saver battery custom time levels", L"Monitors_Schedule_Time", ScheduleUseEnergyLevelsToggle() },
                { g_Loc.Get(L"ScheduleLevelsSubcard_Title", L"Schedule Mode & Levels").c_str(), L"", L"schedule mode custom time sunrise sunset preview", L"Monitors_Schedule_Levels", ScheduleModeComboBox() },
                { g_Loc.Get(L"ScheduleEnergyLevelsSubcard_Title", L"Schedule Mode & Levels on Energy Saver").c_str(), L"", L"schedule mode energy saver battery custom time sunrise sunset preview", L"Monitors_Schedule_EnergyLevels", ScheduleEnergyModeComboBox() },
                { g_Loc.Get(L"Opt_ScheduleMore", L"Enable More Schedules").c_str(), L"", L"schedule more extra multiple times brightness", L"Monitors_Schedule_Levels", ScheduleMoreToggle() },
                { g_Loc.Get(L"Opt_ScheduleMoreCount", L"Extra Schedules Count").c_str(), L"", L"schedule more extra count 1 10", L"Monitors_Schedule_Levels", ScheduleMoreCountComboBox() },
                { g_Loc.Get(L"Opt_ScheduleDayBrightness", L"Daytime Brightness (%)").c_str(), L"", L"schedule day brightness level", L"Monitors_Schedule_Levels", ScheduleDayBrightnessSlider() },
                { g_Loc.Get(L"Opt_ScheduleNightBrightness", L"Nighttime Brightness (%)").c_str(), L"", L"schedule night brightness level", L"Monitors_Schedule_Levels", ScheduleNightBrightnessSlider() },
                { g_Loc.Get(L"Opt_ScheduleBattery", L"Change brightness on battery").c_str(), L"", L"schedule battery dc power ac restore", L"Monitors_Schedule_Battery", ScheduleBatteryToggle() },
                { g_Loc.Get(L"Opt_ScheduleEnergySaver", L"Change brightness on energy saver").c_str(), L"", L"schedule energy battery saver power restore", L"Monitors_Schedule_EnergySaver", ScheduleEnergySaverToggle() },
                { g_Loc.Get(L"ScheduleLocationSubcard_Title", L"Solar & Location").c_str(), L"", L"schedule sunrise sunset location latitude longitude offset", L"Monitors_Schedule_Location", ScheduleSunSourceComboBox() },
            };

            auto appendPerMonitorEntries = [&](const std::wstring& monCategory, const std::wstring& monKeywords, const std::wstring& monId)
            {
                for (const auto& tmpl : perMonitorTemplates)
                {
                    SettingSearchEntry entry = tmpl;
                    entry.category = monCategory;
                    if (!monKeywords.empty())
                    {
                        entry.keywords += L" " + monKeywords;
                    }
                    entry.monitorId = monId;
                    entries.push_back(std::move(entry));
                }
            };

            auto monitors = g_MonitorManager.GetMonitors();
            size_t monitorMultiplier = monitors.empty() ? 1 : monitors.size();
            entries.reserve(entries.size() + perMonitorTemplates.size() * monitorMultiplier + 21);
            if (monitors.empty())
            {
                appendPerMonitorEntries(catMon, L"", L"");
            }
            else
            {
                std::vector<std::pair<std::wstring, std::wstring>> monNames;
                std::map<std::wstring, int> nameCounts;
                for (const auto& mon : monitors)
                {
                    std::wstring rawName = !mon.friendlyName.empty() ? mon.friendlyName : mon.description;
                    std::wstring displayName = rawName;
                    auto cfg = g_Settings.FindMonitorConfig(mon.id);
                    if (cfg && !cfg->customName.empty())
                    {
                        displayName = cfg->customName;
                    }
                    if (displayName.empty())
                    {
                        displayName = mon.id;
                    }
                    nameCounts[toLower(displayName)]++;
                    monNames.push_back({ displayName, rawName });
                }

                for (size_t i = 0; i < monitors.size(); ++i)
                {
                    const auto& mon = monitors[i];
                    std::wstring label = monNames[i].first;
                    const std::wstring& rawName = monNames[i].second;
                    if (nameCounts[toLower(label)] > 1)
                    {
                        label += L" (" + std::to_wstring(i + 1) + L")";
                    }
                    std::wstring monKeywords = label;
                    if (!rawName.empty() && _wcsicmp(rawName.c_str(), label.c_str()) != 0)
                    {
                        monKeywords += L" " + rawName;
                    }
                    appendPerMonitorEntries(catMon + L" \u2022 " + label, monKeywords, mon.id);
                }
            }

            // Timings & Global
            entries.push_back({ g_Loc.Get(L"Opt_DisableWmiLimits", L"Disable limits for WMI displays").c_str(), catTim, L"wmi internal laptop delay debounce limits skip", L"Timings", DisableWmiLimitsToggle() });
            entries.push_back({ g_Loc.Get(L"Opt_DisableHdrLimits", L"Disable limits for HDR displays").c_str(), catTim, L"hdr sdr white level displayconfig delay debounce limits skip", L"Timings", DisableHdrLimitsToggle() });
            entries.push_back({ g_Loc.Get(L"Opt_DelayEnabled", L"Delayed Brightness Change").c_str(), catTim, L"delay debounce shortcut", L"Timings_Shortcuts", DelayEnabledToggle() });
            entries.push_back({ g_Loc.Get(L"Opt_WaitTime", L"Wait Time (ms)").c_str(), catTim, L"wait time delay ms shortcut", L"Timings_Shortcuts", DelaySlider() });
            entries.push_back({ g_Loc.Get(L"Opt_HoldSpeed", L"Hold Speed (ms)").c_str(), catTim, L"hold speed repeat interval shortcut", L"Timings_Shortcuts", RepeatSlider() });
            entries.push_back({ g_Loc.Get(L"Opt_OverlayTheme", L"OSD, Flyout & Right-Click Menu Theme").c_str(), catTim, L"osd overlay banner flyout right click context menu tray theme dark light", L"Timings", OverlayThemeComboBox() });
            entries.push_back({ g_Loc.Get(L"Opt_OverlayTimeout", L"Banner Duration (ms)").c_str(), catTim, L"osd overlay timeout duration hide ms", L"Timings_OSD", OverlayTimeoutSlider() });
            entries.push_back({ g_Loc.Get(L"Opt_OsdDnd", L"Suppress in Do Not Disturb").c_str(), catTim, L"osd dnd do not disturb focus assist quiet hours suppress", L"Timings_OSD", OsdDndToggle() });
            entries.push_back({ g_Loc.Get(L"Opt_OsdShowAnim", L"Show OSD Animation").c_str(), catTim, L"osd overlay animation slide show", L"Timings_OSD", OsdShowAnimToggle() });
            entries.push_back({ g_Loc.Get(L"Opt_OsdIconAnim", L"Animate OSD Icon").c_str(), catTim, L"osd overlay icon sun ray animation static", L"Timings_OSD", OsdIconAnimToggle() });
            entries.push_back({ g_Loc.Get(L"Opt_OsdAboveWinOsd", L"Show Above Windows 11 OSD").c_str(), catTim, L"osd overlay position above windows 11 volume brightness flyout", L"Timings_OSD", OsdAboveWinOsdToggle() });
            entries.push_back({ g_Loc.Get(L"Opt_TrayWheelDelay", L"Scrolling Hardware Delay").c_str(), catTim, L"tray scroll wheel delay debounce", L"Timings_Tray", TrayWheelDelayToggle() });
            entries.push_back({ g_Loc.Get(L"Opt_TrayWheelWaitTime", L"Scrolling Wait Time (ms)").c_str(), catTim, L"tray scroll wheel wait time ms", L"Timings_Tray", TrayWheelDelaySlider() });
            entries.push_back({ g_Loc.Get(L"Opt_FlyoutKeyboardEnabled", L"Keyboard Controls").c_str(), catTim, L"flyout keyboard arrow keys buttons navigation", L"Timings_Flyout", FlyoutKeyboardEnabledToggle() });
            entries.push_back({ g_Loc.Get(L"Opt_FlyoutScrollDelay", L"Slider Scrolling Delay").c_str(), catTim, L"flyout slider scroll delay debounce", L"Timings_Flyout", FlyoutScrollDelayToggle() });
            entries.push_back({ g_Loc.Get(L"Opt_FlyoutScrollWaitTime", L"Scrolling Wait Time (ms)").c_str(), catTim, L"flyout slider scroll wait time ms", L"Timings_Flyout", FlyoutScrollDelaySlider() });
            entries.push_back({ g_Loc.Get(L"Opt_FlyoutButtonDelay", L"Button Clicking Delay").c_str(), catTim, L"flyout button click delay debounce", L"Timings_Flyout", FlyoutButtonDelayToggle() });
            entries.push_back({ g_Loc.Get(L"Opt_FlyoutButtonWaitTime", L"Button Wait Time (ms)").c_str(), catTim, L"flyout button wait time ms", L"Timings_Flyout", FlyoutButtonDelaySlider() });

            entries.push_back({ g_Loc.Get(L"About_Title", L"About ClickBrightness").c_str(), g_Loc.Get(L"Nav_About", L"About").c_str(), L"about version info license github open source", L"About", AboutPanel() });
            entries.push_back({ g_Loc.Get(L"Update_AutoCheckTitle", L"Automatically check for updates").c_str(), g_Loc.Get(L"Nav_About", L"About").c_str(), L"update auto check github releases version upgrade", L"About", AutoCheckUpdatesToggle() });
            entries.push_back({ g_Loc.Get(L"Update_CheckTitle", L"Software Updates").c_str(), g_Loc.Get(L"Nav_About", L"About").c_str(), L"update check download install github releases upgrade", L"About", CheckUpdatesButton() });

            return entries;
        };

        auto navigateToEntry = [this](const SettingSearchEntry& entry)
        {
            std::wstring targetTab = L"General";
            if (entry.navTag.rfind(L"Monitors", 0) == 0) targetTab = L"Monitors";
            else if (entry.navTag.rfind(L"Timings", 0) == 0) targetTab = L"Timings";
            else if (entry.navTag == L"About") targetTab = L"About";

            if (m_isShowingSearchResults)
            {
                m_lastNavTag = targetTab;
                ExitSearchResults();
            }

            if (targetTab == L"Monitors" && !entry.monitorId.empty())
            {
                EnsureTrayTabLoaded();
                if (_wcsicmp(entry.monitorId.c_str(), m_selectedConfigMonitorId.c_str()) != 0)
                {
                    for (int i = 0; i < static_cast<int>(m_cachedMonitorIds.size()); ++i)
                    {
                        if (_wcsicmp(m_cachedMonitorIds[i].c_str(), entry.monitorId.c_str()) == 0)
                        {
                            SaveCurrentMonitorConfigFromUI();
                            m_selectedConfigMonitorId = m_cachedMonitorIds[i];
                            bool prevUpdating = m_isUpdatingUI;
                            m_isUpdatingUI = true;
                            ConfigMonitorComboBox().SelectedIndex(i);
                            m_isUpdatingUI = prevUpdating;
                            LoadMonitorConfigToUI();
                            break;
                        }
                    }
                }
            }

            if (entry.navTag == L"General") NavView().SelectedItem(NavItemGeneral());
            else if (entry.navTag == L"Monitors") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L""); }
            else if (entry.navTag == L"Monitors_Brightness") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"Brightness"); }
            else if (entry.navTag == L"Monitors_Shortcuts") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"Shortcuts"); }
            else if (entry.navTag == L"Monitors_OSD") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"OSD"); }
            else if (entry.navTag == L"Monitors_Tray") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"Tray"); }
            else if (entry.navTag == L"Monitors_Flyout") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"Flyout"); }
            else if (entry.navTag == L"Monitors_Schedule") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"Schedule"); }
            else if (entry.navTag == L"Monitors_Schedule_Time") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"Schedule_Time"); }
            else if (entry.navTag == L"Monitors_Schedule_Levels") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"Schedule_Levels"); }
            else if (entry.navTag == L"Monitors_Schedule_EnergyLevels") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"Schedule_EnergyLevels"); }
            else if (entry.navTag == L"Monitors_Schedule_Battery") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"Schedule_Battery"); }
            else if (entry.navTag == L"Monitors_Schedule_EnergySaver") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"Schedule_EnergySaver"); }
            else if (entry.navTag == L"Monitors_Schedule_Location") { EnsureTrayTabLoaded(); NavView().SelectedItem(NavItemMonitors()); OpenMonitorsSubpage(L"Schedule_Location"); }
            else if (entry.navTag == L"Timings") { NavView().SelectedItem(NavItemTimings()); OpenTimingsSubpage(L""); }
            else if (entry.navTag == L"Timings_Shortcuts") { NavView().SelectedItem(NavItemTimings()); OpenTimingsSubpage(L"Shortcuts"); }
            else if (entry.navTag == L"Timings_OSD") { NavView().SelectedItem(NavItemTimings()); OpenTimingsSubpage(L"OSD"); }
            else if (entry.navTag == L"Timings_Tray") { NavView().SelectedItem(NavItemTimings()); OpenTimingsSubpage(L"Tray"); }
            else if (entry.navTag == L"Timings_Flyout") { NavView().SelectedItem(NavItemTimings()); OpenTimingsSubpage(L"Flyout"); }
            else if (entry.navTag == L"About") { EnsureAboutTabLoaded(); NavView().SelectedItem(NavItemAbout()); }

            if (entry.targetControl)
            {
                auto weak = get_weak();
                this->DispatcherQueue().TryEnqueue([weak, ctrl = entry.targetControl]()
                {
                    auto strong = weak.get();
                    if (!strong || strong->m_isClosing) return;
                    try
                    {
                        if (ctrl.Visibility() == winrt::Microsoft::UI::Xaml::Visibility::Visible)
                        {
                            ctrl.StartBringIntoView();
                            if (auto focusable = ctrl.try_as<winrt::Microsoft::UI::Xaml::Controls::Control>())
                            {
                                focusable.Focus(winrt::Microsoft::UI::Xaml::FocusState::Programmatic);
                            }
                        }
                    }
                    catch (...) {}
                });
            }
        };

        auto matchesQueryTokens = [](const std::wstring& text, const std::vector<std::wstring>& tokens) -> bool
        {
            for (const auto& token : tokens)
            {
                if (text.find(token) == std::wstring::npos) return false;
            }
            return true;
        };

        auto splitQueryTokens = [toLower](const std::wstring& raw) -> std::vector<std::wstring>
        {
            std::vector<std::wstring> tokens;
            std::wstring lower = toLower(raw);
            size_t pos = 0;
            while (pos < lower.size())
            {
                size_t next = lower.find(L' ', pos);
                std::wstring token = (next == std::wstring::npos)
                    ? lower.substr(pos)
                    : lower.substr(pos, next - pos);
                if (!token.empty())
                {
                    tokens.push_back(token);
                }
                if (next == std::wstring::npos) break;
                pos = next + 1;
            }
            return tokens;
        };

        SettingsSearchBox().TextChanged([buildSearchEntries, toLower, splitQueryTokens, matchesQueryTokens](AutoSuggestBox const& sender, AutoSuggestBoxTextChangedEventArgs const& args)
        {
            if (args.Reason() != AutoSuggestionBoxTextChangeReason::UserInput) return;

            std::wstring rawQuery = sender.Text().c_str();
            std::wstring queryLower = toLower(rawQuery);
            auto tokens = splitQueryTokens(rawQuery);
            if (tokens.empty())
            {
                sender.ItemsSource(nullptr);
                return;
            }

            auto entries = buildSearchEntries();
            std::vector<SettingSearchEntry> matches;
            for (const auto& entry : entries)
            {
                // Check for every word entered (separated by space) in title, category, or search keywords
                std::wstring haystack = toLower(entry.title + L" " + entry.category + L" " + entry.keywords);
                if (matchesQueryTokens(haystack, tokens))
                {
                    matches.push_back(entry);
                }
            }

            auto suggestions = winrt::single_threaded_observable_vector<winrt::hstring>();
            if (!matches.empty())
            {
                std::sort(matches.begin(), matches.end(), [&toLower, &queryLower](const SettingSearchEntry& a, const SettingSearchEntry& b)
                {
                    std::wstring aTitle = toLower(a.title);
                    std::wstring bTitle = toLower(b.title);
                    bool aStarts = aTitle.rfind(queryLower, 0) == 0;
                    bool bStarts = bTitle.rfind(queryLower, 0) == 0;
                    if (aStarts != bStarts) return aStarts;
                    if (aTitle != bTitle) return aTitle < bTitle;
                    return toLower(a.category) < toLower(b.category);
                });

                for (const auto& entry : matches)
                {
                    suggestions.Append(winrt::hstring(entry.title + L"  (" + entry.category + L")"));
                }
            }
            else
            {
                suggestions.Append(g_Loc.Get(L"Search_NoResults", L"No results found"));
            }
            sender.ItemsSource(suggestions);
        });

        SettingsSearchBox().SuggestionChosen([buildSearchEntries](AutoSuggestBox const& sender, AutoSuggestBoxSuggestionChosenEventArgs const& args)
        {
            auto chosen = winrt::unbox_value_or<winrt::hstring>(args.SelectedItem(), L"");
            if (chosen == g_Loc.Get(L"Search_NoResults", L"No results found"))
            {
                sender.Text(L"");
                return;
            }
            auto entries = buildSearchEntries();
            for (const auto& entry : entries)
            {
                std::wstring label = entry.title + L"  (" + entry.category + L")";
                if (chosen == label)
                {
                    sender.Text(winrt::hstring(entry.title));
                    break;
                }
            }
        });

        SettingsSearchBox().QuerySubmitted([this, buildSearchEntries, toLower, splitQueryTokens, matchesQueryTokens, navigateToEntry](AutoSuggestBox const& sender, AutoSuggestBoxQuerySubmittedEventArgs const& args)
        {
            auto entries = buildSearchEntries();
            std::wstring chosenStr = winrt::unbox_value_or<winrt::hstring>(args.ChosenSuggestion(), L"").c_str();
            if (!chosenStr.empty())
            {
                if (chosenStr == g_Loc.Get(L"Search_NoResults", L"No results found").c_str())
                {
                    return;
                }
                for (const auto& entry : entries)
                {
                    std::wstring label = entry.title + L"  (" + entry.category + L")";
                    if (chosenStr == label)
                    {
                        navigateToEntry(entry);
                        sender.Text(L"");
                        sender.ItemsSource(nullptr);
                        return;
                    }
                }
            }

            std::wstring rawQuery = args.QueryText().c_str();
            std::wstring queryLower = toLower(rawQuery);
            auto tokens = splitQueryTokens(rawQuery);
            if (!tokens.empty())
            {
                std::vector<SettingSearchEntry> matches;
                for (const auto& entry : entries)
                {
                    std::wstring haystack = toLower(entry.title + L" " + entry.category + L" " + entry.keywords);
                    if (matchesQueryTokens(haystack, tokens))
                    {
                        matches.push_back(entry);
                    }
                }

                std::sort(matches.begin(), matches.end(), [&toLower, &queryLower](const SettingSearchEntry& a, const SettingSearchEntry& b)
                {
                    std::wstring aTitle = toLower(a.title);
                    std::wstring bTitle = toLower(b.title);
                    bool aStarts = aTitle.rfind(queryLower, 0) == 0;
                    bool bStarts = bTitle.rfind(queryLower, 0) == 0;
                    if (aStarts != bStarts) return aStarts;
                    if (aTitle != bTitle) return aTitle < bTitle;
                    return toLower(a.category) < toLower(b.category);
                });

                m_lastSearchQuery = rawQuery;
                SearchResultsHeaderTitle().Text(g_Loc.Get(L"SearchResults_Title", L"Search Results"));
                std::wstring subtitleFmt = g_Loc.Get(L"SearchResults_Subtitle", L"Showing results for \"{0}\"").c_str();
                size_t ph = subtitleFmt.find(L"{0}");
                if (ph != std::wstring::npos)
                {
                    subtitleFmt.replace(ph, 3, rawQuery);
                }
                SearchResultsHeaderSubtitle().Text(subtitleFmt);

                auto listChildren = SearchResultsListPanel().Children();
                listChildren.Clear();

                if (matches.empty())
                {
                    SearchResultsEmptyText().Text(g_Loc.Get(L"Search_NoResults", L"No results found"));
                    SearchResultsEmptyText().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
                }
                else
                {
                    SearchResultsEmptyText().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
                    auto cardBg = TryGetThemeBrush(L"CardBackgroundFillColorDefaultBrush");
                    auto cardStroke = TryGetThemeBrush(L"CardStrokeColorDefaultBrush");
                    auto secondaryBrush = TryGetThemeBrush(L"TextFillColorSecondaryBrush");

                    for (const auto& entry : matches)
                    {
                        winrt::Microsoft::UI::Xaml::Controls::Button card;
                        card.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Stretch);
                        card.HorizontalContentAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Stretch);
                        card.Padding(winrt::Microsoft::UI::Xaml::Thickness{ 16, 12, 16, 12 });
                        card.CornerRadius(winrt::Microsoft::UI::Xaml::CornerRadius{ 4 });
                        card.BorderThickness(winrt::Microsoft::UI::Xaml::Thickness{ 1, 1, 1, 1 });
                        if (cardBg) card.Background(cardBg);
                        if (cardStroke) card.BorderBrush(cardStroke);

                        winrt::Microsoft::UI::Xaml::Controls::Grid grid;
                        winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition col0;
                        col0.Width(winrt::Microsoft::UI::Xaml::GridLength{ 1, winrt::Microsoft::UI::Xaml::GridUnitType::Star });
                        winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition col1;
                        col1.Width(winrt::Microsoft::UI::Xaml::GridLength{ 0, winrt::Microsoft::UI::Xaml::GridUnitType::Auto });
                        grid.ColumnDefinitions().Append(col0);
                        grid.ColumnDefinitions().Append(col1);

                        winrt::Microsoft::UI::Xaml::Controls::StackPanel textStack;
                        textStack.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

                        winrt::Microsoft::UI::Xaml::Controls::TextBlock titleText;
                        titleText.Text(entry.title);
                        titleText.FontSize(14);
                        textStack.Children().Append(titleText);

                        winrt::Microsoft::UI::Xaml::Controls::TextBlock catText;
                        catText.Text(entry.category);
                        catText.FontSize(12);
                        if (secondaryBrush) catText.Foreground(secondaryBrush);
                        textStack.Children().Append(catText);

                        winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(textStack, 0);
                        grid.Children().Append(textStack);

                        winrt::Microsoft::UI::Xaml::Controls::FontIcon chevron;
                        chevron.Glyph(L"\uE76C");
                        chevron.FontSize(12);
                        chevron.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
                        if (secondaryBrush) chevron.Foreground(secondaryBrush);
                        winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(chevron, 1);
                        grid.Children().Append(chevron);

                        card.Content(grid);
                        card.Click([navigateToEntry, entry](auto&&, auto&&)
                        {
                            navigateToEntry(entry);
                        });
                        listChildren.Append(card);
                    }
                }

                auto children = SubmenuContainer().Children();
                children.Clear();
                if (m_captureTarget != 0)
                {
                    StopCapture(false);
                }
                m_searchResultsPanel.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
                children.Append(m_searchResultsPanel);
                m_isShowingSearchResults = true;
                SetBackButtonUsable(true);
                sender.ItemsSource(nullptr);
            }
        });

        // Language ComboBox
        LanguageComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = LanguageComboBox().SelectedIndex();
            auto langs = g_Loc.GetAvailableLanguages();
            if (idx >= 0 && idx < (int)langs.size())
            {
                g_Settings.language = langs[idx].code;
                g_Loc.SetLanguage(g_Settings.language);

                UpdateLocalizedStrings();
                PopulateLanguageList();
                PopulateMonitorsInfo(true);
                LoadSettingsToUI();

                g_TrayIcon.OnLanguageChanged();
                g_FlyoutWindow.OnThemeChanged();
                g_FlyoutWindow.RefreshOnDisplayChange();
                ApplyAndSave();
            }
        });

        // Monitors Submenu Navigation Cards & Breadcrumb Back
        MonitorsBrightnessCard().Click([this](auto&&, auto&&)
        {
            OpenMonitorsSubpage(L"Brightness");
        });
        MonitorsShortcutsCard().Click([this](auto&&, auto&&)
        {
            OpenMonitorsSubpage(L"Shortcuts");
        });
        MonitorsOsdCard().Click([this](auto&&, auto&&)
        {
            OpenMonitorsSubpage(L"OSD");
        });
        MonitorsTrayCard().Click([this](auto&&, auto&&)
        {
            OpenMonitorsSubpage(L"Tray");
        });
        MonitorsFlyoutCard().Click([this](auto&&, auto&&)
        {
            OpenMonitorsSubpage(L"Flyout");
        });
        MonitorsScheduleCard().Click([this](auto&&, auto&&)
        {
            OpenMonitorsSubpage(L"Schedule");
        });
        ScheduleTimeSubcard().Click([this](auto&&, auto&&)
        {
            OpenMonitorsSubpage(L"Schedule_Time");
        });
        ScheduleLevelsSubcard().Click([this](auto&&, auto&&)
        {
            m_scheduleLevelsReturnSubpage.clear();
            OpenMonitorsSubpage(L"Schedule_Levels");
        });
        ScheduleEnergySaverLevelsSubcard().Click([this](auto&&, auto&&)
        {
            m_scheduleEnergyLevelsReturnSubpage.clear();
            OpenMonitorsSubpage(L"Schedule_EnergyLevels");
        });
        ScheduleBatterySubcard().Click([this](auto&&, auto&&)
        {
            OpenMonitorsSubpage(L"Schedule_Battery");
        });
        ScheduleEnergySaverSubcard().Click([this](auto&&, auto&&)
        {
            OpenMonitorsSubpage(L"Schedule_EnergySaver");
        });
        ScheduleLocationSubcard().Click([this](auto&&, auto&&)
        {
            m_scheduleLocationReturnSubpage.clear();
            OpenMonitorsSubpage(L"Schedule_Location");
        });
        ScheduleTimeLocationShortcutCard().Click([this](auto&&, auto&&)
        {
            m_scheduleLevelsReturnSubpage = L"Schedule_Time";
            OpenMonitorsSubpage(L"Schedule_Levels");
        });
        ScheduleLevelsLocationShortcutCard().Click([this](auto&&, auto&&)
        {
            m_scheduleLocationReturnSubpage = L"Schedule_Levels";
            OpenMonitorsSubpage(L"Schedule_Location");
        });
        ScheduleEnergyLevelsLocationShortcutCard().Click([this](auto&&, auto&&)
        {
            m_scheduleLocationReturnSubpage = L"Schedule_EnergyLevels";
            OpenMonitorsSubpage(L"Schedule_Location");
        });
        ScheduleBatteryLocationShortcutCard().Click([this](auto&&, auto&&)
        {
            m_scheduleLevelsReturnSubpage = L"Schedule_Battery";
            OpenMonitorsSubpage(L"Schedule_Levels");
        });
        ScheduleBatteryEnergySaverLevelsShortcutCard().Click([this](auto&&, auto&&)
        {
            m_scheduleEnergyLevelsReturnSubpage = L"Schedule_Battery";
            OpenMonitorsSubpage(L"Schedule_EnergyLevels");
        });
        ScheduleEnergySaverLocationShortcutCard().Click([this](auto&&, auto&&)
        {
            m_scheduleLevelsReturnSubpage = L"Schedule_EnergySaver";
            OpenMonitorsSubpage(L"Schedule_Levels");
        });
        ScheduleEnergySaverEnergyLevelsShortcutCard().Click([this](auto&&, auto&&)
        {
            m_scheduleEnergyLevelsReturnSubpage = L"Schedule_EnergySaver";
            OpenMonitorsSubpage(L"Schedule_EnergyLevels");
        });
        NavView().DisplayModeChanged([this](winrt::Microsoft::UI::Xaml::Controls::NavigationView const& sender, auto&&)
        {
            AppTitleBar().IsPaneToggleButtonVisible(
                sender.PaneDisplayMode() != winrt::Microsoft::UI::Xaml::Controls::NavigationViewPaneDisplayMode::Top);
        });
        NavView().RegisterPropertyChangedCallback(
            winrt::Microsoft::UI::Xaml::Controls::NavigationView::IsPaneOpenProperty(),
            [](winrt::Microsoft::UI::Xaml::DependencyObject const& sender, winrt::Microsoft::UI::Xaml::DependencyProperty const&)
            {
                auto navView = sender.try_as<winrt::Microsoft::UI::Xaml::Controls::NavigationView>();
                if (!navView) return;

                auto peer = winrt::Microsoft::UI::Xaml::Automation::Peers::FrameworkElementAutomationPeer::FromElement(navView);
                if (!peer)
                {
                    peer = winrt::Microsoft::UI::Xaml::Automation::Peers::FrameworkElementAutomationPeer::CreatePeerForElement(navView);
                }
                if (!peer) return;

                auto announcement = navView.IsPaneOpen()
                    ? g_Loc.Get(L"Nav_PaneOpened", L"Navigation Pane Opened")
                    : g_Loc.Get(L"Nav_PaneClosed", L"Navigation Pane Closed");
                peer.RaiseNotificationEvent(
                    winrt::Microsoft::UI::Xaml::Automation::Peers::AutomationNotificationKind::ActionCompleted,
                    winrt::Microsoft::UI::Xaml::Automation::Peers::AutomationNotificationProcessing::ImportantMostRecent,
                    announcement,
                    L"NavigationViewPaneIsOpenChangeNotificationId");
            });
        AppTitleBar().PaneToggleRequested([this](auto&&, auto&&)
        {
            NavView().IsPaneOpen(!NavView().IsPaneOpen());
        });
        SettingsSearchCtrlFAccelerator().Invoked([this](auto&&, winrt::Microsoft::UI::Xaml::Input::KeyboardAcceleratorInvokedEventArgs const& args)
        {
            SettingsSearchBox().Focus(winrt::Microsoft::UI::Xaml::FocusState::Programmatic);
            args.Handled(true);
        });
        AppTitleBar().BackRequested([this](auto&&, auto&&)
        {
            if (m_isShowingSearchResults) ExitSearchResults();
            else if (m_currentMonitorsSubpage == L"Schedule_Location" && !m_scheduleLocationReturnSubpage.empty())
            {
                std::wstring backTarget = std::move(m_scheduleLocationReturnSubpage);
                m_scheduleLocationReturnSubpage.clear();
                OpenMonitorsSubpage(backTarget);
            }
            else if (m_currentMonitorsSubpage == L"Schedule_Levels" && !m_scheduleLevelsReturnSubpage.empty())
            {
                std::wstring backTarget = std::move(m_scheduleLevelsReturnSubpage);
                m_scheduleLevelsReturnSubpage.clear();
                OpenMonitorsSubpage(backTarget);
            }
            else if (m_currentMonitorsSubpage == L"Schedule_EnergyLevels" && !m_scheduleEnergyLevelsReturnSubpage.empty())
            {
                std::wstring backTarget = std::move(m_scheduleEnergyLevelsReturnSubpage);
                m_scheduleEnergyLevelsReturnSubpage.clear();
                OpenMonitorsSubpage(backTarget);
            }
            else if (m_currentMonitorsSubpage.rfind(L"Schedule_", 0) == 0) OpenMonitorsSubpage(L"Schedule");
            else if (!m_currentMonitorsSubpage.empty()) OpenMonitorsSubpage(L"");
            else if (!m_currentTimingsSubpage.empty()) OpenTimingsSubpage(L"");
        });
        MonitorsBreadcrumbBar().ItemClicked([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::BreadcrumbBarItemClickedEventArgs const& args)
        {
            if (args.Index() == 0) OpenMonitorsSubpage(L"");
            else if (args.Index() == 1 && m_currentMonitorsSubpage.rfind(L"Schedule_", 0) == 0) OpenMonitorsSubpage(L"Schedule");
        });
        TimingsShortcutsCard().Click([this](auto&&, auto&&)
        {
            OpenTimingsSubpage(L"Shortcuts");
        });
        TimingsFlyoutCard().Click([this](auto&&, auto&&)
        {
            OpenTimingsSubpage(L"Flyout");
        });
        TimingsOsdCard().Click([this](auto&&, auto&&)
        {
            OpenTimingsSubpage(L"OSD");
        });
        TimingsTrayCard().Click([this](auto&&, auto&&)
        {
            OpenTimingsSubpage(L"Tray");
        });
        TimingsBreadcrumbBar().ItemClicked([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::BreadcrumbBarItemClickedEventArgs const& args)
        {
            if (args.Index() == 0) OpenTimingsSubpage(L"");
        });

        // Main Display ComboBox
        MainMonitorComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = MainMonitorComboBox().SelectedIndex();
            if (idx >= 0 && idx < static_cast<int>(m_cachedMonitorIds.size()))
            {
                const std::wstring& selectedId = m_cachedMonitorIds[idx];
                const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
                if (!effMainId.empty() && _wcsicmp(selectedId.c_str(), effMainId.c_str()) == 0)
                {
                    return;
                }

                // Revert selection until user confirms in the flyout
                m_pendingMainMonitorId = selectedId;
                int currentIdx = 0;
                for (int i = 0; i < static_cast<int>(m_cachedMonitorIds.size()); ++i)
                {
                    if (!effMainId.empty() && _wcsicmp(m_cachedMonitorIds[i].c_str(), effMainId.c_str()) == 0)
                    {
                        currentIdx = i;
                        break;
                    }
                }
                m_isUpdatingUI = true;
                MainMonitorComboBox().SelectedIndex(currentIdx);
                m_isUpdatingUI = false;

                MainMonitorConfirmFlyout().ShowAt(MainMonitorComboBox());
            }
        });

        ConfirmMainMonitorButton().Click([this](auto&&, auto&&)
        {
            MainMonitorConfirmFlyout().Hide();
            if (m_pendingMainMonitorId.empty()) return;

            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                g_Settings.mainMonitorId = m_pendingMainMonitorId;
                m_pendingMainMonitorId.clear();

                if (g_Settings.FindMonitorConfig(g_Settings.mainMonitorId))
                {
                    auto& mainCfg = g_Settings.GetOrCreateMonitorConfig(g_Settings.mainMonitorId);
                    mainCfg.enabled = true;
                    mainCfg.controlMode = 0;
                    if (mainCfg.trayPercentageMode == 3)
                    {
                        mainCfg.trayPercentageMode = 0; // Follow Windows
                    }
                }
            }
            g_MonitorManager.UpdateFnSyncListener();
            int newMainB = g_MonitorManager.OnMainMonitorChanged();
            PopulateMonitorsSelectionList();
            LoadMonitorConfigToUI();
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true, false);
            ScheduleManager::Refresh();
            g_TrayIcon.InvalidateIconCache();
            g_TrayIcon.UpdateBrightness(newMainB);
            g_TrayIcon.SyncExtraTrayIcons(true);
            g_FlyoutWindow.RefreshOnDisplayChange();
        });

        // Show Separate Monitors in Multi-Monitor Flyout
        ShowSeparateInMultiFlyoutToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = ShowSeparateInMultiFlyoutToggle().IsOn();
            g_Settings.showSeparateInMultiFlyout = on;
            ShowSeparateInMultiFlyoutStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
            g_FlyoutWindow.RefreshOnDisplayChange();
        });

        // Disable Control for Turned-Off Monitors
        DisableTurnedOffControlToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = DisableTurnedOffControlToggle().IsOn();
            g_Settings.disableTurnedOffControl = on;
            DisableTurnedOffControlStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
            SyncPowerStatePollTimer();
            if (on)
            {
                g_MonitorManager.RefreshExternalPowerStatesAsync();
            }
            g_TrayIcon.UpdateBrightness(g_MonitorManager.GetTargetControlBrightness(L"__SYNC__"));
            g_TrayIcon.SyncExtraTrayIcons(true);
            g_FlyoutWindow.RefreshOnDisplayChange();
        });

        // Config Monitor Selector ComboBox
        ConfigMonitorComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = ConfigMonitorComboBox().SelectedIndex();
            if (idx >= 0 && idx < static_cast<int>(m_cachedMonitorIds.size()))
            {
                SaveCurrentMonitorConfigFromUI();
                m_selectedConfigMonitorId = m_cachedMonitorIds[idx];
                LoadMonitorConfigToUI();
            }
        });

        // Per-Monitor Enabled Toggle
        MonitorEnabledToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty()) return;
            bool enabled = MonitorEnabledToggle().IsOn();
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId).enabled = enabled;
            }
            MonitorEnabledStatusText().Text(enabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
            g_FlyoutWindow.RefreshOnDisplayChange();
        });

        // Per-Monitor Custom Name TextBox
        MonitorCustomNameTextBox().TextChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty()) return;
            std::wstring sanitized = AppSettings::SanitizeMonitorName(MonitorCustomNameTextBox().Text().c_str(), 20);
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId).customName = sanitized;
            }
            ScheduleSave(false, true);
        });

        // Per-Monitor Control Mode ComboBox
        MonitorControlModeComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty()) return;
            int idx = MonitorControlModeComboBox().SelectedIndex();
            const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                auto& cfg = g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId);
                int prevMode = cfg.controlMode;
                cfg.controlMode = (idx == 1) ? 1 : 0;
                if (prevMode != 1 && cfg.controlMode == 1)
                {
                    if (cfg.trayPercentageMode == 3)
                    {
                        cfg.trayPercentageMode = 0; // Follow Windows
                    }
                    for (const auto& kv : g_Settings.monitorConfigs)
                    {
                        if (_wcsicmp(kv.first.c_str(), m_selectedConfigMonitorId.c_str()) == 0) continue;
                        bool otherIsMain = (!effMainId.empty() && _wcsicmp(kv.first.c_str(), effMainId.c_str()) == 0);
                        if (!otherIsMain && !(kv.second.enabled && kv.second.controlMode == 1)) continue;
                        if (kv.second.hotkeyAdjustEnabled)
                        {
                            AppSettings::ClearMatchingHotkey(cfg, kv.second.hotkeyUpKey, kv.second.hotkeyUpMods);
                            AppSettings::ClearMatchingHotkey(cfg, kv.second.hotkeyDownKey, kv.second.hotkeyDownMods);
                        }
                        if (kv.second.hotkeyPresetsEnabled)
                        {
                            AppSettings::ClearMatchingHotkey(cfg, kv.second.hotkeyPreset1Key, kv.second.hotkeyPreset1Mods);
                            AppSettings::ClearMatchingHotkey(cfg, kv.second.hotkeyPreset2Key, kv.second.hotkeyPreset2Mods);
                        }
                        if (kv.second.hotkeyPresetToggleEnabled)
                        {
                            AppSettings::ClearMatchingHotkey(cfg, kv.second.hotkeyPresetToggleKey, kv.second.hotkeyPresetToggleMods);
                        }
                        AppSettings::ClearMatchingTrayWheelKey(cfg, kv.second.trayMainWheelKey, kv.second.trayMainWheelMods);
                    }
                }
            }
            LoadMonitorConfigToUI();
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
            ScheduleManager::Refresh();
            g_TrayIcon.SyncExtraTrayIcons(true);
            g_FlyoutWindow.RefreshOnDisplayChange();
        });

        // Per-Monitor Min/Max Brightness Sliders & NumberBoxes
        auto syncScheduleBounds = [this]() {
            int minB = 0, maxB = 100;
            if (!m_selectedConfigMonitorId.empty()) {
                g_MonitorManager.GetTargetBounds(m_selectedConfigMonitorId, minB, maxB);
            }
            minB = (std::max)(0, minB);
            maxB = (std::min)(100, maxB);
            if (minB > maxB) { minB = 0; maxB = 100; }
            bool prev = m_isUpdatingUI;
            m_isUpdatingUI = true;
            ScheduleDayBrightnessSlider().Minimum(minB);
            ScheduleDayBrightnessSlider().Maximum(maxB);
            ScheduleDayBrightnessNumberBox().Minimum(minB);
            ScheduleDayBrightnessNumberBox().Maximum(maxB);
            ScheduleNightBrightnessSlider().Minimum(minB);
            ScheduleNightBrightnessSlider().Maximum(maxB);
            ScheduleNightBrightnessNumberBox().Minimum(minB);
            ScheduleNightBrightnessNumberBox().Maximum(maxB);
            int curDay = (std::clamp)(static_cast<int>(std::round(ScheduleDayBrightnessSlider().Value())), minB, maxB);
            int curNight = (std::clamp)(static_cast<int>(std::round(ScheduleNightBrightnessSlider().Value())), minB, maxB);
            ScheduleDayBrightnessSlider().Value(curDay);
            ScheduleDayBrightnessNumberBox().Value(curDay);
            ScheduleNightBrightnessSlider().Value(curNight);
            ScheduleNightBrightnessNumberBox().Value(curNight);
            for (auto& slotUI : m_scheduleExtraSlotsUI)
            {
                slotUI.slider.Minimum(minB);
                slotUI.slider.Maximum(maxB);
                slotUI.numberBox.Minimum(minB);
                slotUI.numberBox.Maximum(maxB);
                int curSlot = (std::clamp)(static_cast<int>(std::round(slotUI.slider.Value())), minB, maxB);
                slotUI.slider.Value(curSlot);
                slotUI.numberBox.Value(curSlot);
            }
            ScheduleEnergyDayBrightnessSlider().Minimum(minB);
            ScheduleEnergyDayBrightnessSlider().Maximum(maxB);
            ScheduleEnergyDayBrightnessNumberBox().Minimum(minB);
            ScheduleEnergyDayBrightnessNumberBox().Maximum(maxB);
            ScheduleEnergyNightBrightnessSlider().Minimum(minB);
            ScheduleEnergyNightBrightnessSlider().Maximum(maxB);
            ScheduleEnergyNightBrightnessNumberBox().Minimum(minB);
            ScheduleEnergyNightBrightnessNumberBox().Maximum(maxB);
            int curEDay = (std::clamp)(static_cast<int>(std::round(ScheduleEnergyDayBrightnessSlider().Value())), minB, maxB);
            int curENight = (std::clamp)(static_cast<int>(std::round(ScheduleEnergyNightBrightnessSlider().Value())), minB, maxB);
            ScheduleEnergyDayBrightnessSlider().Value(curEDay);
            ScheduleEnergyDayBrightnessNumberBox().Value(curEDay);
            ScheduleEnergyNightBrightnessSlider().Value(curENight);
            ScheduleEnergyNightBrightnessNumberBox().Value(curENight);
            for (auto& slotUI : m_scheduleEnergyExtraSlotsUI)
            {
                slotUI.slider.Minimum(minB);
                slotUI.slider.Maximum(maxB);
                slotUI.numberBox.Minimum(minB);
                slotUI.numberBox.Maximum(maxB);
                int curSlot = (std::clamp)(static_cast<int>(std::round(slotUI.slider.Value())), minB, maxB);
                slotUI.slider.Value(curSlot);
                slotUI.numberBox.Value(curSlot);
            }
            auto syncBoundedPair = [minB, maxB](
                winrt::Microsoft::UI::Xaml::Controls::Slider const& slider,
                winrt::Microsoft::UI::Xaml::Controls::NumberBox const& numberBox,
                int savedValue)
            {
                slider.Minimum(minB);
                slider.Maximum(maxB);
                numberBox.Minimum(minB);
                numberBox.Maximum(maxB);
                int cur = (std::clamp)(savedValue, minB, maxB);
                slider.Value(cur);
                numberBox.Value(cur);
            };
            syncBoundedPair(ScheduleBatteryBrightnessSlider(), ScheduleBatteryBrightnessNumberBox(), g_Settings.scheduleBatteryBrightness);
            syncBoundedPair(ScheduleBatteryRestoreBrightnessSlider(), ScheduleBatteryRestoreBrightnessNumberBox(), g_Settings.scheduleBatteryRestoreBrightness);
            syncBoundedPair(ScheduleEnergySaverBrightnessSlider(), ScheduleEnergySaverBrightnessNumberBox(), g_Settings.scheduleEnergySaverBrightness);
            syncBoundedPair(ScheduleEnergySaverRestoreBrightnessSlider(), ScheduleEnergySaverRestoreBrightnessNumberBox(), g_Settings.scheduleEnergySaverRestoreBrightness);
            m_isUpdatingUI = prev;
            {
                int dayUi = static_cast<int>(std::round(ScheduleDayBrightnessSlider().Value()));
                int nightUi = static_cast<int>(std::round(ScheduleNightBrightnessSlider().Value()));
                ApplyScheduleBrightnessButton().IsEnabled(dayUi != g_Settings.scheduleDayBrightness || nightUi != g_Settings.scheduleNightBrightness);

                int moreCount = (std::clamp)(g_Settings.scheduleMoreCount, 0, 10);
                bool moreDirty = false;
                for (int i = 0; i < moreCount && i < static_cast<int>(m_scheduleExtraSlotsUI.size()); ++i)
                {
                    if (static_cast<int>(std::round(m_scheduleExtraSlotsUI[i].slider.Value())) != g_Settings.scheduleExtraSlots[i].brightness)
                    {
                        moreDirty = true;
                        break;
                    }
                }
                ApplyScheduleMoreBrightnessButton().IsEnabled(moreDirty);

                int eDayUi = static_cast<int>(std::round(ScheduleEnergyDayBrightnessSlider().Value()));
                int eNightUi = static_cast<int>(std::round(ScheduleEnergyNightBrightnessSlider().Value()));
                ApplyScheduleEnergyBrightnessButton().IsEnabled(eDayUi != g_Settings.scheduleEnergyDayBrightness || eNightUi != g_Settings.scheduleEnergyNightBrightness);

                int eMoreCount = (std::clamp)(g_Settings.scheduleEnergyMoreCount, 0, 10);
                bool eMoreDirty = false;
                for (int i = 0; i < eMoreCount && i < static_cast<int>(m_scheduleEnergyExtraSlotsUI.size()); ++i)
                {
                    if (static_cast<int>(std::round(m_scheduleEnergyExtraSlotsUI[i].slider.Value())) != g_Settings.scheduleEnergyExtraSlots[i].brightness)
                    {
                        eMoreDirty = true;
                        break;
                    }
                }
                ApplyScheduleEnergyMoreBrightnessButton().IsEnabled(eMoreDirty);
            }
            UpdateScheduleTimeline();
        };

        auto updateMonitorLimitsApplyState = [this]() {
            if (m_selectedConfigMonitorId.empty()) return;
            const auto cfg = g_Settings.FindMonitorConfig(m_selectedConfigMonitorId);
            int savedMin = cfg ? cfg->minBrightnessPct : 0;
            int savedMax = cfg ? cfg->maxBrightnessPct : 100;
            int uiMin = (std::clamp)(static_cast<int>(std::round(MonitorMinBrightnessSlider().Value())), 0, 100);
            int uiMax = (std::clamp)(static_cast<int>(std::round(MonitorMaxBrightnessSlider().Value())), 0, 100);
            ApplyMonitorLimitsButton().IsEnabled(uiMin != savedMin || uiMax != savedMax);
        };

        auto previewMinBrightness = [this, updateMonitorLimitsApplyState](int val) {
            val = (std::clamp)(val, 0, 100);
            int curMax = (std::clamp)(static_cast<int>(std::round(MonitorMaxBrightnessSlider().Value())), 0, 100);
            if (curMax < val) curMax = val;
            m_isUpdatingUI = true;
            MonitorMinBrightnessSlider().Value(val);
            MonitorMinBrightnessNumberBox().Value(val);
            MonitorMaxBrightnessSlider().Value(curMax);
            MonitorMaxBrightnessNumberBox().Value(curMax);
            m_isUpdatingUI = false;
            updateMonitorLimitsApplyState();
        };
        auto previewMaxBrightness = [this, updateMonitorLimitsApplyState](int val) {
            val = (std::clamp)(val, 0, 100);
            int curMin = (std::clamp)(static_cast<int>(std::round(MonitorMinBrightnessSlider().Value())), 0, 100);
            if (curMin > val) curMin = val;
            m_isUpdatingUI = true;
            MonitorMinBrightnessSlider().Value(curMin);
            MonitorMinBrightnessNumberBox().Value(curMin);
            MonitorMaxBrightnessSlider().Value(val);
            MonitorMaxBrightnessNumberBox().Value(val);
            m_isUpdatingUI = false;
            updateMonitorLimitsApplyState();
        };

        MonitorMinBrightnessSlider().ValueChanged([this, previewMinBrightness](auto&&, auto&& e)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty()) return;
            previewMinBrightness(static_cast<int>(std::round(e.NewValue())));
        });
        MonitorMinBrightnessNumberBox().ValueChanged([this, previewMinBrightness](auto&&, auto&& e)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty() || std::isnan(e.NewValue())) return;
            previewMinBrightness(static_cast<int>(std::round(e.NewValue())));
        });

        MonitorMaxBrightnessSlider().ValueChanged([this, previewMaxBrightness](auto&&, auto&& e)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty()) return;
            previewMaxBrightness(static_cast<int>(std::round(e.NewValue())));
        });
        MonitorMaxBrightnessNumberBox().ValueChanged([this, previewMaxBrightness](auto&&, auto&& e)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty() || std::isnan(e.NewValue())) return;
            previewMaxBrightness(static_cast<int>(std::round(e.NewValue())));
        });

        ApplyMonitorLimitsButton().Click([this, syncScheduleBounds](auto&&, auto&&)
        {
            if (m_selectedConfigMonitorId.empty()) return;
            int minVal = (std::clamp)(static_cast<int>(std::round(MonitorMinBrightnessSlider().Value())), 0, 100);
            int maxVal = (std::clamp)(static_cast<int>(std::round(MonitorMaxBrightnessSlider().Value())), 0, 100);
            if (maxVal < minVal) maxVal = minVal;
            int controlMode = 0;
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                auto& cfg = g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId);
                cfg.minBrightnessPct = minVal;
                cfg.maxBrightnessPct = maxVal;
                controlMode = cfg.controlMode;
            }
            ApplyMonitorLimitsButton().IsEnabled(false);
            syncScheduleBounds();
            ApplyAndSave();

            const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
            bool isMain = (_wcsicmp(m_selectedConfigMonitorId.c_str(), effMainId.c_str()) == 0);
            if (!isMain && controlMode == 0)
            {
                int syncBase = g_MonitorManager.GetTargetControlBrightness(L"");
                int newEff = g_MonitorManager.GetEffectiveSyncedBrightness(m_selectedConfigMonitorId, syncBase);
                int curB = g_MonitorManager.GetCachedMonitorBrightnessById(m_selectedConfigMonitorId);
                if (curB != newEff)
                {
                    g_MonitorManager.SetMonitorBrightnessTarget(L"", syncBase, true);
                    g_TrayIcon.UpdateBrightnessForTarget(m_selectedConfigMonitorId, newEff);
                    g_FlyoutWindow.SetBrightness(syncBase, false);
                }
            }
            else if (isMain)
            {
                int syncBase = g_MonitorManager.GetTargetControlBrightness(L"");
                int newEff = g_MonitorManager.GetEffectiveSyncedBrightness(m_selectedConfigMonitorId, syncBase);
                int curB = g_MonitorManager.GetCachedMonitorBrightnessById(m_selectedConfigMonitorId);
                if (curB != newEff)
                {
                    g_MonitorManager.SetMonitorBrightnessTarget(L"", syncBase, true);
                    g_TrayIcon.UpdateBrightness(syncBase);
                    g_FlyoutWindow.SetBrightness(syncBase, false);
                }
            }
            else
            {
                int curB = g_MonitorManager.GetCachedMonitorBrightnessById(m_selectedConfigMonitorId);
                if (curB < minVal || curB > maxVal)
                {
                    int clampedB = (std::clamp)(curB, minVal, maxVal);
                    g_MonitorManager.SetMonitorBrightnessTarget(m_selectedConfigMonitorId, clampedB, true);
                    g_TrayIcon.UpdateBrightnessForTarget(m_selectedConfigMonitorId, clampedB);
                    g_FlyoutWindow.SetBrightnessForTarget(m_selectedConfigMonitorId, clampedB, false);
                }
            }
            g_FlyoutWindow.RefreshOnDisplayChange();
        });

        // Per-Monitor Force Low-Level VCP 0x10
        MonitorForceVcp10Toggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty()) return;
            bool on = MonitorForceVcp10Toggle().IsOn();
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId).forceLowLevelVcp10 = on;
            }
            MonitorForceVcp10StatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
            auto weak = get_weak();
            RunMonitorReinitAsync(DispatcherQueue(), m_isAppExitingFlag, [weak]()
            {
                if (auto strong = weak.get(); strong && !strong->m_isClosing && !strong->m_isAppExiting)
                {
                    g_FlyoutWindow.RefreshOnDisplayChange();
                    g_TrayIcon.SyncExtraTrayIcons(true);
                }
            });
        });

        // Per-Monitor Block DDC/CI Communication (keyed by model ID)
        MonitorBlockDdcCiToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty()) return;
            bool on = MonitorBlockDdcCiToggle().IsOn();
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId).blockDdcCi = on;
            }
            MonitorBlockDdcCiStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
            auto weak = get_weak();
            RunMonitorReinitAsync(DispatcherQueue(), m_isAppExitingFlag, [weak]()
            {
                if (auto strong = weak.get(); strong && !strong->m_isClosing && !strong->m_isAppExiting)
                {
                    g_FlyoutWindow.RefreshOnDisplayChange();
                    g_TrayIcon.SyncExtraTrayIcons(true);
                }
            });
        });

        // Per-Monitor Prefer DDC/CI in HDR Mode
        MonitorPreferDdcOverHdrToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty()) return;
            bool on = MonitorPreferDdcOverHdrToggle().IsOn();
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId).preferDdcOverHdr = on;
            }
            MonitorPreferDdcOverHdrStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
            auto weak = get_weak();
            RunMonitorReinitAsync(DispatcherQueue(), m_isAppExitingFlag, [weak]()
            {
                if (auto strong = weak.get(); strong && !strong->m_isClosing && !strong->m_isAppExiting)
                {
                    g_FlyoutWindow.RefreshOnDisplayChange();
                    g_TrayIcon.SyncExtraTrayIcons(true);
                }
            });
        });

        // Per-Monitor Offset Slider, NumberBox & Apply
        auto updateMonitorOffsetApplyState = [this]() {
            if (m_selectedConfigMonitorId.empty()) return;
            const auto cfg = g_Settings.FindMonitorConfig(m_selectedConfigMonitorId);
            int savedOffset = cfg ? cfg->offset : 0;
            int uiOffset = (std::clamp)(static_cast<int>(std::round(MonitorOffsetSlider().Value())), -100, 100);
            ApplyMonitorOffsetButton().IsEnabled(uiOffset != savedOffset);
        };

        MonitorOffsetSlider().ValueChanged([this, updateMonitorOffsetApplyState](auto&&, auto&& e)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty()) return;
            int val = (std::clamp)(static_cast<int>(std::round(e.NewValue())), -100, 100);
            m_isUpdatingUI = true;
            MonitorOffsetNumberBox().Value(val);
            m_isUpdatingUI = false;
            updateMonitorOffsetApplyState();
        });

        MonitorOffsetNumberBox().ValueChanged([this, updateMonitorOffsetApplyState](auto&&, auto&& e)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty() || std::isnan(e.NewValue())) return;
            int val = (std::clamp)(static_cast<int>(std::round(e.NewValue())), -100, 100);
            m_isUpdatingUI = true;
            MonitorOffsetSlider().Value(val);
            m_isUpdatingUI = false;
            updateMonitorOffsetApplyState();
        });

        auto syncSelectedMonitorIfNeeded = [this]()
        {
            const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
            bool isMain = (!effMainId.empty() && _wcsicmp(m_selectedConfigMonitorId.c_str(), effMainId.c_str()) == 0);
            int syncBase = g_MonitorManager.GetTargetControlBrightness(L"");
            int newEff = g_MonitorManager.GetEffectiveSyncedBrightness(m_selectedConfigMonitorId, syncBase);
            int curB = g_MonitorManager.GetCachedMonitorBrightnessById(m_selectedConfigMonitorId);
            if (curB != newEff)
            {
                g_MonitorManager.SetMonitorBrightnessTarget(L"", syncBase, true);
                if (isMain)
                {
                    g_TrayIcon.UpdateBrightness(syncBase);
                }
                else
                {
                    g_TrayIcon.UpdateBrightnessForTarget(m_selectedConfigMonitorId, newEff);
                }
                g_FlyoutWindow.SetBrightness(syncBase, false);
            }
        };

        ApplyMonitorOffsetButton().Click([this, syncSelectedMonitorIfNeeded](auto&&, auto&&)
        {
            if (m_selectedConfigMonitorId.empty()) return;
            int val = (std::clamp)(static_cast<int>(std::round(MonitorOffsetSlider().Value())), -100, 100);
            int controlMode = 0;
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                auto& cfg = g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId);
                cfg.offset = val;
                controlMode = cfg.controlMode;
            }
            ApplyMonitorOffsetButton().IsEnabled(false);
            ApplyAndSave();

            if (controlMode == 0)
            {
                syncSelectedMonitorIfNeeded();
            }
        });

        // Sync Overscroll Max (100%)
        SyncOverscrollMaxToggle().Toggled([this, syncSelectedMonitorIfNeeded](auto&&, auto&&)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty()) return;
            bool on = SyncOverscrollMaxToggle().IsOn();
            int controlMode = 0;
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                auto& cfg = g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId);
                cfg.syncOverscrollMax = on;
                controlMode = cfg.controlMode;
            }
            SyncOverscrollMaxStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
            if (controlMode == 0)
            {
                syncSelectedMonitorIfNeeded();
            }
        });

        // Sync Overscroll Min (0%)
        SyncOverscrollMinToggle().Toggled([this, syncSelectedMonitorIfNeeded](auto&&, auto&&)
        {
            if (m_isUpdatingUI || m_selectedConfigMonitorId.empty()) return;
            bool on = SyncOverscrollMinToggle().IsOn();
            int controlMode = 0;
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                auto& cfg = g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId);
                cfg.syncOverscrollMin = on;
                controlMode = cfg.controlMode;
            }
            SyncOverscrollMinStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
            if (controlMode == 0)
            {
                syncSelectedMonitorIfNeeded();
            }
        });

        // App Theme ComboBox
        AppThemeComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = AppThemeComboBox().SelectedIndex();
            if (idx >= 0 && idx <= 2)
            {
                g_Settings.appTheme = idx;
                ApplyTheme();
                ApplyAndSave();
                g_OverlayWindow.OnThemeChanged();
                g_FlyoutWindow.OnThemeChanged();
                g_TrayIcon.OnThemeChanged();
            }
        });

        // Transparency Effects Toggle
        TransparencyEffectsToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = TransparencyEffectsToggle().IsOn();
            TransparencyEffectsStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.transparencyEnabled = on;
            SetupBackdrop();
            ApplyTheme();
            ApplyAndSave();
            g_OverlayWindow.OnThemeChanged();
            g_FlyoutWindow.OnThemeChanged();
        });

        // Hotkey Adjust (Up/Down) Toggle
        HotkeyAdjustToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = HotkeyAdjustToggle().IsOn();
            g_Settings.hotkeyAdjustEnabled = on;
            HotkeyAdjustStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            KeyUpCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            KeyDownCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            StepCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            HotkeyAdjustShowOsdCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
        });

        // Hotkey Adjust Show OSD Toggle
        HotkeyAdjustShowOsdToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = HotkeyAdjustShowOsdToggle().IsOn();
            g_Settings.hotkeyAdjustShowOsd = on;
            HotkeyAdjustShowOsdStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
        });

        // Key Up button capture
        KeyUpButton().Click([this](auto&&, auto&&)
        {
            StartCapture(1);
        });

        // Key Down button capture
        KeyDownButton().Click([this](auto&&, auto&&)
        {
            StartCapture(2);
        });

        // Hotkey Presets Toggle
        HotkeyPresetsToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = HotkeyPresetsToggle().IsOn();
            g_Settings.hotkeyPresetsEnabled = on;
            HotkeyPresetsStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            Preset1KeyCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            Preset1BrightnessCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            Preset2KeyCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            Preset2BrightnessCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            HotkeyPresetsShowOsdCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
        });

        // Hotkey Presets Show OSD Toggle
        HotkeyPresetsShowOsdToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = HotkeyPresetsShowOsdToggle().IsOn();
            g_Settings.hotkeyPresetsShowOsd = on;
            HotkeyPresetsShowOsdStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
        });

        // Preset 1 button capture
        KeyPreset1Button().Click([this](auto&&, auto&&)
        {
            StartCapture(3);
        });

        // Preset 1 Brightness Slider & NumberBox sync
        Preset1BrightnessSlider().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(std::round(e.NewValue()));
            val = (std::clamp)(val, 0, 100);
            g_Settings.hotkeyPreset1Brightness = val;
            m_isUpdatingUI = true;
            Preset1BrightnessNumberBox().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        Preset1BrightnessNumberBox().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::NumberBoxValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            double v = e.NewValue();
            if (std::isnan(v)) return;
            int val = static_cast<int>(std::round(v));
            val = (std::clamp)(val, 0, 100);
            g_Settings.hotkeyPreset1Brightness = val;
            m_isUpdatingUI = true;
            Preset1BrightnessSlider().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        // Preset 2 button capture
        KeyPreset2Button().Click([this](auto&&, auto&&)
        {
            StartCapture(4);
        });

        // Preset 2 Brightness Slider & NumberBox sync
        Preset2BrightnessSlider().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(std::round(e.NewValue()));
            val = (std::clamp)(val, 0, 100);
            g_Settings.hotkeyPreset2Brightness = val;
            m_isUpdatingUI = true;
            Preset2BrightnessNumberBox().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        Preset2BrightnessNumberBox().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::NumberBoxValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            double v = e.NewValue();
            if (std::isnan(v)) return;
            int val = static_cast<int>(std::round(v));
            val = (std::clamp)(val, 0, 100);
            g_Settings.hotkeyPreset2Brightness = val;
            m_isUpdatingUI = true;
            Preset2BrightnessSlider().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        // Preset Toggle Shortcut Toggle
        HotkeyPresetToggleToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = HotkeyPresetToggleToggle().IsOn();
            g_Settings.hotkeyPresetToggleEnabled = on;
            HotkeyPresetToggleStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            PresetToggleKeyCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            PresetToggle1BrightnessCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            PresetToggle2BrightnessCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            HotkeyPresetToggleShowOsdCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
        });

        // Preset Toggle Shortcut Key Button
        KeyPresetToggleButton().Click([this](auto&&, auto&&)
        {
            StartCapture(5);
        });

        // Preset Toggle 1 Brightness Slider & NumberBox sync
        PresetToggle1BrightnessSlider().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(std::round(e.NewValue()));
            val = (std::clamp)(val, 0, 100);
            g_Settings.hotkeyPresetToggle1Brightness = val;
            m_isUpdatingUI = true;
            PresetToggle1BrightnessNumberBox().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        PresetToggle1BrightnessNumberBox().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::NumberBoxValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            double v = e.NewValue();
            if (std::isnan(v)) return;
            int val = static_cast<int>(std::round(v));
            val = (std::clamp)(val, 0, 100);
            g_Settings.hotkeyPresetToggle1Brightness = val;
            m_isUpdatingUI = true;
            PresetToggle1BrightnessSlider().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        // Preset Toggle 2 Brightness Slider & NumberBox sync
        PresetToggle2BrightnessSlider().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(std::round(e.NewValue()));
            val = (std::clamp)(val, 0, 100);
            g_Settings.hotkeyPresetToggle2Brightness = val;
            m_isUpdatingUI = true;
            PresetToggle2BrightnessNumberBox().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        PresetToggle2BrightnessNumberBox().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::NumberBoxValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            double v = e.NewValue();
            if (std::isnan(v)) return;
            int val = static_cast<int>(std::round(v));
            val = (std::clamp)(val, 0, 100);
            g_Settings.hotkeyPresetToggle2Brightness = val;
            m_isUpdatingUI = true;
            PresetToggle2BrightnessSlider().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        // Preset Toggle Show OSD Toggle
        HotkeyPresetToggleShowOsdToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = HotkeyPresetToggleShowOsdToggle().IsOn();
            g_Settings.hotkeyPresetToggleShowOsd = on;
            HotkeyPresetToggleShowOsdStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
        });

        // Step ComboBox
        StepComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int stepIdx = StepComboBox().SelectedIndex();
            int steps[] = { 1, 2, 5, 10, 15, 20 };
            if (stepIdx >= 0 && stepIdx < 6)
            {
                g_Settings.hotkeyStep = steps[stepIdx];
                ApplyAndSave();
            }
        });

        // Reset Hotkeys Button
        ResetHotkeysButton().Click([this](auto&&, auto&&)
        {
            StopCapture(false);
            const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
            bool isSeparateNonMain = !m_selectedConfigMonitorId.empty() &&
                                     !effMainId.empty() &&
                                     _wcsicmp(m_selectedConfigMonitorId.c_str(), effMainId.c_str()) != 0;
            if (isSeparateNonMain)
            {
                m_curUpKey = 0; m_curUpMods = 0;
                m_curDownKey = 0; m_curDownMods = 0;
                m_curPreset1Key = 0; m_curPreset1Mods = 0;
                m_curPreset2Key = 0; m_curPreset2Mods = 0;
                m_curPresetToggleKey = 0; m_curPresetToggleMods = 0;
            }
            else
            {
                m_curUpKey = 0x7D; m_curUpMods = 0;         // VK_F14
                m_curDownKey = 0x7C; m_curDownMods = 0;     // VK_F13
                m_curPreset1Key = 0x7E; m_curPreset1Mods = 0; // VK_F15
                m_curPreset2Key = 0x7F; m_curPreset2Mods = 0; // VK_F16
                m_curPresetToggleKey = 0x80; m_curPresetToggleMods = 0; // VK_F17
                std::vector<UINT> keysToClear;
                if (g_Settings.hotkeyAdjustEnabled)
                {
                    keysToClear.push_back(m_curUpKey);
                    keysToClear.push_back(m_curDownKey);
                }
                if (g_Settings.hotkeyPresetsEnabled)
                {
                    keysToClear.push_back(m_curPreset1Key);
                    keysToClear.push_back(m_curPreset2Key);
                }
                if (g_Settings.hotkeyPresetToggleEnabled)
                {
                    keysToClear.push_back(m_curPresetToggleKey);
                }
                if (!keysToClear.empty())
                {
                    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                    for (auto& kv : g_Settings.monitorConfigs)
                    {
                        if (_wcsicmp(kv.first.c_str(), m_selectedConfigMonitorId.c_str()) == 0) continue;
                        if (!(kv.second.enabled && kv.second.controlMode == 1)) continue;
                        for (UINT dk : keysToClear)
                        {
                            AppSettings::ClearMatchingHotkey(kv.second, dk, 0);
                        }
                    }
                }
            }
            g_Settings.hotkeyUpKey = m_curUpKey;
            g_Settings.hotkeyUpMods = m_curUpMods;
            g_Settings.hotkeyDownKey = m_curDownKey;
            g_Settings.hotkeyDownMods = m_curDownMods;
            g_Settings.hotkeyPreset1Key = m_curPreset1Key;
            g_Settings.hotkeyPreset1Mods = m_curPreset1Mods;
            g_Settings.hotkeyPreset2Key = m_curPreset2Key;
            g_Settings.hotkeyPreset2Mods = m_curPreset2Mods;
            g_Settings.hotkeyPresetToggleKey = m_curPresetToggleKey;
            g_Settings.hotkeyPresetToggleMods = m_curPresetToggleMods;
            g_Settings.hotkeyPreset1Brightness = 30;
            g_Settings.hotkeyPreset2Brightness = 80;
            g_Settings.hotkeyPresetToggle1Brightness = 30;
            g_Settings.hotkeyPresetToggle2Brightness = 80;
            g_Settings.hotkeyAdjustShowOsd = true;
            g_Settings.hotkeyPresetsShowOsd = true;
            g_Settings.hotkeyPresetToggleShowOsd = true;
            bool prevUpdating = m_isUpdatingUI;
            m_isUpdatingUI = true;
            HotkeyAdjustShowOsdToggle().IsOn(true);
            HotkeyAdjustShowOsdStatusText().Text(g_Loc.Get(L"Common_On", L"On"));
            HotkeyPresetsShowOsdToggle().IsOn(true);
            HotkeyPresetsShowOsdStatusText().Text(g_Loc.Get(L"Common_On", L"On"));
            HotkeyPresetToggleShowOsdToggle().IsOn(true);
            HotkeyPresetToggleShowOsdStatusText().Text(g_Loc.Get(L"Common_On", L"On"));
            Preset1BrightnessSlider().Value(30);
            Preset1BrightnessNumberBox().Value(30);
            Preset2BrightnessSlider().Value(80);
            Preset2BrightnessNumberBox().Value(80);
            PresetToggle1BrightnessSlider().Value(30);
            PresetToggle1BrightnessNumberBox().Value(30);
            PresetToggle2BrightnessSlider().Value(80);
            PresetToggle2BrightnessNumberBox().Value(80);
            KeyUpButton().Content(box_value(HotkeyManager::FormatHotkey(m_curUpMods, m_curUpKey)));
            KeyDownButton().Content(box_value(HotkeyManager::FormatHotkey(m_curDownMods, m_curDownKey)));
            KeyPreset1Button().Content(box_value(HotkeyManager::FormatHotkey(m_curPreset1Mods, m_curPreset1Key)));
            KeyPreset2Button().Content(box_value(HotkeyManager::FormatHotkey(m_curPreset2Mods, m_curPreset2Key)));
            KeyPresetToggleButton().Content(box_value(HotkeyManager::FormatHotkey(m_curPresetToggleMods, m_curPresetToggleKey)));
            m_isUpdatingUI = prevUpdating;
            ApplyAndSave();
        });

        // Delay Toggle
        DisableWmiLimitsToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = DisableWmiLimitsToggle().IsOn();
            DisableWmiLimitsStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.disableWmiDelayLimits = on;
            ApplyAndSave();
        });

        DisableHdrLimitsToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = DisableHdrLimitsToggle().IsOn();
            DisableHdrLimitsStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.disableHdrDelayLimits = on;
            ApplyAndSave();
        });

        DelayEnabledToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = DelayEnabledToggle().IsOn();
            DelayEnabledStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.hotkeyDelayEnabled = on;
            DelayWaitTimeCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
        });

        // Delay Slider <-> NumberBox synchronization
        DelaySlider().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(DelaySlider().Value());
            m_isUpdatingUI = true;
            DelayNumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.hotkeyDelayMs = val;
            ScheduleSave();
        });

        DelayNumberBox().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = DelayNumberBox().Value();
            if (std::isnan(raw)) return;
            int minV = static_cast<int>(DelaySlider().Minimum());
            int maxV = static_cast<int>(DelaySlider().Maximum());
            int val = (std::clamp)(static_cast<int>(std::round(raw)), minV, maxV);
            m_isUpdatingUI = true;
            DelaySlider().Value(val);
            if (std::abs(raw - static_cast<double>(val)) >= 0.001) DelayNumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.hotkeyDelayMs = val;
            ScheduleSave();
        });

        // Repeat Slider <-> NumberBox synchronization
        RepeatSlider().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(RepeatSlider().Value());
            m_isUpdatingUI = true;
            RepeatNumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.hotkeyRepeatIntervalMs = val;
            ScheduleSave();
        });

        RepeatNumberBox().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = RepeatNumberBox().Value();
            if (std::isnan(raw)) return;
            int minV = static_cast<int>(RepeatSlider().Minimum());
            int maxV = static_cast<int>(RepeatSlider().Maximum());
            int val = (std::clamp)(static_cast<int>(std::round(raw)), minV, maxV);
            m_isUpdatingUI = true;
            RepeatSlider().Value(val);
            if (std::abs(raw - static_cast<double>(val)) >= 0.001) RepeatNumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.hotkeyRepeatIntervalMs = val;
            ScheduleSave();
        });

        // Overlay Theme ComboBox
        OverlayThemeComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int oTheme = OverlayThemeComboBox().SelectedIndex();
            if (oTheme >= 0 && oTheme <= 2)
            {
                g_Settings.overlayTheme = oTheme;
                ApplyAndSave();
                g_OverlayWindow.OnThemeChanged();
                g_FlyoutWindow.OnThemeChanged();
                g_TrayIcon.OnThemeChanged();
            }
        });

        // Overlay Timeout Slider <-> NumberBox synchronization
        OverlayTimeoutSlider().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(OverlayTimeoutSlider().Value());
            m_isUpdatingUI = true;
            OverlayTimeoutNumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.overlayTimeoutMs = val;
            ApplyAndSave();
        });

        // Suppress OSD in Do Not Disturb
        OsdDndToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = OsdDndToggle().IsOn();
            OsdDndStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.osdSuppressOnDnd = on;
            ApplyAndSave();
        });

        // Show OSD Animation
        OsdShowAnimToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = OsdShowAnimToggle().IsOn();
            OsdShowAnimStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.osdShowAnimation = on;
            ApplyAndSave();
        });

        // Animate OSD Icon
        OsdIconAnimToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = OsdIconAnimToggle().IsOn();
            OsdIconAnimStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.osdAnimateIcon = on;
            ApplyAndSave();
        });

        // Show Above Windows 11 OSD
        OsdAboveWinOsdToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = OsdAboveWinOsdToggle().IsOn();
            OsdAboveWinOsdStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.osdAboveWindowsOsd = on;
            g_OverlayWindow.RefreshOnDisplayChange();
            ApplyAndSave();
        });

        OverlayTimeoutNumberBox().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = OverlayTimeoutNumberBox().Value();
            if (std::isnan(raw)) return;
            int minV = static_cast<int>(OverlayTimeoutSlider().Minimum());
            int maxV = static_cast<int>(OverlayTimeoutSlider().Maximum());
            int val = (std::clamp)(static_cast<int>(std::round(raw)), minV, maxV);
            m_isUpdatingUI = true;
            OverlayTimeoutSlider().Value(val);
            m_isUpdatingUI = false;
            g_Settings.overlayTimeoutMs = val;
            ApplyAndSave();
        });

        // Overlay Use Windows Accent Color & Dual Colors Toggle
        auto updateOverlayAccentUI = [this](bool useWinAccent)
        {
            auto vis = useWinAccent ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible;
            OverlayAccentColorCard().Visibility(vis);
            OverlayDualColorCard().Visibility(vis);
            OverlayDarkColorCard().Visibility((!useWinAccent && g_Settings.overlayUseDualColors) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            OverlayCustomAccentTitleText().Text(g_Settings.overlayUseDualColors
                ? g_Loc.Get(L"Opt_TrayIconColorLight", L"Light Mode Color")
                : g_Loc.Get(L"Opt_OverlayCustomAccent", L"Custom Accent Color"));
        };

        OverlayUseWindowsAccentToggle().Toggled([this, updateOverlayAccentUI](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool enabled = OverlayUseWindowsAccentToggle().IsOn();
            OverlayUseWindowsAccentStatusText().Text(enabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            g_Settings.overlayUseWindowsAccent = enabled;
            updateOverlayAccentUI(enabled);
            ApplyAndSave();
            g_OverlayWindow.OnThemeChanged();
        });

        OverlayDualColorToggle().Toggled([this, updateOverlayAccentUI](auto&&, auto&&)
        {
            bool on = OverlayDualColorToggle().IsOn();
            OverlayDualColorStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.overlayUseDualColors = on;
            updateOverlayAccentUI(g_Settings.overlayUseWindowsAccent);
            ApplyAndSave();
            g_OverlayWindow.OnThemeChanged();
        });

        // Tray Percentage Icon Mode ComboBox (0 = Follow Windows, 1 = Colored, 2 = Disabled, 3 = Hide)
        TrayPercentageModeComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = TrayPercentageModeComboBox().SelectedIndex();
            const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
            bool isMain = (_wcsicmp(m_selectedConfigMonitorId.c_str(), effMainId.c_str()) == 0);
            if (isMain && idx == 3)
            {
                idx = 0;
                m_isUpdatingUI = true;
                TrayPercentageModeComboBox().SelectedIndex(0);
                m_isUpdatingUI = false;
            }
            if (idx >= 0 && idx <= 4)
            {
                g_Settings.trayPercentageMode = idx;
                TrayIconColorCard().Visibility(idx == 1 ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
                TrayIconDualColorCard().Visibility(idx == 1 ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
                TrayIconDarkColorCard().Visibility((idx == 1 && g_Settings.trayIconUseDualColors) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
                TrayCustomIconCard().Visibility(idx == 4 ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
                TrayIconDualCustomIconCard().Visibility(idx == 4 ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
                TrayCustomIconDarkCard().Visibility((idx == 4 && g_Settings.trayIconUseDualCustomIcons) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
                TrayTypographyPanel().Visibility((idx == 0 || idx == 1) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
                TrayWheelNormalSection().Visibility((!isMain && idx == 3) ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible);
                ApplyAndSave();
                g_TrayIcon.OnThemeChanged();
                g_TrayIcon.UpdateWheelHook();
            }
        });

        // Tray Icon Separate Dark & Light Colors Toggle
        TrayIconDualColorToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = TrayIconDualColorToggle().IsOn();
            TrayIconDualColorStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            TrayIconColorTitleText().Text(on ? g_Loc.Get(L"Opt_TrayIconColorLight", L"Light Mode Color") : g_Loc.Get(L"Opt_TrayIconColor", L"Icon Color"));
            if (m_isUpdatingUI) return;
            g_Settings.trayIconUseDualColors = on;
            TrayIconDarkColorCard().Visibility((g_Settings.trayPercentageMode == 1 && on) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
            g_TrayIcon.OnThemeChanged();
        });

        // Tray Custom Icon Presets & Browse
        PopulateSunPresetComboBox(TrayCustomIconPresetComboBox());
        PopulateSunPresetComboBox(TrayCustomIconDarkPresetComboBox());

        TrayCustomIconPresetComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = TrayCustomIconPresetComboBox().SelectedIndex();
            int presetCount = static_cast<int>(std::size(kSunIconPresets));
            if (idx >= 0 && idx < presetCount)
            {
                g_Settings.trayCustomIcon = kSunIconPresets[idx].spec;
                UpdateCustomIconPreview(TrayCustomIconPreview(), g_Settings.trayCustomIcon);
                ApplyAndSave();
                g_TrayIcon.OnThemeChanged();
            }
            else if (idx == presetCount)
            {
                auto weak = get_weak();
                HWND hwnd = m_hwnd;
                std::wstring chosen = TrayIcon::PickCustomIcon(hwnd, g_Settings.trayCustomIcon);
                auto strong = weak.get();
                if (!strong || strong->m_isClosing || strong->m_isAppExiting) return;
                if (!chosen.empty())
                {
                    g_Settings.trayCustomIcon = chosen;
                    UpdateCustomIconPreview(strong->TrayCustomIconPreview(), g_Settings.trayCustomIcon);
                    strong->ApplyAndSave();
                    g_TrayIcon.OnThemeChanged();
                }
                else
                {
                    strong->m_isUpdatingUI = true;
                    SelectSunPresetInComboBox(strong->TrayCustomIconPresetComboBox(), g_Settings.trayCustomIcon);
                    strong->m_isUpdatingUI = false;
                }
            }
        });

        TrayCustomIconBrowseButton().Click([this](auto&&, auto&&) -> winrt::fire_and_forget
        {
            auto weak = get_weak();
            HWND hwnd = m_hwnd;
            std::wstring initialMonitorId = m_selectedConfigMonitorId;
            auto chosenHstr = co_await TrayIcon::PickCustomIconFileAsync(hwnd, g_Settings.trayCustomIcon);
            auto strong = weak.get();
            if (!strong || strong->m_isClosing || strong->m_isAppExiting) co_return;
            std::wstring chosen = chosenHstr.c_str();
            if (!chosen.empty() && strong->m_hwnd == hwnd && IsWindow(hwnd))
            {
                if (!initialMonitorId.empty() && _wcsicmp(initialMonitorId.c_str(), strong->m_selectedConfigMonitorId.c_str()) != 0)
                {
                    {
                        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                        g_Settings.GetOrCreateMonitorConfig(initialMonitorId).trayCustomIcon = chosen;
                    }
                    g_Settings.Save();
                    g_TrayIcon.OnThemeChanged();
                    co_return;
                }
                g_Settings.trayCustomIcon = chosen;
                strong->m_isUpdatingUI = true;
                SelectSunPresetInComboBox(strong->TrayCustomIconPresetComboBox(), g_Settings.trayCustomIcon);
                strong->m_isUpdatingUI = false;
                UpdateCustomIconPreview(strong->TrayCustomIconPreview(), g_Settings.trayCustomIcon);
                strong->ApplyAndSave();
                g_TrayIcon.OnThemeChanged();
            }
        });

        TrayIconDualCustomIconToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = TrayIconDualCustomIconToggle().IsOn();
            TrayIconDualCustomIconStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            TrayCustomIconTitleText().Text(on ? g_Loc.Get(L"Opt_TrayCustomIconLight", L"Light Mode Icon") : g_Loc.Get(L"Opt_TrayCustomIcon", L"Custom Icon"));
            if (m_isUpdatingUI) return;
            g_Settings.trayIconUseDualCustomIcons = on;
            TrayCustomIconDarkCard().Visibility((g_Settings.trayPercentageMode == 4 && on) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
            g_TrayIcon.OnThemeChanged();
        });

        TrayCustomIconDarkPresetComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = TrayCustomIconDarkPresetComboBox().SelectedIndex();
            int presetCount = static_cast<int>(std::size(kSunIconPresets));
            if (idx >= 0 && idx < presetCount)
            {
                g_Settings.trayCustomIconDark = kSunIconPresets[idx].spec;
                UpdateCustomIconPreview(TrayCustomIconDarkPreview(), g_Settings.trayCustomIconDark);
                ApplyAndSave();
                g_TrayIcon.OnThemeChanged();
            }
            else if (idx == presetCount)
            {
                auto weak = get_weak();
                HWND hwnd = m_hwnd;
                std::wstring chosen = TrayIcon::PickCustomIcon(hwnd, g_Settings.trayCustomIconDark);
                auto strong = weak.get();
                if (!strong || strong->m_isClosing || strong->m_isAppExiting) return;
                if (!chosen.empty())
                {
                    g_Settings.trayCustomIconDark = chosen;
                    UpdateCustomIconPreview(strong->TrayCustomIconDarkPreview(), g_Settings.trayCustomIconDark);
                    strong->ApplyAndSave();
                    g_TrayIcon.OnThemeChanged();
                }
                else
                {
                    strong->m_isUpdatingUI = true;
                    SelectSunPresetInComboBox(strong->TrayCustomIconDarkPresetComboBox(), g_Settings.trayCustomIconDark);
                    strong->m_isUpdatingUI = false;
                }
            }
        });

        TrayCustomIconDarkBrowseButton().Click([this](auto&&, auto&&) -> winrt::fire_and_forget
        {
            auto weak = get_weak();
            HWND hwnd = m_hwnd;
            std::wstring initialMonitorId = m_selectedConfigMonitorId;
            auto chosenHstr = co_await TrayIcon::PickCustomIconFileAsync(hwnd, g_Settings.trayCustomIconDark);
            auto strong = weak.get();
            if (!strong || strong->m_isClosing || strong->m_isAppExiting) co_return;
            std::wstring chosen = chosenHstr.c_str();
            if (!chosen.empty() && strong->m_hwnd == hwnd && IsWindow(hwnd))
            {
                if (!initialMonitorId.empty() && _wcsicmp(initialMonitorId.c_str(), strong->m_selectedConfigMonitorId.c_str()) != 0)
                {
                    {
                        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                        g_Settings.GetOrCreateMonitorConfig(initialMonitorId).trayCustomIconDark = chosen;
                    }
                    g_Settings.Save();
                    g_TrayIcon.OnThemeChanged();
                    co_return;
                }
                g_Settings.trayCustomIconDark = chosen;
                strong->m_isUpdatingUI = true;
                SelectSunPresetInComboBox(strong->TrayCustomIconDarkPresetComboBox(), g_Settings.trayCustomIconDark);
                strong->m_isUpdatingUI = false;
                UpdateCustomIconPreview(strong->TrayCustomIconDarkPreview(), g_Settings.trayCustomIconDark);
                strong->ApplyAndSave();
                g_TrayIcon.OnThemeChanged();
            }
        });

        // Tray Font ComboBox
        TrayFontComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            if (TrayFontComboBox().SelectedItem())
            {
                auto selectedFont = unbox_value<hstring>(TrayFontComboBox().SelectedItem());
                g_Settings.trayFont = selectedFont.c_str();
                ApplyAndSave();
                g_TrayIcon.OnThemeChanged();
            }
        });

        // Tray Font Weight Slider <-> NumberBox synchronization
        TrayFontWeightSlider().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int val = (std::clamp)(static_cast<int>(std::round(TrayFontWeightSlider().Value())), 100, 900);
            m_isUpdatingUI = true;
            TrayFontWeightNumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.trayFontWeight = val;
            ScheduleSave(false, false, false, true, false);
        });

        TrayFontWeightNumberBox().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::NumberBoxValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            double v = e.NewValue();
            if (std::isnan(v)) return;
            int val = (std::clamp)(static_cast<int>(std::round(v)), 100, 900);
            m_isUpdatingUI = true;
            TrayFontWeightSlider().Value(val);
            if (std::abs(v - static_cast<double>(val)) >= 0.001) TrayFontWeightNumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.trayFontWeight = val;
            ScheduleSave(false, false, false, true, false);
        });

        // Tray Font Size Slider <-> NumberBox synchronization
        TrayFontSizeSlider().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(TrayFontSizeSlider().Value());
            m_isUpdatingUI = true;
            TrayFontSizeNumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.trayFontSize = val;
            ScheduleSave(false, false, false, true, false);
        });

        TrayFontSizeNumberBox().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = TrayFontSizeNumberBox().Value();
            if (std::isnan(raw)) return;
            int minV = static_cast<int>(TrayFontSizeSlider().Minimum());
            int maxV = static_cast<int>(TrayFontSizeSlider().Maximum());
            int val = (std::clamp)(static_cast<int>(std::round(raw)), minV, maxV);
            m_isUpdatingUI = true;
            TrayFontSizeSlider().Value(val);
            if (std::abs(raw - static_cast<double>(val)) >= 0.001) TrayFontSizeNumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.trayFontSize = val;
            ScheduleSave(false, false, false, true, false);
        });

        // Tray Font Size 100 Slider <-> NumberBox synchronization
        TrayFontSize100Slider().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(TrayFontSize100Slider().Value());
            m_isUpdatingUI = true;
            TrayFontSize100NumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.trayFontSize100 = val;
            ScheduleSave(false, false, false, true, false);
        });

        TrayFontSize100NumberBox().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = TrayFontSize100NumberBox().Value();
            if (std::isnan(raw)) return;
            int minV = static_cast<int>(TrayFontSize100Slider().Minimum());
            int maxV = static_cast<int>(TrayFontSize100Slider().Maximum());
            int val = (std::clamp)(static_cast<int>(std::round(raw)), minV, maxV);
            m_isUpdatingUI = true;
            TrayFontSize100Slider().Value(val);
            if (std::abs(raw - static_cast<double>(val)) >= 0.001) TrayFontSize100NumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.trayFontSize100 = val;
            ScheduleSave(false, false, false, true, false);
        });

        // Tray Y Offset Slider & TextBox sync
        TrayYOffsetSlider().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            float val = static_cast<float>(std::round(e.NewValue() * 10.0) / 10.0);
            val = (std::clamp)(val, -10.0f, 10.0f);
            g_Settings.trayYOffset = val;
            m_isUpdatingUI = true;
            TrayYOffsetTextBox().Text(AppSettings::FormatYOffset(val, g_Settings.trayYOffsetUseComma));
            m_isUpdatingUI = false;
            ScheduleSave(false, false, false, true, false);
        });

        TrayYOffsetTextBox().TextChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            std::wstring str = TrayYOffsetTextBox().Text().c_str();
            size_t first = str.find_first_not_of(L" \t");
            if (first == std::wstring::npos) return;
            size_t last = str.find_last_not_of(L" \t");
            std::wstring trimmed = str.substr(first, last - first + 1);
            if (trimmed == L"-" || trimmed == L"+" || trimmed.back() == L'.' || trimmed.back() == L',')
            {
                return; // Wait for complete number before updating/rebuilding tray icons
            }
            bool useComma = g_Settings.trayYOffsetUseComma;
            std::wstring normalized = trimmed;
            if (normalized.find(L',') != std::wstring::npos)
            {
                useComma = true;
                for (wchar_t& ch : normalized) { if (ch == L',') ch = L'.'; }
            }
            else if (normalized.find(L'.') != std::wstring::npos)
            {
                useComma = false;
            }
            wchar_t* endPtr = nullptr;
            float rawVal = wcstof(normalized.c_str(), &endPtr);
            if (endPtr == normalized.c_str() || *endPtr != L'\0' || !std::isfinite(rawVal))
            {
                return;
            }
            float val = (std::clamp)(rawVal, -10.0f, 10.0f);
            bool wasClamped = (rawVal < -10.0f || rawVal > 10.0f);
            bool changed = (std::abs(g_Settings.trayYOffset - val) >= 0.001f) || (g_Settings.trayYOffsetUseComma != useComma);
            g_Settings.trayYOffset = val;
            g_Settings.trayYOffsetUseComma = useComma;
            m_isUpdatingUI = true;
            TrayYOffsetSlider().Value(val);
            if (wasClamped)
            {
                std::wstring clampedText = AppSettings::FormatYOffset(val, useComma);
                TrayYOffsetTextBox().Text(clampedText);
                TrayYOffsetTextBox().SelectionStart(static_cast<int32_t>(clampedText.size()));
            }
            m_isUpdatingUI = false;
            if (changed)
            {
                ScheduleSave(false, false, false, true, false);
            }
        });

        // Tray Wheel Toggle
        TrayWheelToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = TrayWheelToggle().IsOn();
            g_Settings.trayWheelEnabled = on;
            TrayWheelStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            TrayWheelStepCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            TrayWheelShowOsdCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
            g_TrayIcon.UpdateWheelHook();
        });

        // Main & Separate Monitor: Scroll on Main Tray Icon with Key
        TrayMainWheelToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = TrayMainWheelToggle().IsOn();
            g_Settings.trayMainWheelEnabled = on;
            TrayMainWheelStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            TrayMainWheelKeyCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            TrayMainWheelStepCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            TrayMainWheelShowOsdCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
            g_TrayIcon.UpdateWheelHook();
        });

        TrayMainWheelKeyButton().Click([this](auto&&, auto&&)
        {
            StartCapture(6);
        });

        TrayMainWheelKeyClearButton().Click([this](auto&&, auto&&)
        {
            g_Settings.trayMainWheelKey = 0;
            g_Settings.trayMainWheelMods = 0;
            TrayMainWheelKeyButton().Content(box_value(HotkeyManager::FormatHotkey(0, 0)));
            ApplyAndSave();
            g_TrayIcon.UpdateWheelHook();
        });

        TrayMainWheelStepComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int stepIdx = TrayMainWheelStepComboBox().SelectedIndex();
            int steps[] = { 1, 2, 5, 10, 15, 20 };
            if (stepIdx >= 0 && stepIdx < 6)
            {
                g_Settings.trayMainWheelStep = steps[stepIdx];
                ApplyAndSave();
                g_TrayIcon.UpdateWheelHook();
            }
        });

        TrayMainWheelShowOsdToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = TrayMainWheelShowOsdToggle().IsOn();
            g_Settings.trayMainWheelShowOsd = on;
            TrayMainWheelShowOsdStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
            g_TrayIcon.UpdateWheelHook();
        });

        // Tray Wheel Brightness Step ComboBox
        TrayWheelStepComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int stepIdx = TrayWheelStepComboBox().SelectedIndex();
            int steps[] = { 1, 2, 5, 10, 15, 20 };
            if (stepIdx >= 0 && stepIdx < 6)
            {
                g_Settings.trayWheelStep = steps[stepIdx];
                ApplyAndSave();
                g_TrayIcon.UpdateWheelHook();
            }
        });

        // Tray Wheel Show OSD Toggle
        TrayWheelShowOsdToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = TrayWheelShowOsdToggle().IsOn();
            g_Settings.trayWheelShowOsd = on;
            TrayWheelShowOsdStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
        });

        // Tray Wheel Delay Toggle
        TrayWheelDelayToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = TrayWheelDelayToggle().IsOn();
            g_Settings.trayWheelDelayEnabled = on;
            TrayWheelDelayStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            TrayWheelWaitTimeCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
        });

        // Tray Wheel Delay Slider & NumberBox sync
        TrayWheelDelaySlider().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(std::round(e.NewValue()));
            val = (std::clamp)(val, 100, 3000);
            g_Settings.trayWheelDelayMs = val;
            m_isUpdatingUI = true;
            TrayWheelDelayNumberBox().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        TrayWheelDelayNumberBox().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::NumberBoxValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            double v = e.NewValue();
            if (std::isnan(v)) return;
            int val = static_cast<int>(std::round(v));
            val = (std::clamp)(val, 100, 3000);
            g_Settings.trayWheelDelayMs = val;
            m_isUpdatingUI = true;
            TrayWheelDelaySlider().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        // Tray Middle-Click Toggle
        TrayMiddleClickToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = TrayMiddleClickToggle().IsOn();
            g_Settings.trayMiddleClickEnabled = on;
            TrayMiddleClickStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            TrayMiddleClickShowOsdCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            TrayMiddleClickCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
        });

        // Tray Middle-Click Show OSD Toggle
        TrayMiddleClickShowOsdToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = TrayMiddleClickShowOsdToggle().IsOn();
            g_Settings.trayMiddleClickShowOsd = on;
            TrayMiddleClickShowOsdStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            ApplyAndSave();
        });

        // Tray Middle-Click Slider & NumberBox sync
        TrayMiddleClickSlider().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::Primitives::RangeBaseValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(std::round(e.NewValue()));
            val = (std::clamp)(val, 0, 100);
            g_Settings.trayMiddleClickBrightness = val;
            m_isUpdatingUI = true;
            TrayMiddleClickNumberBox().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        TrayMiddleClickNumberBox().ValueChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::NumberBoxValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            double v = e.NewValue();
            if (std::isnan(v)) return;
            int val = static_cast<int>(std::round(v));
            val = (std::clamp)(val, 0, 100);
            g_Settings.trayMiddleClickBrightness = val;
            m_isUpdatingUI = true;
            TrayMiddleClickSlider().Value(val);
            m_isUpdatingUI = false;
            ApplyAndSave();
        });

        // Start With Windows Toggle
        StartWithWindowsToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            if (!AppSettings::IsInstalledInProgramFiles())
            {
                m_isUpdatingUI = true;
                bool startWithWin = AppSettings::IsStartWithWindowsEnabled();
                StartWithWindowsToggle().IsOn(startWithWin);
                StartWithWindowsToggle().IsEnabled(false);
                StartWithWindowsStatusText().Text(startWithWin ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
                m_isUpdatingUI = false;
                return;
            }
            bool enabled = StartWithWindowsToggle().IsOn();
            AppSettings::SetStartWithWindows(enabled);
            bool actual = AppSettings::IsStartWithWindowsEnabled();
            if (actual != enabled)
            {
                m_isUpdatingUI = true;
                StartWithWindowsToggle().IsOn(actual);
                m_isUpdatingUI = false;
            }
            StartWithWindowsStatusText().Text(actual ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        });

        // Flyout Use Windows Accent Color Toggle
        auto updateFlyoutAccentUI = [this](bool useWinAccent)
        {
            auto vis = useWinAccent ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible;
            FlyoutAccentColorCard().Visibility(vis);
            FlyoutDualColorCard().Visibility(vis);
            FlyoutDarkColorCard().Visibility((!useWinAccent && g_Settings.flyoutUseDualColors) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            FlyoutCustomAccentTitleText().Text(g_Settings.flyoutUseDualColors
                ? g_Loc.Get(L"Opt_TrayIconColorLight", L"Light Mode Color")
                : g_Loc.Get(L"Opt_FlyoutCustomAccent", L"Custom Accent Color"));
        };

        // Flyout Scroll Enabled Toggle
        FlyoutScrollEnabledToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = FlyoutScrollEnabledToggle().IsOn();
            FlyoutScrollEnabledStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.flyoutScrollEnabled = on;
            FlyoutScrollStepCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
        });

        // Flyout Scroll Brightness Step ComboBox
        FlyoutScrollStepComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int stepIdx = FlyoutScrollStepComboBox().SelectedIndex();
            int steps[] = { 1, 2, 5, 10, 15, 20 };
            if (stepIdx >= 0 && stepIdx < 6)
            {
                g_Settings.flyoutScrollStep = steps[stepIdx];
                ApplyAndSave();
            }
        });

        // Flyout Keyboard Enabled Toggle
        FlyoutKeyboardEnabledToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = FlyoutKeyboardEnabledToggle().IsOn();
            FlyoutKeyboardEnabledStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.flyoutKeyboardEnabled = on;
            ApplyAndSave();
        });

        // Automatic Schedule Toggle
        ScheduleEnabledToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = ScheduleEnabledToggle().IsOn();
            ScheduleEnabledStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.scheduleEnabled = on;
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::Refresh();
        });

        // Schedule Mode ComboBox (Custom Time / Sunrise & Sunset)
        ScheduleModeComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = ScheduleModeComboBox().SelectedIndex();
            g_Settings.scheduleMode = (idx == 1) ? 2 : 1;
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true, true);
            ScheduleManager::Refresh();
        });

        // Schedule Show OSD Toggle
        ScheduleShowOsdToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = ScheduleShowOsdToggle().IsOn();
            ScheduleShowOsdStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.scheduleShowOsd = on;
            UpdateScheduleVisibility();
            ApplyAndSave();
        });

        // Enable More Schedules Toggle
        ScheduleMoreToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = ScheduleMoreToggle().IsOn();
            ScheduleMoreStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.scheduleMoreEnabled = on;
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::Refresh();
        });

        // Gradual Transitions Toggle & Duration
        ScheduleGradualToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = ScheduleGradualToggle().IsOn();
            ScheduleGradualStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.scheduleGradualEnabled = on;
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::Refresh();
        });

        ScheduleGradualDurationComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            static constexpr int kDurations[] = { 1, 5, 10, 15, 30, 45, 60 };
            int idx = ScheduleGradualDurationComboBox().SelectedIndex();
            g_Settings.scheduleGradualDurationMin = (idx >= 0 && idx < 7) ? kDurations[idx] : 15;
            ApplyAndSave();
            ScheduleManager::Refresh();
        });

        // Extra Schedules Count ComboBox (1-10)
        ScheduleMoreCountComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = ScheduleMoreCountComboBox().SelectedIndex();
            g_Settings.scheduleMoreCount = (std::clamp)(idx + 1, 1, 10);
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::Refresh();
        });

        auto getScheduleBounds = [this](int& minB, int& maxB)
        {
            minB = 0;
            maxB = 100;
            if (!m_selectedConfigMonitorId.empty())
            {
                g_MonitorManager.GetTargetBounds(m_selectedConfigMonitorId, minB, maxB);
            }
            minB = (std::max)(0, minB);
            maxB = (std::min)(100, maxB);
            if (minB > maxB) { minB = 0; maxB = 100; }
        };

        auto updateScheduleApplyState = [this, getScheduleBounds]()
        {
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            int dayVal = (std::clamp)(static_cast<int>(std::round(ScheduleDayBrightnessSlider().Value())), minB, maxB);
            int nightVal = (std::clamp)(static_cast<int>(std::round(ScheduleNightBrightnessSlider().Value())), minB, maxB);
            ApplyScheduleBrightnessButton().IsEnabled(
                dayVal != g_Settings.scheduleDayBrightness || nightVal != g_Settings.scheduleNightBrightness);
        };

        // Schedule Timeline Canvas resize & interactive drag
        ScheduleTimelineCanvas().SizeChanged([this](auto&&, auto&&)
        {
            UpdateScheduleTimeline();
        });
        ScheduleTimelineCanvas().PointerMoved([this](auto&&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e)
        {
            if (!m_isDraggingTimeline) return;
            auto pt = e.GetCurrentPoint(ScheduleTimelineCanvas()).Position();
            ApplyTimelineDrag(pt.X, pt.Y, false);
        });
        ScheduleTimelineCanvas().PointerReleased([this](auto&&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e)
        {
            if (!m_isDraggingTimeline) return;
            auto pt = e.GetCurrentPoint(ScheduleTimelineCanvas()).Position();
            ScheduleTimelineCanvas().ReleasePointerCapture(e.Pointer());
            m_isDraggingTimeline = false;
            ApplyTimelineDrag(pt.X, pt.Y, true);
        });
        ScheduleTimelineCanvas().PointerCaptureLost([this](auto&&, auto&&)
        {
            if (!m_isDraggingTimeline) return;
            m_isDraggingTimeline = false;
            LoadSettingsToUI();
            UpdateScheduleTimeline();
        });

        // Schedule Daytime Brightness Slider & NumberBox
        ScheduleDayBrightnessSlider().ValueChanged([this, getScheduleBounds, updateScheduleApplyState](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            int val = (std::clamp)(static_cast<int>(std::round(ScheduleDayBrightnessSlider().Value())), minB, maxB);
            m_isUpdatingUI = true;
            ScheduleDayBrightnessNumberBox().Value(val);
            m_isUpdatingUI = false;
            updateScheduleApplyState();
            UpdateScheduleTimeline();
        });
        ScheduleDayBrightnessNumberBox().ValueChanged([this, getScheduleBounds, updateScheduleApplyState](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = ScheduleDayBrightnessNumberBox().Value();
            if (std::isnan(raw)) return;
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            int val = (std::clamp)(static_cast<int>(std::round(raw)), minB, maxB);
            m_isUpdatingUI = true;
            ScheduleDayBrightnessSlider().Value(val);
            m_isUpdatingUI = false;
            updateScheduleApplyState();
            UpdateScheduleTimeline();
        });

        // Schedule Nighttime Brightness Slider & NumberBox
        ScheduleNightBrightnessSlider().ValueChanged([this, getScheduleBounds, updateScheduleApplyState](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            int val = (std::clamp)(static_cast<int>(std::round(ScheduleNightBrightnessSlider().Value())), minB, maxB);
            m_isUpdatingUI = true;
            ScheduleNightBrightnessNumberBox().Value(val);
            m_isUpdatingUI = false;
            updateScheduleApplyState();
            UpdateScheduleTimeline();
        });
        ScheduleNightBrightnessNumberBox().ValueChanged([this, getScheduleBounds, updateScheduleApplyState](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = ScheduleNightBrightnessNumberBox().Value();
            if (std::isnan(raw)) return;
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            int val = (std::clamp)(static_cast<int>(std::round(raw)), minB, maxB);
            m_isUpdatingUI = true;
            ScheduleNightBrightnessSlider().Value(val);
            m_isUpdatingUI = false;
            updateScheduleApplyState();
            UpdateScheduleTimeline();
        });

        ApplyScheduleBrightnessButton().Click([this, getScheduleBounds](auto&&, auto&&)
        {
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            int dayVal = (std::clamp)(static_cast<int>(std::round(ScheduleDayBrightnessSlider().Value())), minB, maxB);
            int nightVal = (std::clamp)(static_cast<int>(std::round(ScheduleNightBrightnessSlider().Value())), minB, maxB);
            g_Settings.scheduleDayBrightness = dayVal;
            g_Settings.scheduleNightBrightness = nightVal;
            ApplyScheduleBrightnessButton().IsEnabled(false);
            ApplyAndSave();
            ScheduleManager::Refresh();
        });

        auto updateScheduleMoreApplyState = [this, getScheduleBounds]()
        {
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            bool dirty = false;
            int count = (std::clamp)(g_Settings.scheduleMoreCount, 1, 10);
            for (int i = 0; i < count && i < static_cast<int>(m_scheduleExtraSlotsUI.size()); ++i)
            {
                int val = (std::clamp)(static_cast<int>(std::round(m_scheduleExtraSlotsUI[i].slider.Value())), minB, maxB);
                int saved = (std::clamp)(g_Settings.scheduleExtraSlots[i].brightness, minB, maxB);
                if (val != saved)
                {
                    dirty = true;
                    break;
                }
            }
            ApplyScheduleMoreBrightnessButton().IsEnabled(dirty);
        };

        // Build 1..10 Extra Schedule slot cards
        {
            auto appRes = winrt::Microsoft::UI::Xaml::Application::Current().Resources();
            auto cardBg = appRes.Lookup(winrt::box_value(L"CardBackgroundFillColorDefaultBrush")).try_as<winrt::Microsoft::UI::Xaml::Media::Brush>();
            auto cardBorder = appRes.Lookup(winrt::box_value(L"CardStrokeColorDefaultBrush")).try_as<winrt::Microsoft::UI::Xaml::Media::Brush>();
            auto secFg = appRes.Lookup(winrt::box_value(L"TextFillColorSecondaryBrush")).try_as<winrt::Microsoft::UI::Xaml::Media::Brush>();

            m_scheduleExtraSlotsUI.clear();
            ScheduleMoreSlotsPanel().Children().Clear();

            for (int i = 0; i < 10; ++i)
            {
                winrt::Microsoft::UI::Xaml::Controls::StackPanel slotContainer;
                slotContainer.Spacing(0);
                slotContainer.Visibility(i == 0 ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);

                auto makeCard = [&](const wchar_t* glyphHex, const std::wstring& title, const std::wstring& desc,
                                    winrt::Microsoft::UI::Xaml::FrameworkElement const& rightControl,
                                    winrt::Microsoft::UI::Xaml::Controls::TextBlock& outTitle,
                                    winrt::Microsoft::UI::Xaml::Controls::TextBlock& outDesc) -> winrt::Microsoft::UI::Xaml::Controls::Border
                {
                    winrt::Microsoft::UI::Xaml::Controls::Border card;
                    if (cardBg) card.Background(cardBg);
                    if (cardBorder) card.BorderBrush(cardBorder);
                    card.BorderThickness({ 1, 1, 1, 1 });
                    card.CornerRadius({ 4, 4, 4, 4 });
                    card.Padding({ 16, 12, 16, 12 });
                    card.Margin({ 0, 0, 0, 4 });

                    winrt::Microsoft::UI::Xaml::Controls::Grid rowGrid;
                    winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition c0, c1, c2;
                    c0.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::Auto());
                    c1.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::FromValueAndType(1, winrt::Microsoft::UI::Xaml::GridUnitType::Star));
                    c2.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::Auto());
                    rowGrid.ColumnDefinitions().Append(c0);
                    rowGrid.ColumnDefinitions().Append(c1);
                    rowGrid.ColumnDefinitions().Append(c2);

                    winrt::Microsoft::UI::Xaml::Controls::FontIcon icon;
                    icon.Glyph(glyphHex);
                    icon.FontSize(16);
                    icon.Width(20);
                    icon.Height(20);
                    icon.Margin({ 0, 0, 16, 0 });
                    icon.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
                    if (secFg) icon.Foreground(secFg);
                    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(icon, 0);

                    winrt::Microsoft::UI::Xaml::Controls::StackPanel textStack;
                    textStack.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
                    textStack.Margin({ 0, 0, 16, 0 });

                    outTitle = winrt::Microsoft::UI::Xaml::Controls::TextBlock();
                    outTitle.Text(title);
                    outTitle.FontSize(14);

                    outDesc = winrt::Microsoft::UI::Xaml::Controls::TextBlock();
                    outDesc.Text(desc);
                    outDesc.FontSize(12);
                    outDesc.TextWrapping(winrt::Microsoft::UI::Xaml::TextWrapping::Wrap);
                    if (secFg) outDesc.Foreground(secFg);

                    textStack.Children().Append(outTitle);
                    textStack.Children().Append(outDesc);
                    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(textStack, 1);

                    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(rightControl, 2);

                    rowGrid.Children().Append(icon);
                    rowGrid.Children().Append(textStack);
                    rowGrid.Children().Append(rightControl);
                    card.Child(rowGrid);
                    return card;
                };

                winrt::Microsoft::UI::Xaml::Controls::TimePicker tp;
                tp.ClockIdentifier(L"24HourClock");
                tp.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

                winrt::Microsoft::UI::Xaml::Controls::Slider sl;
                sl.Width(120);
                sl.Minimum(0);
                sl.Maximum(100);
                sl.StepFrequency(1);
                sl.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

                winrt::Microsoft::UI::Xaml::Controls::NumberBox nb;
                nb.Width(90);
                nb.Minimum(0);
                nb.Maximum(100);
                nb.SpinButtonPlacementMode(winrt::Microsoft::UI::Xaml::Controls::NumberBoxSpinButtonPlacementMode::Hidden);
                nb.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

                winrt::Microsoft::UI::Xaml::Controls::StackPanel brightCtrlStack;
                brightCtrlStack.Orientation(winrt::Microsoft::UI::Xaml::Controls::Orientation::Horizontal);
                brightCtrlStack.Spacing(10);
                brightCtrlStack.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
                brightCtrlStack.Children().Append(sl);
                brightCtrlStack.Children().Append(nb);

                int slotNum = i + 1;
                std::wstring tTitle = FormatIntPlaceholder(g_Loc.Get(L"Opt_ScheduleExtraTime", L"Schedule #%d Start Time"), slotNum);
                std::wstring tDesc = FormatIntPlaceholder(g_Loc.Get(L"Desc_ScheduleExtraTime", L"Time of day when Schedule #%d brightness is applied"), slotNum);
                std::wstring bTitle = FormatIntPlaceholder(g_Loc.Get(L"Opt_ScheduleExtraBrightness", L"Schedule #%d Brightness (%)"), slotNum);
                std::wstring bDesc = FormatIntPlaceholder(g_Loc.Get(L"Desc_ScheduleExtraBrightness", L"Target brightness for Schedule #%d"), slotNum);

                winrt::Microsoft::UI::Xaml::Controls::TextBlock timeTitleTxt, timeDescTxt, brightTitleTxt, brightDescTxt;
                auto timeCard = makeCard(L"\xE823", tTitle, tDesc, tp, timeTitleTxt, timeDescTxt);
                auto brightCard = makeCard(L"\xE706", bTitle, bDesc, brightCtrlStack, brightTitleTxt, brightDescTxt);

                slotContainer.Children().Append(timeCard);
                slotContainer.Children().Append(brightCard);
                ScheduleMoreSlotsPanel().Children().Append(slotContainer);

                tp.TimeChanged([this, i](auto&&, winrt::Microsoft::UI::Xaml::Controls::TimePickerValueChangedEventArgs const& e)
                {
                    if (m_isUpdatingUI) return;
                    auto totalMins = std::chrono::duration_cast<std::chrono::minutes>(e.NewTime()).count();
                    if (totalMins < 0) return;
                    g_Settings.scheduleExtraSlots[i].hour = static_cast<int>((totalMins / 60) % 24);
                    g_Settings.scheduleExtraSlots[i].minute = static_cast<int>(totalMins % 60);
                    ApplyAndSave();
                    ScheduleManager::Refresh();
                    UpdateScheduleTimeline();
                });

                sl.ValueChanged([this, sl, nb, getScheduleBounds, updateScheduleMoreApplyState](auto&&, auto&&)
                {
                    if (m_isUpdatingUI) return;
                    int minB = 0, maxB = 100;
                    getScheduleBounds(minB, maxB);
                    int val = (std::clamp)(static_cast<int>(std::round(sl.Value())), minB, maxB);
                    m_isUpdatingUI = true;
                    nb.Value(val);
                    m_isUpdatingUI = false;
                    updateScheduleMoreApplyState();
                    UpdateScheduleTimeline();
                });

                nb.ValueChanged([this, sl, nb, getScheduleBounds, updateScheduleMoreApplyState](auto&&, auto&&)
                {
                    if (m_isUpdatingUI) return;
                    double raw = nb.Value();
                    if (std::isnan(raw)) return;
                    int minB = 0, maxB = 100;
                    getScheduleBounds(minB, maxB);
                    int val = (std::clamp)(static_cast<int>(std::round(raw)), minB, maxB);
                    m_isUpdatingUI = true;
                    sl.Value(val);
                    m_isUpdatingUI = false;
                    updateScheduleMoreApplyState();
                    UpdateScheduleTimeline();
                });

                m_scheduleExtraSlotsUI.push_back({ slotContainer, timeTitleTxt, timeDescTxt, brightTitleTxt, brightDescTxt, tp, sl, nb });
            }
        }

        ApplyScheduleMoreBrightnessButton().Click([this, getScheduleBounds](auto&&, auto&&)
        {
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            for (int i = 0; i < static_cast<int>(m_scheduleExtraSlotsUI.size()) && i < 10; ++i)
            {
                int val = (std::clamp)(static_cast<int>(std::round(m_scheduleExtraSlotsUI[i].slider.Value())), minB, maxB);
                g_Settings.scheduleExtraSlots[i].brightness = val;
            }
            ApplyScheduleMoreBrightnessButton().IsEnabled(false);
            ApplyAndSave();
            ScheduleManager::Refresh();
        });

        // --- Schedule Mode & Levels on Energy Saver ---
        ScheduleEnergyModeComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = ScheduleEnergyModeComboBox().SelectedIndex();
            g_Settings.scheduleEnergyMode = (idx == 1) ? 2 : 1;
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
        });

        ScheduleEnergyMoreToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = ScheduleEnergyMoreToggle().IsOn();
            ScheduleEnergyMoreStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.scheduleEnergyMoreEnabled = on;
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
        });

        ScheduleUseEnergyLevelsToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = ScheduleUseEnergyLevelsToggle().IsOn();
            ScheduleUseEnergyLevelsStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.scheduleUseEnergyLevelsOnPowerRules = on;
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
            ScheduleManager::Refresh();
        });

        ScheduleEnergyMoreCountComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = ScheduleEnergyMoreCountComboBox().SelectedIndex();
            g_Settings.scheduleEnergyMoreCount = (std::clamp)(idx + 1, 1, 10);
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
        });

        auto updateScheduleEnergyApplyState = [this, getScheduleBounds]()
        {
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            int dayVal = (std::clamp)(static_cast<int>(std::round(ScheduleEnergyDayBrightnessSlider().Value())), minB, maxB);
            int nightVal = (std::clamp)(static_cast<int>(std::round(ScheduleEnergyNightBrightnessSlider().Value())), minB, maxB);
            ApplyScheduleEnergyBrightnessButton().IsEnabled(
                dayVal != g_Settings.scheduleEnergyDayBrightness || nightVal != g_Settings.scheduleEnergyNightBrightness);
        };

        ScheduleEnergyTimelineCanvas().SizeChanged([this](auto&&, auto&&)
        {
            RenderScheduleTimeline(true);
        });
        ScheduleEnergyTimelineCanvas().PointerMoved([this](auto&&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e)
        {
            if (!m_isDraggingTimeline || !m_draggingTimelineIsEnergy) return;
            auto pt = e.GetCurrentPoint(ScheduleEnergyTimelineCanvas()).Position();
            ApplyTimelineDrag(pt.X, pt.Y, false);
        });
        ScheduleEnergyTimelineCanvas().PointerReleased([this](auto&&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e)
        {
            if (!m_isDraggingTimeline || !m_draggingTimelineIsEnergy) return;
            auto pt = e.GetCurrentPoint(ScheduleEnergyTimelineCanvas()).Position();
            ScheduleEnergyTimelineCanvas().ReleasePointerCapture(e.Pointer());
            m_isDraggingTimeline = false;
            ApplyTimelineDrag(pt.X, pt.Y, true);
        });
        ScheduleEnergyTimelineCanvas().PointerCaptureLost([this](auto&&, auto&&)
        {
            if (!m_isDraggingTimeline || !m_draggingTimelineIsEnergy) return;
            m_isDraggingTimeline = false;
            LoadSettingsToUI();
            RenderScheduleTimeline(true);
        });

        ScheduleEnergyDayBrightnessSlider().ValueChanged([this, getScheduleBounds, updateScheduleEnergyApplyState](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            int val = (std::clamp)(static_cast<int>(std::round(ScheduleEnergyDayBrightnessSlider().Value())), minB, maxB);
            m_isUpdatingUI = true;
            ScheduleEnergyDayBrightnessNumberBox().Value(val);
            m_isUpdatingUI = false;
            updateScheduleEnergyApplyState();
            RenderScheduleTimeline(true);
        });
        ScheduleEnergyDayBrightnessNumberBox().ValueChanged([this, getScheduleBounds, updateScheduleEnergyApplyState](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = ScheduleEnergyDayBrightnessNumberBox().Value();
            if (std::isnan(raw)) return;
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            int val = (std::clamp)(static_cast<int>(std::round(raw)), minB, maxB);
            m_isUpdatingUI = true;
            ScheduleEnergyDayBrightnessSlider().Value(val);
            m_isUpdatingUI = false;
            updateScheduleEnergyApplyState();
            RenderScheduleTimeline(true);
        });

        ScheduleEnergyNightBrightnessSlider().ValueChanged([this, getScheduleBounds, updateScheduleEnergyApplyState](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            int val = (std::clamp)(static_cast<int>(std::round(ScheduleEnergyNightBrightnessSlider().Value())), minB, maxB);
            m_isUpdatingUI = true;
            ScheduleEnergyNightBrightnessNumberBox().Value(val);
            m_isUpdatingUI = false;
            updateScheduleEnergyApplyState();
            RenderScheduleTimeline(true);
        });
        ScheduleEnergyNightBrightnessNumberBox().ValueChanged([this, getScheduleBounds, updateScheduleEnergyApplyState](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = ScheduleEnergyNightBrightnessNumberBox().Value();
            if (std::isnan(raw)) return;
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            int val = (std::clamp)(static_cast<int>(std::round(raw)), minB, maxB);
            m_isUpdatingUI = true;
            ScheduleEnergyNightBrightnessSlider().Value(val);
            m_isUpdatingUI = false;
            updateScheduleEnergyApplyState();
            RenderScheduleTimeline(true);
        });

        ApplyScheduleEnergyBrightnessButton().Click([this, getScheduleBounds](auto&&, auto&&)
        {
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            g_Settings.scheduleEnergyDayBrightness = (std::clamp)(static_cast<int>(std::round(ScheduleEnergyDayBrightnessSlider().Value())), minB, maxB);
            g_Settings.scheduleEnergyNightBrightness = (std::clamp)(static_cast<int>(std::round(ScheduleEnergyNightBrightnessSlider().Value())), minB, maxB);
            ApplyScheduleEnergyBrightnessButton().IsEnabled(false);
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
        });

        ScheduleEnergyDayTimePicker().TimeChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::TimePickerValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            auto totalMins = std::chrono::duration_cast<std::chrono::minutes>(e.NewTime()).count();
            if (totalMins < 0) return;
            g_Settings.scheduleEnergyDayHour = static_cast<int>((totalMins / 60) % 24);
            g_Settings.scheduleEnergyDayMinute = static_cast<int>(totalMins % 60);
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
            RenderScheduleTimeline(true);
        });
        ScheduleEnergyNightTimePicker().TimeChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::TimePickerValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            auto totalMins = std::chrono::duration_cast<std::chrono::minutes>(e.NewTime()).count();
            if (totalMins < 0) return;
            g_Settings.scheduleEnergyNightHour = static_cast<int>((totalMins / 60) % 24);
            g_Settings.scheduleEnergyNightMinute = static_cast<int>(totalMins % 60);
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
            RenderScheduleTimeline(true);
        });

        auto updateScheduleEnergyMoreApplyState = [this, getScheduleBounds]()
        {
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            bool dirty = false;
            int count = (std::clamp)(g_Settings.scheduleEnergyMoreCount, 1, 10);
            for (int i = 0; i < count && i < static_cast<int>(m_scheduleEnergyExtraSlotsUI.size()); ++i)
            {
                int val = (std::clamp)(static_cast<int>(std::round(m_scheduleEnergyExtraSlotsUI[i].slider.Value())), minB, maxB);
                int saved = (std::clamp)(g_Settings.scheduleEnergyExtraSlots[i].brightness, minB, maxB);
                if (val != saved)
                {
                    dirty = true;
                    break;
                }
            }
            ApplyScheduleEnergyMoreBrightnessButton().IsEnabled(dirty);
        };

        {
            auto appRes = winrt::Microsoft::UI::Xaml::Application::Current().Resources();
            auto cardBg = appRes.Lookup(winrt::box_value(L"CardBackgroundFillColorDefaultBrush")).try_as<winrt::Microsoft::UI::Xaml::Media::Brush>();
            auto cardBorder = appRes.Lookup(winrt::box_value(L"CardStrokeColorDefaultBrush")).try_as<winrt::Microsoft::UI::Xaml::Media::Brush>();
            auto secFg = appRes.Lookup(winrt::box_value(L"TextFillColorSecondaryBrush")).try_as<winrt::Microsoft::UI::Xaml::Media::Brush>();

            m_scheduleEnergyExtraSlotsUI.clear();
            ScheduleEnergyMoreSlotsPanel().Children().Clear();

            for (int i = 0; i < 10; ++i)
            {
                winrt::Microsoft::UI::Xaml::Controls::StackPanel slotContainer;
                slotContainer.Spacing(0);
                slotContainer.Visibility(i == 0 ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);

                auto makeCard = [&](const wchar_t* glyphHex, const std::wstring& title, const std::wstring& desc,
                                    winrt::Microsoft::UI::Xaml::FrameworkElement const& rightControl,
                                    winrt::Microsoft::UI::Xaml::Controls::TextBlock& outTitle,
                                    winrt::Microsoft::UI::Xaml::Controls::TextBlock& outDesc) -> winrt::Microsoft::UI::Xaml::Controls::Border
                {
                    winrt::Microsoft::UI::Xaml::Controls::Border card;
                    if (cardBg) card.Background(cardBg);
                    if (cardBorder) card.BorderBrush(cardBorder);
                    card.BorderThickness({ 1, 1, 1, 1 });
                    card.CornerRadius({ 4, 4, 4, 4 });
                    card.Padding({ 16, 12, 16, 12 });
                    card.Margin({ 0, 0, 0, 4 });

                    winrt::Microsoft::UI::Xaml::Controls::Grid rowGrid;
                    winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition c0, c1, c2;
                    c0.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::Auto());
                    c1.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::FromValueAndType(1, winrt::Microsoft::UI::Xaml::GridUnitType::Star));
                    c2.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::Auto());
                    rowGrid.ColumnDefinitions().Append(c0);
                    rowGrid.ColumnDefinitions().Append(c1);
                    rowGrid.ColumnDefinitions().Append(c2);

                    winrt::Microsoft::UI::Xaml::Controls::FontIcon icon;
                    icon.Glyph(glyphHex);
                    icon.FontSize(16);
                    icon.Width(20);
                    icon.Height(20);
                    icon.Margin({ 0, 0, 16, 0 });
                    icon.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
                    if (secFg) icon.Foreground(secFg);
                    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(icon, 0);

                    winrt::Microsoft::UI::Xaml::Controls::StackPanel textStack;
                    textStack.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
                    textStack.Margin({ 0, 0, 16, 0 });

                    outTitle = winrt::Microsoft::UI::Xaml::Controls::TextBlock();
                    outTitle.Text(title);
                    outTitle.FontSize(14);

                    outDesc = winrt::Microsoft::UI::Xaml::Controls::TextBlock();
                    outDesc.Text(desc);
                    outDesc.FontSize(12);
                    outDesc.TextWrapping(winrt::Microsoft::UI::Xaml::TextWrapping::Wrap);
                    if (secFg) outDesc.Foreground(secFg);

                    textStack.Children().Append(outTitle);
                    textStack.Children().Append(outDesc);
                    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(textStack, 1);
                    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(rightControl, 2);

                    rowGrid.Children().Append(icon);
                    rowGrid.Children().Append(textStack);
                    rowGrid.Children().Append(rightControl);
                    card.Child(rowGrid);
                    return card;
                };

                winrt::Microsoft::UI::Xaml::Controls::TimePicker tp;
                tp.ClockIdentifier(L"24HourClock");
                tp.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

                winrt::Microsoft::UI::Xaml::Controls::Slider sl;
                sl.Width(120);
                sl.Minimum(0);
                sl.Maximum(100);
                sl.StepFrequency(1);
                sl.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

                winrt::Microsoft::UI::Xaml::Controls::NumberBox nb;
                nb.Width(90);
                nb.Minimum(0);
                nb.Maximum(100);
                nb.SpinButtonPlacementMode(winrt::Microsoft::UI::Xaml::Controls::NumberBoxSpinButtonPlacementMode::Hidden);
                nb.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

                winrt::Microsoft::UI::Xaml::Controls::StackPanel brightCtrlStack;
                brightCtrlStack.Orientation(winrt::Microsoft::UI::Xaml::Controls::Orientation::Horizontal);
                brightCtrlStack.Spacing(10);
                brightCtrlStack.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
                brightCtrlStack.Children().Append(sl);
                brightCtrlStack.Children().Append(nb);

                int slotNum = i + 1;
                std::wstring tTitle = FormatIntPlaceholder(g_Loc.Get(L"Opt_ScheduleExtraTime", L"Schedule #%d Start Time"), slotNum);
                std::wstring tDesc = FormatIntPlaceholder(g_Loc.Get(L"Desc_ScheduleExtraTime", L"Time of day when Schedule #%d brightness is applied"), slotNum);
                std::wstring bTitle = FormatIntPlaceholder(g_Loc.Get(L"Opt_ScheduleExtraBrightness", L"Schedule #%d Brightness (%)"), slotNum);
                std::wstring bDesc = FormatIntPlaceholder(g_Loc.Get(L"Desc_ScheduleExtraBrightness", L"Target brightness for Schedule #%d"), slotNum);

                winrt::Microsoft::UI::Xaml::Controls::TextBlock timeTitleTxt, timeDescTxt, brightTitleTxt, brightDescTxt;
                auto timeCard = makeCard(L"\xE823", tTitle, tDesc, tp, timeTitleTxt, timeDescTxt);
                auto brightCard = makeCard(L"\xE706", bTitle, bDesc, brightCtrlStack, brightTitleTxt, brightDescTxt);

                slotContainer.Children().Append(timeCard);
                slotContainer.Children().Append(brightCard);
                ScheduleEnergyMoreSlotsPanel().Children().Append(slotContainer);

                tp.TimeChanged([this, i](auto&&, winrt::Microsoft::UI::Xaml::Controls::TimePickerValueChangedEventArgs const& e)
                {
                    if (m_isUpdatingUI) return;
                    auto totalMins = std::chrono::duration_cast<std::chrono::minutes>(e.NewTime()).count();
                    if (totalMins < 0) return;
                    g_Settings.scheduleEnergyExtraSlots[i].hour = static_cast<int>((totalMins / 60) % 24);
                    g_Settings.scheduleEnergyExtraSlots[i].minute = static_cast<int>(totalMins % 60);
                    ApplyAndSave();
                    ScheduleManager::CheckPowerRules(true);
                    RenderScheduleTimeline(true);
                });

                sl.ValueChanged([this, sl, nb, getScheduleBounds, updateScheduleEnergyMoreApplyState](auto&&, auto&&)
                {
                    if (m_isUpdatingUI) return;
                    int minB = 0, maxB = 100;
                    getScheduleBounds(minB, maxB);
                    int val = (std::clamp)(static_cast<int>(std::round(sl.Value())), minB, maxB);
                    m_isUpdatingUI = true;
                    nb.Value(val);
                    m_isUpdatingUI = false;
                    updateScheduleEnergyMoreApplyState();
                    RenderScheduleTimeline(true);
                });

                nb.ValueChanged([this, sl, nb, getScheduleBounds, updateScheduleEnergyMoreApplyState](auto&&, auto&&)
                {
                    if (m_isUpdatingUI) return;
                    double raw = nb.Value();
                    if (std::isnan(raw)) return;
                    int minB = 0, maxB = 100;
                    getScheduleBounds(minB, maxB);
                    int val = (std::clamp)(static_cast<int>(std::round(raw)), minB, maxB);
                    m_isUpdatingUI = true;
                    sl.Value(val);
                    m_isUpdatingUI = false;
                    updateScheduleEnergyMoreApplyState();
                    RenderScheduleTimeline(true);
                });

                m_scheduleEnergyExtraSlotsUI.push_back({ slotContainer, timeTitleTxt, timeDescTxt, brightTitleTxt, brightDescTxt, tp, sl, nb });
            }
        }

        ApplyScheduleEnergyMoreBrightnessButton().Click([this, getScheduleBounds](auto&&, auto&&)
        {
            int minB = 0, maxB = 100;
            getScheduleBounds(minB, maxB);
            for (int i = 0; i < static_cast<int>(m_scheduleEnergyExtraSlotsUI.size()) && i < 10; ++i)
            {
                int val = (std::clamp)(static_cast<int>(std::round(m_scheduleEnergyExtraSlotsUI[i].slider.Value())), minB, maxB);
                g_Settings.scheduleEnergyExtraSlots[i].brightness = val;
            }
            ApplyScheduleEnergyMoreBrightnessButton().IsEnabled(false);
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
        });

        auto bindPowerRuleSliderPair = [this, getScheduleBounds](
            winrt::Microsoft::UI::Xaml::Controls::Slider const& slider,
            winrt::Microsoft::UI::Xaml::Controls::NumberBox const& numberBox,
            int* targetField)
        {
            slider.ValueChanged([this, getScheduleBounds, slider, numberBox, targetField](auto&&, auto&&)
            {
                if (m_isUpdatingUI) return;
                int minB = 0, maxB = 100;
                getScheduleBounds(minB, maxB);
                int val = (std::clamp)(static_cast<int>(std::round(slider.Value())), minB, maxB);
                *targetField = val;
                m_isUpdatingUI = true;
                numberBox.Value(val);
                m_isUpdatingUI = false;
                ScheduleSave(false, false, true);
            });
            numberBox.ValueChanged([this, getScheduleBounds, slider, numberBox, targetField](auto&&, auto&&)
            {
                if (m_isUpdatingUI) return;
                double raw = numberBox.Value();
                if (std::isnan(raw)) return;
                int minB = 0, maxB = 100;
                getScheduleBounds(minB, maxB);
                int val = (std::clamp)(static_cast<int>(std::round(raw)), minB, maxB);
                *targetField = val;
                m_isUpdatingUI = true;
                slider.Value(val);
                m_isUpdatingUI = false;
                ScheduleSave(false, false, true);
            });
        };

        // Change brightness on battery
        ScheduleBatteryToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = ScheduleBatteryToggle().IsOn();
            ScheduleBatteryStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.scheduleBatteryEnabled = on;
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
        });
        ScheduleBatteryShowOsdToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = ScheduleBatteryShowOsdToggle().IsOn();
            ScheduleBatteryShowOsdStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.scheduleBatteryShowOsd = on;
            ApplyAndSave();
        });
        bindPowerRuleSliderPair(ScheduleBatteryBrightnessSlider(), ScheduleBatteryBrightnessNumberBox(), &g_Settings.scheduleBatteryBrightness);
        ScheduleBatteryRestoreModeComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = ScheduleBatteryRestoreModeComboBox().SelectedIndex();
            g_Settings.scheduleBatteryRestoreMode = (idx >= 0 && idx <= 2) ? idx : 0;
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
        });
        bindPowerRuleSliderPair(ScheduleBatteryRestoreBrightnessSlider(), ScheduleBatteryRestoreBrightnessNumberBox(), &g_Settings.scheduleBatteryRestoreBrightness);

        // Change brightness on energy saver
        ScheduleEnergySaverToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = ScheduleEnergySaverToggle().IsOn();
            ScheduleEnergySaverStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.scheduleEnergySaverEnabled = on;
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
        });
        ScheduleEnergySaverShowOsdToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = ScheduleEnergySaverShowOsdToggle().IsOn();
            ScheduleEnergySaverShowOsdStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.scheduleEnergySaverShowOsd = on;
            ApplyAndSave();
        });
        bindPowerRuleSliderPair(ScheduleEnergySaverBrightnessSlider(), ScheduleEnergySaverBrightnessNumberBox(), &g_Settings.scheduleEnergySaverBrightness);
        ScheduleEnergySaverRestoreModeComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = ScheduleEnergySaverRestoreModeComboBox().SelectedIndex();
            g_Settings.scheduleEnergySaverRestoreMode = (idx >= 0 && idx <= 2) ? idx : 0;
            UpdateScheduleVisibility();
            ApplyAndSave();
            ScheduleManager::CheckPowerRules(true);
        });
        bindPowerRuleSliderPair(ScheduleEnergySaverRestoreBrightnessSlider(), ScheduleEnergySaverRestoreBrightnessNumberBox(), &g_Settings.scheduleEnergySaverRestoreBrightness);

        // Schedule Custom Time Pickers
        ScheduleDayTimePicker().TimeChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::TimePickerValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            auto totalSecs = std::chrono::duration_cast<std::chrono::seconds>(e.NewTime()).count();
            int totalMins = static_cast<int>(totalSecs / 60);
            if (totalMins < 0) return;
            g_Settings.scheduleDayHour = (totalMins / 60) % 24;
            g_Settings.scheduleDayMinute = totalMins % 60;
            ApplyAndSave();
            ScheduleManager::Refresh();
            UpdateScheduleTimeline();
        });
        ScheduleNightTimePicker().TimeChanged([this](auto&&, winrt::Microsoft::UI::Xaml::Controls::TimePickerValueChangedEventArgs const& e)
        {
            if (m_isUpdatingUI) return;
            auto totalSecs = std::chrono::duration_cast<std::chrono::seconds>(e.NewTime()).count();
            int totalMins = static_cast<int>(totalSecs / 60);
            if (totalMins < 0) return;
            g_Settings.scheduleNightHour = (totalMins / 60) % 24;
            g_Settings.scheduleNightMinute = totalMins % 60;
            ApplyAndSave();
            ScheduleManager::Refresh();
            UpdateScheduleTimeline();
        });

        // Schedule Sun Source & Coordinates
        ScheduleSunSourceComboBox().SelectionChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int idx = ScheduleSunSourceComboBox().SelectedIndex();
            g_Settings.scheduleSunSource = (idx == 1) ? 1 : 0;
            UpdateScheduleVisibility();
            if (g_Settings.scheduleSunSource == 0)
            {
                DetectScheduleLocationAsync();
            }
            else
            {
                ++m_locationDetectGeneration;
            }
            ApplyAndSave();
            ScheduleManager::Refresh();
        });

        ScheduleDetectLocationButton().Click([this](auto&&, auto&&)
        {
            DetectScheduleLocationAsync();
        });

        ScheduleRefreshSunButton().Click([this](auto&&, auto&&)
        {
            if (g_Settings.scheduleSunSource == 0)
            {
                DetectScheduleLocationAsync();
            }
            UpdateScheduleSunPreview();
            ScheduleManager::Refresh();
        });

        ScheduleLatNumberBox().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = ScheduleLatNumberBox().Value();
            if (std::isnan(raw)) return;
            double clamped = (std::clamp)(raw, -90.0, 90.0);
            if (clamped != raw)
            {
                m_isUpdatingUI = true;
                ScheduleLatNumberBox().Value(clamped);
                m_isUpdatingUI = false;
            }
            ++m_locationDetectGeneration;
            g_Settings.scheduleLatitude = clamped;
            UpdateScheduleSunPreview();
            ScheduleSave(false, false, false, false, true);
        });
        ScheduleLonNumberBox().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = ScheduleLonNumberBox().Value();
            if (std::isnan(raw)) return;
            double clamped = (std::clamp)(raw, -180.0, 180.0);
            if (clamped != raw)
            {
                m_isUpdatingUI = true;
                ScheduleLonNumberBox().Value(clamped);
                m_isUpdatingUI = false;
            }
            ++m_locationDetectGeneration;
            g_Settings.scheduleLongitude = clamped;
            UpdateScheduleSunPreview();
            ScheduleSave(false, false, false, false, true);
        });

        ScheduleSunriseOffsetNumberBox().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = ScheduleSunriseOffsetNumberBox().Value();
            if (std::isnan(raw)) return;
            int clamped = (std::clamp)(static_cast<int>(std::round(raw)), -180, 180);
            if (std::abs(raw - static_cast<double>(clamped)) >= 0.001)
            {
                m_isUpdatingUI = true;
                ScheduleSunriseOffsetNumberBox().Value(clamped);
                m_isUpdatingUI = false;
            }
            g_Settings.scheduleSunriseOffset = clamped;
            UpdateScheduleSunPreview();
            ScheduleSave(false, false, false, false, true);
        });
        ScheduleSunsetOffsetNumberBox().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = ScheduleSunsetOffsetNumberBox().Value();
            if (std::isnan(raw)) return;
            int clamped = (std::clamp)(static_cast<int>(std::round(raw)), -180, 180);
            if (std::abs(raw - static_cast<double>(clamped)) >= 0.001)
            {
                m_isUpdatingUI = true;
                ScheduleSunsetOffsetNumberBox().Value(clamped);
                m_isUpdatingUI = false;
            }
            g_Settings.scheduleSunsetOffset = clamped;
            UpdateScheduleSunPreview();
            ScheduleSave(false, false, false, false, true);
        });

        // Flyout Scroll Delay Toggle
        FlyoutScrollDelayToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = FlyoutScrollDelayToggle().IsOn();
            FlyoutScrollDelayStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.flyoutScrollDelayEnabled = on;
            FlyoutScrollWaitTimeCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
        });

        // Flyout Scroll Delay Slider <-> NumberBox synchronization
        FlyoutScrollDelaySlider().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(FlyoutScrollDelaySlider().Value());
            m_isUpdatingUI = true;
            FlyoutScrollDelayNumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.flyoutScrollDelayMs = val;
            ApplyAndSave();
        });

        FlyoutScrollDelayNumberBox().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = FlyoutScrollDelayNumberBox().Value();
            if (std::isnan(raw)) return;
            int minV = static_cast<int>(FlyoutScrollDelaySlider().Minimum());
            int maxV = static_cast<int>(FlyoutScrollDelaySlider().Maximum());
            int val = (std::clamp)(static_cast<int>(std::round(raw)), minV, maxV);
            m_isUpdatingUI = true;
            FlyoutScrollDelaySlider().Value(val);
            m_isUpdatingUI = false;
            g_Settings.flyoutScrollDelayMs = val;
            ApplyAndSave();
        });

        // Flyout Button Delay Toggle
        FlyoutButtonDelayToggle().Toggled([this](auto&&, auto&&)
        {
            bool on = FlyoutButtonDelayToggle().IsOn();
            FlyoutButtonDelayStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.flyoutButtonDelayEnabled = on;
            FlyoutButtonWaitTimeCard().Visibility(on ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ApplyAndSave();
        });

        // Flyout Button Delay Slider <-> NumberBox synchronization
        FlyoutButtonDelaySlider().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            int val = static_cast<int>(FlyoutButtonDelaySlider().Value());
            m_isUpdatingUI = true;
            FlyoutButtonDelayNumberBox().Value(val);
            m_isUpdatingUI = false;
            g_Settings.flyoutButtonDelayMs = val;
            ApplyAndSave();
        });

        FlyoutButtonDelayNumberBox().ValueChanged([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            double raw = FlyoutButtonDelayNumberBox().Value();
            if (std::isnan(raw)) return;
            int minV = static_cast<int>(FlyoutButtonDelaySlider().Minimum());
            int maxV = static_cast<int>(FlyoutButtonDelaySlider().Maximum());
            int val = (std::clamp)(static_cast<int>(std::round(raw)), minV, maxV);
            m_isUpdatingUI = true;
            FlyoutButtonDelaySlider().Value(val);
            m_isUpdatingUI = false;
            g_Settings.flyoutButtonDelayMs = val;
            ApplyAndSave();
        });

        FlyoutUseWindowsAccentToggle().Toggled([this, updateFlyoutAccentUI](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool enabled = FlyoutUseWindowsAccentToggle().IsOn();
            FlyoutUseWindowsAccentStatusText().Text(enabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            g_Settings.flyoutUseWindowsAccent = enabled;
            updateFlyoutAccentUI(enabled);
            ApplyAndSave();
            g_FlyoutWindow.OnThemeChanged();
        });

        FlyoutDualColorToggle().Toggled([this, updateFlyoutAccentUI](auto&&, auto&&)
        {
            bool on = FlyoutDualColorToggle().IsOn();
            FlyoutDualColorStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            if (m_isUpdatingUI) return;
            g_Settings.flyoutUseDualColors = on;
            updateFlyoutAccentUI(g_Settings.flyoutUseWindowsAccent);
            ApplyAndSave();
            g_FlyoutWindow.OnThemeChanged();
        });

        // Color Control Helper
        auto setupColorControl = [this](
            winrt::Microsoft::UI::Xaml::Controls::ColorPicker const& picker,
            winrt::Microsoft::UI::Xaml::Controls::TextBox const& textBox,
            winrt::Microsoft::UI::Xaml::Controls::Border const& preview,
            COLORREF& settingRef,
            std::function<void()> onColorChange = nullptr)
        {
            picker.ColorChanged([this, &settingRef, textBox, preview, onColorChange](auto&&, winrt::Microsoft::UI::Xaml::Controls::ColorChangedEventArgs const& args)
            {
                if (m_isUpdatingUI) return;
                auto c = args.NewColor();
                COLORREF col = RGB(c.R, c.G, c.B);
                settingRef = col;
                m_isUpdatingUI = true;
                textBox.Text(AppSettings::FormatColor(col));
                preview.Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(c));
                m_isUpdatingUI = false;
                SaveCurrentMonitorConfigFromUI();
                ScheduleSave(false, false, false, false, false);
                if (onColorChange) onColorChange();
                else g_FlyoutWindow.OnThemeChanged();
            });

            textBox.TextChanged([this, &settingRef, picker, preview, textBox, onColorChange](auto&&, auto&&)
            {
                if (m_isUpdatingUI) return;
                std::wstring str = textBox.Text().c_str();
                COLORREF parsed = AppSettings::ParseColor(str, settingRef);
                if (parsed != settingRef)
                {
                    settingRef = parsed;
                    auto c = winrt::Microsoft::UI::ColorHelper::FromArgb(255, GetRValue(parsed), GetGValue(parsed), GetBValue(parsed));
                    m_isUpdatingUI = true;
                    picker.Color(c);
                    preview.Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(c));
                    m_isUpdatingUI = false;
                    SaveCurrentMonitorConfigFromUI();
                    ScheduleSave(false, false, false, false, false);
                    if (onColorChange) onColorChange();
                    else g_FlyoutWindow.OnThemeChanged();
                }
            });
        };

        // Overlay Accent Color
        setupColorControl(OverlayAccentColorPicker(), OverlayAccentColorTextBox(), OverlayAccentColorPreview(), g_Settings.overlayAccentColor, []() {
            g_OverlayWindow.OnThemeChanged();
        });
        setupColorControl(OverlayDarkColorPicker(), OverlayDarkColorTextBox(), OverlayDarkColorPreview(), g_Settings.overlayAccentColorDark, []() {
            g_OverlayWindow.OnThemeChanged();
        });

        // Flyout Accent Color
        setupColorControl(FlyoutAccentColorPicker(), FlyoutAccentColorTextBox(), FlyoutAccentColorPreview(), g_Settings.flyoutAccentColor, []() {
            g_FlyoutWindow.OnThemeChanged();
        });
        setupColorControl(FlyoutDarkColorPicker(), FlyoutDarkColorTextBox(), FlyoutDarkColorPreview(), g_Settings.flyoutAccentColorDark, []() {
            g_FlyoutWindow.OnThemeChanged();
        });

        // Tray Icon Color (Light / Default)
        setupColorControl(TrayIconColorPicker(), TrayIconColorTextBox(), TrayIconColorPreview(), g_Settings.trayIconColor, []() {
            g_TrayIcon.OnThemeChanged();
        });

        // Tray Icon Dark Mode Color
        setupColorControl(TrayIconDarkColorPicker(), TrayIconDarkColorTextBox(), TrayIconDarkColorPreview(), g_Settings.trayIconColorDark, []() {
            g_TrayIcon.OnThemeChanged();
        });

        // Re-detect monitors
        RedetectMonitorsButton().Click([this](auto&&, auto&&)
        {
            RedetectMonitorsButton().IsEnabled(false);
            g_MonitorManager.ResetDdcSafeMode();
            auto weak = get_weak();
            RunMonitorReinitAsync(DispatcherQueue(), m_isAppExitingFlag, [weak]()
            {
                auto strong = weak.get();
                if (!strong || strong->m_isClosing || strong->m_isAppExiting) return;
                strong->RedetectMonitorsButton().IsEnabled(true);
                g_MonitorManager.UpdateFnSyncListener();
                SyncPowerStatePollTimer();
                HWND hMain = FindWindowW(L"ClickBrightness_MessageWndClass", NULL);
                if (hMain && !g_MonitorManager.IsRemoteSession())
                {
                    g_HotkeyManager.RegisterAll(hMain);
                }
                int b = g_MonitorManager.GetTargetControlBrightness(L"__SYNC__");
                g_TrayIcon.UpdateBrightness(b);
                g_TrayIcon.SyncExtraTrayIcons(true);
                g_FlyoutWindow.RefreshOnDisplayChange();
                ScheduleManager::CheckPowerRules(false, false);
                ScheduleManager::Refresh();
                strong->PopulateMonitorsInfo();
            });
        });

        ImportExportInfoBar().Closed([this](auto&&, auto&&)
        {
            ImportExportInfoBar().Margin({ 0, 0, 0, 0 });
        });

        // Export Settings Button
        ExportSettingsButton().Click([this](auto&&, auto&&) -> winrt::fire_and_forget
        {
            auto weak = get_weak();
            HWND hwnd = m_hwnd;
            if (!hwnd || !IsWindow(hwnd)) co_return;

            try
            {
                auto windowId = Microsoft::UI::GetWindowIdFromWindow(hwnd);
                winrt::Microsoft::Windows::Storage::Pickers::FileSavePicker picker(windowId);
                picker.SuggestedStartLocation(winrt::Microsoft::Windows::Storage::Pickers::PickerLocationId::DocumentsLibrary);
                picker.SuggestedFileName(L"ClickBrightness-settings");
                picker.DefaultFileExtension(L".ini");
                winrt::Windows::Foundation::Collections::IVector<winrt::hstring> iniFilter = winrt::single_threaded_vector<winrt::hstring>();
                iniFilter.Append(L".ini");
                picker.FileTypeChoices().Insert(L"INI Settings File", iniFilter);

                auto file = co_await picker.PickSaveFileAsync();
                auto strong = weak.get();
                if (!strong || strong->m_isClosing || strong->m_isAppExiting || !file || strong->m_hwnd != hwnd || !IsWindow(hwnd)) co_return;

                std::wstring path = file.Path().c_str();
                if (path.empty()) co_return;

                strong->FlushPendingSave();
                if (g_Settings.ExportToFile(path))
                {
                    strong->ImportExportInfoBar().Severity(InfoBarSeverity::Success);
                    strong->ImportExportInfoBar().Title(g_Loc.Get(L"Msg_ExportSuccess_Title", L"Export successful"));
                    strong->ImportExportInfoBar().Message(path);
                    strong->ImportExportInfoBar().Margin({ 0, 0, 0, 4 });
                    strong->ImportExportInfoBar().IsOpen(true);
                }
                else
                {
                    strong->ImportExportInfoBar().Severity(InfoBarSeverity::Error);
                    strong->ImportExportInfoBar().Title(g_Loc.Get(L"Msg_ExportFailed_Title", L"Export failed"));
                    strong->ImportExportInfoBar().Message(g_Loc.Get(L"Msg_ExportFailed", L"Could not write settings to the selected file."));
                    strong->ImportExportInfoBar().Margin({ 0, 0, 0, 4 });
                    strong->ImportExportInfoBar().IsOpen(true);
                }
            }
            catch (...)
            {
                auto strong = weak.get();
                if (strong && !strong->m_isClosing && !strong->m_isAppExiting && strong->m_hwnd == hwnd && IsWindow(hwnd))
                {
                    strong->ImportExportInfoBar().Severity(InfoBarSeverity::Error);
                    strong->ImportExportInfoBar().Title(g_Loc.Get(L"Msg_ExportFailed_Title", L"Export failed"));
                    strong->ImportExportInfoBar().Message(g_Loc.Get(L"Msg_ExportFailed", L"Could not write settings to the selected file."));
                    strong->ImportExportInfoBar().Margin({ 0, 0, 0, 4 });
                    strong->ImportExportInfoBar().IsOpen(true);
                }
            }
        });

        // Import Settings Button
        ImportSettingsButton().Click([this](auto&&, auto&&) -> winrt::fire_and_forget
        {
            auto weak = get_weak();
            HWND hwnd = m_hwnd;
            if (!hwnd || !IsWindow(hwnd)) co_return;

            try
            {
                auto windowId = Microsoft::UI::GetWindowIdFromWindow(hwnd);
                winrt::Microsoft::Windows::Storage::Pickers::FileOpenPicker picker(windowId);
                picker.ViewMode(winrt::Microsoft::Windows::Storage::Pickers::PickerViewMode::List);
                picker.SuggestedStartLocation(winrt::Microsoft::Windows::Storage::Pickers::PickerLocationId::DocumentsLibrary);
                picker.FileTypeFilter().Append(L".ini");

                auto file = co_await picker.PickSingleFileAsync();
                auto strong = weak.get();
                if (!strong || strong->m_isClosing || strong->m_isAppExiting || !file || strong->m_hwnd != hwnd || !IsWindow(hwnd)) co_return;

                std::wstring path = file.Path().c_str();
                if (path.empty()) co_return;

                if (g_Settings.ImportFromFile(path))
                {
                    strong->StopCapture(false);
                    {
                        auto connected = g_MonitorManager.GetMonitors();
                        if (!connected.empty())
                        {
                            bool changedMain = false;
                            {
                                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                                bool mainFound = false;
                                for (const auto& mon : connected)
                                {
                                    if (!g_Settings.mainMonitorId.empty() && _wcsicmp(mon.id.c_str(), g_Settings.mainMonitorId.c_str()) == 0)
                                    {
                                        mainFound = true;
                                        break;
                                    }
                                }
                                if (!mainFound)
                                {
                                    std::wstring fallbackId;
                                    for (const auto& mon : connected)
                                    {
                                        if (mon.isPrimary && !mon.ddcBlocked)
                                        {
                                            fallbackId = mon.id;
                                            break;
                                        }
                                    }
                                    if (fallbackId.empty())
                                    {
                                        for (const auto& mon : connected)
                                        {
                                            if (!mon.ddcBlocked)
                                            {
                                                fallbackId = mon.id;
                                                break;
                                            }
                                        }
                                    }
                                    if (fallbackId.empty())
                                    {
                                        fallbackId = connected[0].id;
                                    }
                                    g_Settings.mainMonitorId = fallbackId;
                                    if (g_Settings.FindMonitorConfig(fallbackId))
                                    {
                                        auto& mainCfg = g_Settings.GetOrCreateMonitorConfig(fallbackId);
                                        mainCfg.enabled = true;
                                        mainCfg.controlMode = 0;
                                        if (mainCfg.trayPercentageMode == 3)
                                        {
                                            mainCfg.trayPercentageMode = 0; // Follow Windows
                                        }
                                    }
                                    changedMain = true;
                                }
                            }
                            if (changedMain)
                            {
                                g_MonitorManager.OnMainMonitorChanged();
                            }
                        }
                    }
                    g_Settings.Save();
                    g_TrayIcon.UpdateWheelHook();
                    g_Loc.SetLanguage(g_Settings.language);
                    strong->UpdateLocalizedStrings();
                    strong->PopulateLanguageList();
                    strong->PopulateMonitorsSelectionList();

                    if (g_Settings.FindMonitorConfig(strong->m_selectedConfigMonitorId) ||
                        g_Settings.FindMonitorConfig(g_Settings.mainMonitorId))
                    {
                        strong->LoadMonitorConfigToUI();
                    }
                    else
                    {
                        strong->LoadSettingsToUI();
                    }
                    strong->SetupBackdrop();
                    strong->ApplyTheme();
                    strong->ApplyAndSave();

                    g_OverlayWindow.OnThemeChanged();
                    g_FlyoutWindow.OnThemeChanged();
                    g_FlyoutWindow.RefreshOnDisplayChange();
                    g_TrayIcon.OnThemeChanged();
                    g_TrayIcon.OnLanguageChanged();
                    SyncPowerStatePollTimer();
                    ScheduleManager::CheckPowerRules(true);
                    ScheduleManager::Refresh();

                    strong->ImportExportInfoBar().Severity(InfoBarSeverity::Success);
                    strong->ImportExportInfoBar().Title(g_Loc.Get(L"Msg_ImportSuccess_Title", L"Import successful"));
                    strong->ImportExportInfoBar().Message(path);
                    strong->ImportExportInfoBar().Margin({ 0, 0, 0, 4 });
                    strong->ImportExportInfoBar().IsOpen(true);

                    auto weakInner = strong->get_weak();
                    RunMonitorReinitAsync(strong->DispatcherQueue(), strong->m_isAppExitingFlag, [weakInner, hwnd]()
                    {
                        g_MonitorManager.UpdateFnSyncListener();
                        g_FlyoutWindow.RefreshOnDisplayChange();
                        g_TrayIcon.SyncExtraTrayIcons(true);
                        SyncPowerStatePollTimer();
                        ScheduleManager::CheckPowerRules(true);
                        ScheduleManager::Refresh();

                        auto s = weakInner.get();
                        if (!s || s->m_isClosing || s->m_isAppExiting || s->m_hwnd != hwnd || !IsWindow(hwnd)) return;
                        s->PopulateMonitorsSelectionList();
                        if (g_Settings.FindMonitorConfig(s->m_selectedConfigMonitorId) ||
                            g_Settings.FindMonitorConfig(g_Settings.mainMonitorId))
                        {
                            s->LoadMonitorConfigToUI();
                        }
                        else
                        {
                            s->LoadSettingsToUI();
                        }
                    });
                }
                else
                {
                    strong->ImportExportInfoBar().Severity(InfoBarSeverity::Error);
                    strong->ImportExportInfoBar().Title(g_Loc.Get(L"Msg_ImportFailed_Title", L"Import failed"));
                    strong->ImportExportInfoBar().Message(g_Loc.Get(L"Msg_ImportFailed", L"The selected file is not a valid ClickBrightness settings file."));
                    strong->ImportExportInfoBar().Margin({ 0, 0, 0, 4 });
                    strong->ImportExportInfoBar().IsOpen(true);
                }
            }
            catch (...)
            {
                auto strong = weak.get();
                if (strong && !strong->m_isClosing && !strong->m_isAppExiting && strong->m_hwnd == hwnd && IsWindow(hwnd))
                {
                    strong->ImportExportInfoBar().Severity(InfoBarSeverity::Error);
                    strong->ImportExportInfoBar().Title(g_Loc.Get(L"Msg_ImportFailed_Title", L"Import failed"));
                    strong->ImportExportInfoBar().Message(g_Loc.Get(L"Msg_ImportFailed", L"The selected file is not a valid ClickBrightness settings file."));
                    strong->ImportExportInfoBar().Margin({ 0, 0, 0, 4 });
                    strong->ImportExportInfoBar().IsOpen(true);
                }
            }
        });

        // Auto Updater controls
        AutoCheckUpdatesToggle().Toggled([this](auto&&, auto&&)
        {
            if (m_isUpdatingUI) return;
            bool on = AutoCheckUpdatesToggle().IsOn();
            g_Settings.autoCheckUpdates = on;
            AutoCheckUpdatesStatusText().Text(on ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
            g_Settings.Save();
        });

        UpdateStatusInfoBar().Closed([this](auto&&, auto&&)
        {
            UpdateStatusInfoBar().Margin({ 0, 0, 0, 0 });
        });

        CheckUpdatesButton().Click([this](auto&&, auto&&)
        {
            StartUpdateCheck(true);
        });

        DownloadInstallUpdateButton().Click([this](auto&&, auto&&)
        {
            StartUpdateDownloadAndInstall();
        });

        OpenReleasePageButton().Click([this](auto&&, auto&&)
        {
            const std::wstring& url = m_availableUpdate.htmlUrl;
            const bool isSafe = (url.rfind(L"https://", 0) == 0 || url.rfind(L"http://", 0) == 0);
            if (isSafe)
            {
                ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            else
            {
                ShellExecuteW(nullptr, L"open", L"https://github.com/andris155/ClickBrightness/releases", nullptr, nullptr, SW_SHOWNORMAL);
            }
        });

        SkipUpdateButton().Click([this](auto&&, auto&&)
        {
            if (m_updateDownloadInProgress || UpdateManager::IsUpdateDownloadInProgress()) return;
            if (!m_availableUpdate.version.empty())
            {
                g_Settings.skippedUpdateVersion = m_availableUpdate.version;
                g_Settings.Save();
            }
            UpdateManager::ClearPendingBackgroundUpdate();
            m_hasAvailableUpdate = false;
            UpdateAvailableCard().Visibility(Visibility::Collapsed);
            UpdateStatusInfoBar().IsOpen(false);
        });

        // Confirm Reset All Defaults Button (inside ResetDefaultsButton Flyout)
        ConfirmResetDefaultsButton().Click([this](auto&&, auto&&)
        {
            ResetDefaultsFlyout().Hide();
            StopCapture(false);

            g_Settings.ResetToDefaults();
            g_TrayIcon.UpdateWheelHook();
            g_MonitorManager.UpdateFnSyncListener();
            g_Loc.SetLanguage(L"default");
            UpdateLocalizedStrings();
            PopulateLanguageList();
            PopulateMonitorsSelectionList();

            if (g_Settings.FindMonitorConfig(m_selectedConfigMonitorId) ||
                g_Settings.FindMonitorConfig(g_Settings.mainMonitorId))
            {
                LoadMonitorConfigToUI();
            }
            else
            {
                LoadSettingsToUI();
            }
            SetupBackdrop();
            ApplyTheme();
            ApplyAndSave();

            g_OverlayWindow.OnThemeChanged();
            g_FlyoutWindow.OnThemeChanged();
            g_FlyoutWindow.RefreshOnDisplayChange();
            g_TrayIcon.OnThemeChanged();
            g_TrayIcon.OnLanguageChanged();
            SyncPowerStatePollTimer();
            ScheduleManager::CheckPowerRules(true);
            ScheduleManager::Refresh();
        });
    }

    void SettingsWindow::EnsureTrayTabLoaded()
    {
        if (m_trayTabLoaded) return;
        m_trayTabLoaded = true;

        if (TrayFontComboBox().Items().Size() == 0)
        {
            TrayFontComboBox().Items().Append(box_value(L"Segoe UI Variable Text"));
            TrayFontComboBox().Items().Append(box_value(L"Segoe UI Variable Small"));
            TrayFontComboBox().Items().Append(box_value(L"Segoe UI Variable Display"));
            TrayFontComboBox().Items().Append(box_value(L"Segoe UI"));
            TrayFontComboBox().Items().Append(box_value(L"Trebuchet MS"));
            TrayFontComboBox().Items().Append(box_value(L"Arial"));
            TrayFontComboBox().Items().Append(box_value(L"Consolas"));
            TrayFontComboBox().Items().Append(box_value(L"Tahoma"));
            TrayFontComboBox().Items().Append(box_value(L"Verdana"));
        }

        // Sync font selection to settings
        std::wstring curFont = g_Settings.trayFont;
        int foundFontIdx = -1;
        for (uint32_t i = 0; i < TrayFontComboBox().Items().Size(); ++i)
        {
            auto itemStr = unbox_value<hstring>(TrayFontComboBox().Items().GetAt(i));
            if (itemStr == curFont)
            {
                foundFontIdx = static_cast<int>(i);
                break;
            }
        }
        bool prevUpdating = m_isUpdatingUI;
        m_isUpdatingUI = true;
        if (foundFontIdx >= 0)
        {
            TrayFontComboBox().SelectedIndex(foundFontIdx);
        }
        else
        {
            TrayFontComboBox().Items().Append(box_value(curFont));
            TrayFontComboBox().SelectedIndex(static_cast<int>(TrayFontComboBox().Items().Size() - 1));
        }
        m_isUpdatingUI = prevUpdating;
    }

    void SettingsWindow::EnsureAboutTabLoaded()
    {
        if (m_aboutTabLoaded)
        {
            UpdateManager::ReleaseInfo pending;
            if (UpdateManager::HasPendingBackgroundUpdate(pending))
            {
                ShowUpdateAvailableUI(pending);
            }
            return;
        }
        m_aboutTabLoaded = true;

        try
        {
            HICON hApp = (HICON)::LoadImageW(::GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 48, 48, LR_DEFAULTCOLOR);
            if (!hApp)
            {
                hApp = (HICON)::LoadImageW(::GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE);
            }
            if (!hApp)
            {
                wchar_t exePath[MAX_PATH];
                if (GetModuleFileNameW(NULL, exePath, MAX_PATH))
                {
                    std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
                    std::filesystem::path icoPath = dir / L"resources" / L"program.ico";
                    if (std::filesystem::exists(icoPath))
                    {
                        hApp = (HICON)::LoadImageW(NULL, icoPath.c_str(), IMAGE_ICON, 48, 48, LR_LOADFROMFILE);
                    }
                }
            }
            if (hApp)
            {
                auto wbApp = HIconToWriteableBitmap(hApp, 48, 48);
                if (wbApp)
                {
                    AboutAppIconImage().Source(wbApp);
                }
                DestroyIcon(hApp);
            }
        }
        catch (...) {}

        UpdateManager::ReleaseInfo pending;
        if (UpdateManager::HasPendingBackgroundUpdate(pending))
        {
            ShowUpdateAvailableUI(pending);
        }
    }

    void SettingsWindow::ShowAboutPage()
    {
        ShowWindow();
        EnsureAboutTabLoaded();
        if (m_isShowingSearchResults)
        {
            ExitSearchResults();
        }
        NavView().SelectedItem(NavItemAbout());
    }

    namespace
    {
        winrt::Microsoft::UI::Xaml::Media::Brush TryGetThemeBrush(const wchar_t* key)
        {
            const bool isDark = ThemeHelper::IsAppInDarkMode(g_Settings.appTheme);
            auto makeBrush = [](uint8_t a, uint8_t r, uint8_t g, uint8_t b)
            {
                return winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(
                    winrt::Microsoft::UI::ColorHelper::FromArgb(a, r, g, b));
            };

            if (wcscmp(key, L"TextFillColorPrimaryBrush") == 0)
            {
                return isDark ? makeBrush(255, 255, 255, 255) : makeBrush(228, 0, 0, 0);
            }
            if (wcscmp(key, L"TextFillColorSecondaryBrush") == 0)
            {
                return isDark ? makeBrush(200, 255, 255, 255) : makeBrush(158, 0, 0, 0);
            }
            if (wcscmp(key, L"CardBackgroundFillColorDefaultBrush") == 0)
            {
                return isDark ? makeBrush(13, 255, 255, 255) : makeBrush(179, 255, 255, 255);
            }
            if (wcscmp(key, L"CardStrokeColorDefaultBrush") == 0)
            {
                return isDark ? makeBrush(26, 0, 0, 0) : makeBrush(15, 0, 0, 0);
            }
            if (wcscmp(key, L"DividerStrokeColorDefaultBrush") == 0)
            {
                return isDark ? makeBrush(21, 255, 255, 255) : makeBrush(15, 0, 0, 0);
            }

            try
            {
                auto res = winrt::Microsoft::UI::Xaml::Application::Current().Resources();
                auto obj = res.TryLookup(winrt::box_value(key));
                if (obj)
                {
                    if (auto brush = obj.try_as<winrt::Microsoft::UI::Xaml::Media::Brush>())
                    {
                        return brush;
                    }
                }
            }
            catch (...) {}
            return nullptr;
        }

        bool IsSafeWebUrl(const std::wstring& url)
        {
            return (url.rfind(L"https://", 0) == 0 || url.rfind(L"http://", 0) == 0);
        }

        void AppendPlainRun(
            winrt::Microsoft::UI::Xaml::Documents::InlineCollection const& inlines,
            const std::wstring& text,
            bool bold,
            bool italic,
            bool strikethrough)
        {
            if (text.empty()) return;
            winrt::Microsoft::UI::Xaml::Documents::Run run;
            run.Text(text);
            if (bold) run.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            if (italic) run.FontStyle(winrt::Windows::UI::Text::FontStyle::Italic);
            if (strikethrough) run.TextDecorations(winrt::Windows::UI::Text::TextDecorations::Strikethrough);
            inlines.Append(run);
        }

        void AppendCodeRun(
            winrt::Microsoft::UI::Xaml::Documents::InlineCollection const& inlines,
            const std::wstring& code)
        {
            if (code.empty()) return;
            winrt::Microsoft::UI::Xaml::Documents::Run run;
            run.Text(code);
            run.FontFamily(winrt::Microsoft::UI::Xaml::Media::FontFamily(L"Consolas"));
            if (auto accent = TryGetThemeBrush(L"TextFillColorPrimaryBrush"))
            {
                run.Foreground(accent);
            }
            inlines.Append(run);
        }

        void AppendHyperlink(
            winrt::Microsoft::UI::Xaml::Documents::InlineCollection const& inlines,
            const std::wstring& label,
            const std::wstring& url,
            bool bold,
            bool italic)
        {
            if (!IsSafeWebUrl(url))
            {
                AppendPlainRun(inlines, label, bold, italic, false);
                return;
            }
            try
            {
                winrt::Microsoft::UI::Xaml::Documents::Hyperlink link;
                link.NavigateUri(winrt::Windows::Foundation::Uri(url));
                winrt::Microsoft::UI::Xaml::Documents::Run run;
                run.Text(label.empty() ? url : label);
                if (bold) run.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                if (italic) run.FontStyle(winrt::Windows::UI::Text::FontStyle::Italic);
                link.Inlines().Append(run);
                inlines.Append(link);
            }
            catch (...)
            {
                AppendPlainRun(inlines, label.empty() ? url : label, bold, italic, false);
            }
        }

        void PopulateMarkdownInlines(
            winrt::Microsoft::UI::Xaml::Documents::InlineCollection const& inlines,
            const std::wstring& text,
            bool bold = false,
            bool italic = false,
            bool strikethrough = false)
        {
            std::wstring buffer;
            auto flush = [&]()
            {
                if (!buffer.empty())
                {
                    AppendPlainRun(inlines, buffer, bold, italic, strikethrough);
                    buffer.clear();
                }
            };

            size_t i = 0;
            const size_t n = text.size();
            while (i < n)
            {
                // Backslash escape
                if (text[i] == L'\\' && i + 1 < n)
                {
                    wchar_t next = text[i + 1];
                    if (next == L'*' || next == L'_' || next == L'`' || next == L'[' || next == L']' || next == L'\\' || next == L'~')
                    {
                        buffer.push_back(next);
                        i += 2;
                        continue;
                    }
                }

                // Inline code `...`
                if (text[i] == L'`')
                {
                    size_t end = text.find(L'`', i + 1);
                    if (end != std::wstring::npos && end > i + 1)
                    {
                        flush();
                        AppendCodeRun(inlines, text.substr(i + 1, end - (i + 1)));
                        i = end + 1;
                        continue;
                    }
                }

                // Markdown link [label](url)
                if (text[i] == L'[')
                {
                    size_t closeBracket = text.find(L']', i + 1);
                    if (closeBracket != std::wstring::npos && closeBracket + 1 < n && text[closeBracket + 1] == L'(')
                    {
                        size_t closeParen = text.find(L')', closeBracket + 2);
                        if (closeParen != std::wstring::npos)
                        {
                            std::wstring label = text.substr(i + 1, closeBracket - (i + 1));
                            std::wstring url = text.substr(closeBracket + 2, closeParen - (closeBracket + 2));
                            flush();
                            AppendHyperlink(inlines, label, url, bold, italic);
                            i = closeParen + 1;
                            continue;
                        }
                    }
                }

                // Bare URL https://... or http://...
                if ((text.compare(i, 8, L"https://") == 0) || (text.compare(i, 7, L"http://") == 0))
                {
                    size_t end = i;
                    while (end < n && !iswspace(text[end]) && text[end] != L'<' && text[end] != L'>')
                    {
                        end++;
                    }
                    while (end > i && (text[end - 1] == L'.' || text[end - 1] == L',' || text[end - 1] == L')' || text[end - 1] == L';'))
                    {
                        end--;
                    }
                    std::wstring url = text.substr(i, end - i);
                    flush();
                    AppendHyperlink(inlines, url, url, bold, italic);
                    i = end;
                    continue;
                }

                // Bold + Italic ***...***
                if (i + 2 < n && text[i] == L'*' && text[i + 1] == L'*' && text[i + 2] == L'*')
                {
                    size_t end = text.find(L"***", i + 3);
                    if (end != std::wstring::npos && end > i + 3)
                    {
                        flush();
                        PopulateMarkdownInlines(inlines, text.substr(i + 3, end - (i + 3)), true, true, strikethrough);
                        i = end + 3;
                        continue;
                    }
                }

                // Bold **...** or __...__
                if (i + 1 < n && ((text[i] == L'*' && text[i + 1] == L'*') || (text[i] == L'_' && text[i + 1] == L'_')))
                {
                    wchar_t delim[3] = { text[i], text[i + 1], L'\0' };
                    size_t end = text.find(delim, i + 2);
                    if (end != std::wstring::npos && end > i + 2)
                    {
                        flush();
                        PopulateMarkdownInlines(inlines, text.substr(i + 2, end - (i + 2)), true, italic, strikethrough);
                        i = end + 2;
                        continue;
                    }
                }

                // Strikethrough ~~...~~
                if (i + 1 < n && text[i] == L'~' && text[i + 1] == L'~')
                {
                    size_t end = text.find(L"~~", i + 2);
                    if (end != std::wstring::npos && end > i + 2)
                    {
                        flush();
                        PopulateMarkdownInlines(inlines, text.substr(i + 2, end - (i + 2)), bold, italic, true);
                        i = end + 2;
                        continue;
                    }
                }

                // Italic *...* or _..._ (avoid breaking identifiers like foo_bar_baz)
                if (text[i] == L'*' || text[i] == L'_')
                {
                    wchar_t ch = text[i];
                    bool prevIsWord = (i > 0 && iswalnum(text[i - 1]));
                    if (!(ch == L'_' && prevIsWord))
                    {
                        size_t end = text.find(ch, i + 1);
                        if (end != std::wstring::npos && end > i + 1 && !iswspace(text[i + 1]))
                        {
                            bool nextIsWord = (ch == L'_' && end + 1 < n && iswalnum(text[end + 1]));
                            if (!nextIsWord)
                            {
                                flush();
                                PopulateMarkdownInlines(inlines, text.substr(i + 1, end - (i + 1)), bold, true, strikethrough);
                                i = end + 1;
                                continue;
                            }
                        }
                    }
                }

                buffer.push_back(text[i]);
                i++;
            }
            flush();
        }

        winrt::Microsoft::UI::Xaml::Controls::RichTextBlock CreateMarkdownTextBlock(
            const std::wstring& text,
            double fontSize,
            bool forceSemiBold = false,
            const wchar_t* foregroundKey = L"TextFillColorSecondaryBrush")
        {
            winrt::Microsoft::UI::Xaml::Controls::RichTextBlock rtb;
            rtb.FontSize(fontSize);
            rtb.TextWrapping(winrt::Microsoft::UI::Xaml::TextWrapping::Wrap);
            rtb.IsTextSelectionEnabled(true);
            if (forceSemiBold)
            {
                rtb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            }
            if (auto brush = TryGetThemeBrush(foregroundKey))
            {
                rtb.Foreground(brush);
            }
            winrt::Microsoft::UI::Xaml::Documents::Paragraph p;
            PopulateMarkdownInlines(p.Inlines(), text, forceSemiBold, false, false);
            rtb.Blocks().Append(p);
            return rtb;
        }

        bool IsHorizontalRule(const std::wstring& trimmed)
        {
            if (trimmed.size() < 3) return false;
            wchar_t ch = trimmed[0];
            if (ch != L'-' && ch != L'*' && ch != L'_') return false;
            int count = 0;
            for (wchar_t c : trimmed)
            {
                if (c == ch) count++;
                else if (!iswspace(c)) return false;
            }
            return count >= 3;
        }

        void RenderMarkdownReleaseNotes(
            winrt::Microsoft::UI::Xaml::Controls::StackPanel const& panel,
            const std::wstring& markdown)
        {
            panel.Children().Clear();

            // Split into lines (handling \r\n and \n)
            std::vector<std::wstring> lines;
            size_t start = 0;
            while (start <= markdown.size())
            {
                size_t nl = markdown.find(L'\n', start);
                std::wstring line = (nl == std::wstring::npos)
                    ? markdown.substr(start)
                    : markdown.substr(start, nl - start);
                if (!line.empty() && line.back() == L'\r') line.pop_back();
                lines.push_back(std::move(line));
                if (nl == std::wstring::npos) break;
                start = nl + 1;
            }

            size_t i = 0;
            bool firstBlock = true;
            while (i < lines.size())
            {
                const std::wstring& raw = lines[i];
                size_t leadSpaces = 0;
                while (leadSpaces < raw.size() && (raw[leadSpaces] == L' ' || raw[leadSpaces] == L'\t'))
                {
                    leadSpaces++;
                }
                std::wstring trimmed = raw.substr(leadSpaces);
                while (!trimmed.empty() && iswspace(trimmed.back())) trimmed.pop_back();

                if (trimmed.empty())
                {
                    i++;
                    continue;
                }

                // Fenced code block ```...```
                if (trimmed.rfind(L"```", 0) == 0)
                {
                    std::wstring code;
                    i++;
                    while (i < lines.size())
                    {
                        std::wstring cur = lines[i];
                        size_t s = 0;
                        while (s < cur.size() && iswspace(cur[s])) s++;
                        if (cur.compare(s, 3, L"```") == 0)
                        {
                            i++;
                            break;
                        }
                        if (!code.empty()) code.push_back(L'\n');
                        code += cur;
                        i++;
                    }
                    winrt::Microsoft::UI::Xaml::Controls::Border border;
                    border.CornerRadius({ 4, 4, 4, 4 });
                    border.Padding({ 10, 6, 10, 6 });
                    border.Margin({ 0, firstBlock ? 0.0 : 4.0, 0, 2 });
                    if (auto bg = TryGetThemeBrush(L"CardBackgroundFillColorDefaultBrush")) border.Background(bg);
                    if (auto stroke = TryGetThemeBrush(L"CardStrokeColorDefaultBrush"))
                    {
                        border.BorderBrush(stroke);
                        border.BorderThickness({ 1, 1, 1, 1 });
                    }
                    winrt::Microsoft::UI::Xaml::Controls::TextBlock tb;
                    tb.Text(code);
                    tb.FontSize(11.5);
                    tb.FontFamily(winrt::Microsoft::UI::Xaml::Media::FontFamily(L"Consolas"));
                    tb.TextWrapping(winrt::Microsoft::UI::Xaml::TextWrapping::Wrap);
                    tb.IsTextSelectionEnabled(true);
                    if (auto fg = TryGetThemeBrush(L"TextFillColorPrimaryBrush")) tb.Foreground(fg);
                    border.Child(tb);
                    panel.Children().Append(border);
                    firstBlock = false;
                    continue;
                }

                // Horizontal rule
                if (IsHorizontalRule(trimmed))
                {
                    winrt::Microsoft::UI::Xaml::Controls::Border hr;
                    hr.Height(1);
                    hr.Margin({ 0, 6, 0, 4 });
                    if (auto stroke = TryGetThemeBrush(L"DividerStrokeColorDefaultBrush")) hr.Background(stroke);
                    panel.Children().Append(hr);
                    i++;
                    firstBlock = false;
                    continue;
                }

                // Headings (# .. ####)
                if (trimmed[0] == L'#')
                {
                    size_t level = 0;
                    while (level < trimmed.size() && trimmed[level] == L'#' && level < 6) level++;
                    if (level < trimmed.size() && trimmed[level] == L' ')
                    {
                        std::wstring headingText = trimmed.substr(level + 1);
                        while (!headingText.empty() && headingText.front() == L' ') headingText.erase(headingText.begin());
                        double fontSize = (level == 1) ? 15.0 : (level == 2) ? 13.5 : 12.5;
                        auto rtb = CreateMarkdownTextBlock(headingText, fontSize, true, L"TextFillColorPrimaryBrush");
                        rtb.Margin({ 0, firstBlock ? 0.0 : 6.0, 0, 2 });
                        panel.Children().Append(rtb);
                        i++;
                        firstBlock = false;
                        continue;
                    }
                }

                // Blockquote > ...
                if (trimmed[0] == L'>')
                {
                    std::wstring quoteText = trimmed.substr(1);
                    if (!quoteText.empty() && quoteText[0] == L' ') quoteText.erase(quoteText.begin());
                    winrt::Microsoft::UI::Xaml::Controls::Border bq;
                    bq.BorderThickness({ 3, 0, 0, 0 });
                    bq.Padding({ 10, 2, 4, 2 });
                    bq.Margin({ 0, firstBlock ? 0.0 : 2.0, 0, 2 });
                    if (auto stroke = TryGetThemeBrush(L"AccentAAFillColorDefaultBrush")) bq.BorderBrush(stroke);
                    bq.Child(CreateMarkdownTextBlock(quoteText, 12.0, false, L"TextFillColorSecondaryBrush"));
                    panel.Children().Append(bq);
                    i++;
                    firstBlock = false;
                    continue;
                }

                // Bullet list (-, *, +)
                if (trimmed.size() >= 2 && (trimmed[0] == L'-' || trimmed[0] == L'*' || trimmed[0] == L'+') && trimmed[1] == L' ')
                {
                    int indentLevel = static_cast<int>(leadSpaces / 2);
                    if (indentLevel > 3) indentLevel = 3;
                    std::wstring itemText = trimmed.substr(2);

                    winrt::Microsoft::UI::Xaml::Controls::Grid row;
                    winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition c0, c1;
                    c0.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::Auto());
                    c1.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::FromValueAndType(1, winrt::Microsoft::UI::Xaml::GridUnitType::Star));
                    row.ColumnDefinitions().Append(c0);
                    row.ColumnDefinitions().Append(c1);
                    row.Margin({ static_cast<double>(indentLevel * 14 + 2), 0, 0, 0 });

                    winrt::Microsoft::UI::Xaml::Controls::TextBlock bullet;
                    bullet.Text(indentLevel % 2 == 0 ? L"\u2022" : L"\u25E6");
                    bullet.FontSize(12.0);
                    bullet.Margin({ 0, 0, 8, 0 });
                    if (auto fg = TryGetThemeBrush(L"TextFillColorSecondaryBrush")) bullet.Foreground(fg);
                    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(bullet, 0);
                    row.Children().Append(bullet);

                    auto rtb = CreateMarkdownTextBlock(itemText, 12.0, false, L"TextFillColorSecondaryBrush");
                    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(rtb, 1);
                    row.Children().Append(rtb);

                    panel.Children().Append(row);
                    i++;
                    firstBlock = false;
                    continue;
                }

                // Ordered list (1. ..., 2. ...)
                {
                    size_t d = 0;
                    while (d < trimmed.size() && iswdigit(trimmed[d])) d++;
                    if (d > 0 && d + 1 < trimmed.size() && trimmed[d] == L'.' && trimmed[d + 1] == L' ')
                    {
                        int indentLevel = static_cast<int>(leadSpaces / 2);
                        if (indentLevel > 3) indentLevel = 3;
                        std::wstring marker = trimmed.substr(0, d + 1);
                        std::wstring itemText = trimmed.substr(d + 2);

                        winrt::Microsoft::UI::Xaml::Controls::Grid row;
                        winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition c0, c1;
                        c0.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::Auto());
                        c1.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::FromValueAndType(1, winrt::Microsoft::UI::Xaml::GridUnitType::Star));
                        row.ColumnDefinitions().Append(c0);
                        row.ColumnDefinitions().Append(c1);
                        row.Margin({ static_cast<double>(indentLevel * 14 + 2), 0, 0, 0 });

                        winrt::Microsoft::UI::Xaml::Controls::TextBlock num;
                        num.Text(marker);
                        num.FontSize(12.0);
                        num.Margin({ 0, 0, 6, 0 });
                        if (auto fg = TryGetThemeBrush(L"TextFillColorSecondaryBrush")) num.Foreground(fg);
                        winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(num, 0);
                        row.Children().Append(num);

                        auto rtb = CreateMarkdownTextBlock(itemText, 12.0, false, L"TextFillColorSecondaryBrush");
                        winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(rtb, 1);
                        row.Children().Append(rtb);

                        panel.Children().Append(row);
                        i++;
                        firstBlock = false;
                        continue;
                    }
                }

                // Regular paragraph line
                auto rtb = CreateMarkdownTextBlock(trimmed, 12.0, false, L"TextFillColorSecondaryBrush");
                if (!firstBlock) rtb.Margin({ 0, 2, 0, 0 });
                panel.Children().Append(rtb);
                i++;
                firstBlock = false;
            }
        }
    } // namespace

    void SettingsWindow::ShowUpdateAvailableUI(const UpdateManager::ReleaseInfo& release)
    {
        m_availableUpdate = release;
        m_hasAvailableUpdate = true;

        std::wstring titleTmpl = g_Loc.Get(L"Update_StatusAvailableTitle", L"Update available: v%s");
        UpdateAvailableTitleText().Text(LocalizationManager::Format(titleTmpl, { release.version }));

        std::wstring modeLabel = (release.mode == UpdateManager::UpdateMode::PortableZip)
            ? g_Loc.Get(L"Update_ModePortable", L"Portable ZIP")
            : g_Loc.Get(L"Update_ModeInstaller", L"MSI Installer");
        if (release.downloadUrl.empty())
        {
            UpdateAvailableDescText().Text(g_Loc.Get(L"Update_StatusNoAsset", L"No matching package was found for this platform. You can download it from GitHub."));
            DownloadInstallUpdateButton().Visibility(Visibility::Collapsed);
        }
        else
        {
            std::wstring descTmpl = g_Loc.Get(L"Update_StatusAvailableDesc", L"A newer version is ready to download from GitHub Releases (%s).");
            UpdateAvailableDescText().Text(LocalizationManager::Format(descTmpl, { modeLabel }));
            DownloadInstallUpdateButton().Visibility(Visibility::Visible);
        }

        if (!release.releaseNotes.empty())
        {
            RenderMarkdownReleaseNotes(UpdateReleaseNotesPanel(), release.releaseNotes);
            UpdateReleaseNotesContainer().Visibility(Visibility::Visible);
        }
        else
        {
            UpdateReleaseNotesPanel().Children().Clear();
            UpdateReleaseNotesContainer().Visibility(Visibility::Collapsed);
        }

        if (UpdateManager::IsUpdateDownloadInProgress())
        {
            m_updateDownloadInProgress = true;
            UpdateDownloadProgressBar().Visibility(Visibility::Visible);
            UpdateDownloadProgressBar().IsIndeterminate(true);
            DownloadInstallUpdateButton().IsEnabled(false);
            CheckUpdatesButton().IsEnabled(false);
            SkipUpdateButton().IsEnabled(false);
            DownloadInstallUpdateButtonText().Text(g_Loc.Get(L"Update_StatusApplying", L"Preparing update and restarting ClickBrightness..."));
        }
        else
        {
            UpdateDownloadProgressBar().Visibility(Visibility::Collapsed);
            UpdateDownloadProgressBar().IsIndeterminate(false);
            UpdateDownloadProgressBar().Value(0);
            DownloadInstallUpdateButton().IsEnabled(true);
            SkipUpdateButton().IsEnabled(true);
            DownloadInstallUpdateButtonText().Text(g_Loc.Get(L"Update_BtnDownloadInstall", L"Download & Install"));
        }
        UpdateAvailableCard().Visibility(Visibility::Visible);
    }

    void SettingsWindow::StartUpdateCheck(bool userInitiated)
    {
        if (m_updateCheckInProgress || m_updateDownloadInProgress || UpdateManager::IsUpdateDownloadInProgress()) return;
        m_updateCheckInProgress = true;

        CheckUpdatesButton().IsEnabled(false);
        CheckUpdatesButtonText().Text(g_Loc.Get(L"Update_BtnChecking", L"Checking..."));
        if (userInitiated)
        {
            UpdateStatusInfoBar().Severity(InfoBarSeverity::Informational);
            UpdateStatusInfoBar().Title(g_Loc.Get(L"Update_CheckTitle", L"Software Updates"));
            UpdateStatusInfoBar().Message(g_Loc.Get(L"Update_StatusChecking", L"Checking GitHub Releases for updates..."));
            UpdateStatusInfoBar().Margin({ 0, 0, 0, 4 });
            UpdateStatusInfoBar().IsOpen(true);
        }

        auto dispatcher = DispatcherQueue();
        if (!dispatcher)
        {
            m_updateCheckInProgress = false;
            CheckUpdatesButton().IsEnabled(true);
            CheckUpdatesButtonText().Text(g_Loc.Get(L"Update_BtnCheck", L"Check for updates"));
            return;
        }
        auto weakThis = get_weak();
        UpdateManager::CheckForUpdatesAsync([weakThis, dispatcher, userInitiated](UpdateManager::CheckResult res)
        {
            dispatcher.TryEnqueue([weakThis, res = std::move(res), userInitiated]()
            {
                auto strong = weakThis.get();
                if (!strong) return;
                strong->m_updateCheckInProgress = false;
                if (strong->m_isAppExiting || strong->m_isClosing) return;

                strong->CheckUpdatesButton().IsEnabled(true);
                strong->CheckUpdatesButtonText().Text(g_Loc.Get(L"Update_BtnCheck", L"Check for updates"));

                if (res.status == UpdateManager::CheckStatus::UpdateAvailable)
                {
                    g_Settings.lastUpdateCheckUnix = UpdateManager::GetCurrentUnixTime();
                    g_Settings.Save();
                    UpdateManager::SetPendingBackgroundUpdate(res.release);
                    strong->UpdateStatusInfoBar().IsOpen(false);
                    strong->UpdateStatusInfoBar().Margin({ 0, 0, 0, 0 });
                    strong->ShowUpdateAvailableUI(res.release);
                }
                else if (res.status == UpdateManager::CheckStatus::UpToDate)
                {
                    g_Settings.lastUpdateCheckUnix = UpdateManager::GetCurrentUnixTime();
                    g_Settings.Save();
                    UpdateManager::ClearPendingBackgroundUpdate();
                    strong->m_hasAvailableUpdate = false;
                    strong->UpdateAvailableCard().Visibility(Visibility::Collapsed);
                    if (userInitiated)
                    {
                        std::wstring tmpl = g_Loc.Get(L"Update_StatusUpToDate", L"ClickBrightness is up to date (v%s).");
                        std::wstring curVer = UpdateManager::GetEffectiveCurrentVersion();
                        strong->UpdateStatusInfoBar().Severity(InfoBarSeverity::Success);
                        strong->UpdateStatusInfoBar().Title(g_Loc.Get(L"Update_CheckTitle", L"Software Updates"));
                        strong->UpdateStatusInfoBar().Message(LocalizationManager::Format(tmpl, { curVer }));
                        strong->UpdateStatusInfoBar().Margin({ 0, 0, 0, 4 });
                        strong->UpdateStatusInfoBar().IsOpen(true);
                    }
                }
                else if (res.status == UpdateManager::CheckStatus::RateLimited)
                {
                    if (userInitiated)
                    {
                        strong->UpdateStatusInfoBar().Severity(InfoBarSeverity::Warning);
                        strong->UpdateStatusInfoBar().Title(g_Loc.Get(L"Update_StatusErrorTitle", L"Update check failed"));
                        strong->UpdateStatusInfoBar().Message(g_Loc.Get(L"Update_StatusRateLimited", L"GitHub API rate limit reached. Please try again later."));
                        strong->UpdateStatusInfoBar().Margin({ 0, 0, 0, 4 });
                        strong->UpdateStatusInfoBar().IsOpen(true);
                    }
                }
                else
                {
                    if (userInitiated)
                    {
                        strong->UpdateStatusInfoBar().Severity(InfoBarSeverity::Error);
                        strong->UpdateStatusInfoBar().Title(g_Loc.Get(L"Update_StatusErrorTitle", L"Update check failed"));
                        strong->UpdateStatusInfoBar().Message(res.errorMessage);
                        strong->UpdateStatusInfoBar().Margin({ 0, 0, 0, 4 });
                        strong->UpdateStatusInfoBar().IsOpen(true);
                    }
                }
            });
        });
    }

    void SettingsWindow::OnUpdateDownloadFailed(const std::wstring& errorMessage)
    {
        m_updateDownloadInProgress = false;
        if (m_isAppExiting || m_isClosing) return;
        UpdateDownloadProgressBar().IsIndeterminate(false);
        UpdateDownloadProgressBar().Visibility(Visibility::Collapsed);
        DownloadInstallUpdateButton().IsEnabled(true);
        CheckUpdatesButton().IsEnabled(true);
        SkipUpdateButton().IsEnabled(true);
        DownloadInstallUpdateButtonText().Text(g_Loc.Get(L"Update_BtnDownloadInstall", L"Download & Install"));
        UpdateStatusInfoBar().Severity(InfoBarSeverity::Error);
        UpdateStatusInfoBar().Title(g_Loc.Get(L"Update_StatusErrorTitle", L"Update check failed"));
        UpdateStatusInfoBar().Message(errorMessage);
        UpdateStatusInfoBar().Margin({ 0, 0, 0, 4 });
        UpdateStatusInfoBar().IsOpen(true);
    }

    void SettingsWindow::StartUpdateDownloadAndInstall()
    {
        if (!m_hasAvailableUpdate || m_updateDownloadInProgress || m_availableUpdate.downloadUrl.empty()) return;
        if (!UpdateManager::TryBeginUpdateDownload())
        {
            ShowUpdateAvailableUI(m_availableUpdate);
            return;
        }
        m_updateDownloadInProgress = true;

        DownloadInstallUpdateButton().IsEnabled(false);
        CheckUpdatesButton().IsEnabled(false);
        SkipUpdateButton().IsEnabled(false);
        UpdateDownloadProgressBar().Visibility(Visibility::Visible);
        UpdateDownloadProgressBar().IsIndeterminate(false);
        UpdateDownloadProgressBar().Value(0);

        UpdateManager::ReleaseInfo releaseCopy = m_availableUpdate;
        auto dispatcher = DispatcherQueue();
        if (!dispatcher)
        {
            UpdateManager::EndUpdateDownload();
            m_updateDownloadInProgress = false;
            UpdateDownloadProgressBar().Visibility(Visibility::Collapsed);
            DownloadInstallUpdateButton().IsEnabled(true);
            CheckUpdatesButton().IsEnabled(true);
            SkipUpdateButton().IsEnabled(true);
            return;
        }
        auto weakThis = get_weak();
        auto exitingFlag = m_isAppExitingFlag;
        auto lastPct = std::make_shared<int>(-1);

        std::thread([weakThis, exitingFlag, dispatcher, releaseCopy, lastPct]()
        {
            struct DownloadGuard
            {
                bool active = true;
                ~DownloadGuard()
                {
                    if (active) UpdateManager::EndUpdateDownload();
                }
            } downloadGuard;

            auto isExiting = [&]() -> bool
            {
                return exitingFlag && exitingFlag->load(std::memory_order_acquire);
            };

            try
            {
                auto dl = UpdateManager::DownloadReleaseSync(releaseCopy, [exitingFlag, dispatcher, weakThis, lastPct](uint64_t downloaded, uint64_t total) -> bool
                {
                    if (exitingFlag && exitingFlag->load(std::memory_order_acquire))
                    {
                        return false;
                    }
                    if (total > 0)
                    {
                        int pct = static_cast<int>((downloaded * 100ULL) / total);
                        if (pct > 100) pct = 100;
                        if (pct != *lastPct)
                        {
                            *lastPct = pct;
                            dispatcher.TryEnqueue([weakThis, pct]()
                            {
                                auto strong = weakThis.get();
                                if (!strong || strong->m_isAppExiting || strong->m_isClosing) return;
                                strong->UpdateDownloadProgressBar().IsIndeterminate(false);
                                strong->UpdateDownloadProgressBar().Value(static_cast<double>(pct));
                                std::wstring tmpl = g_Loc.Get(L"Update_StatusDownloading", L"Downloading update... %d%%");
                                strong->DownloadInstallUpdateButtonText().Text(LocalizationManager::Format(tmpl, { std::to_wstring(pct) }));
                            });
                        }
                    }
                    return true;
                });

                auto cleanupDownloadedFile = [&dl]()
                {
                    if (!dl.filePath.empty())
                    {
                        std::error_code cleanEc;
                        std::filesystem::path downloaded(dl.filePath);
                        std::filesystem::remove(downloaded, cleanEc);
                        auto parentDir = downloaded.parent_path();
                        if (!parentDir.empty() &&
                            std::filesystem::exists(parentDir, cleanEc) &&
                            std::filesystem::is_empty(parentDir, cleanEc))
                        {
                            std::filesystem::remove(parentDir, cleanEc);
                        }
                    }
                };

                if (isExiting())
                {
                    cleanupDownloadedFile();
                    return;
                }

                if (!dl.success)
                {
                    downloadGuard.active = false;
                    UpdateManager::EndUpdateDownload();
                    dispatcher.TryEnqueue([weakThis, err = dl.errorMessage]()
                    {
                        if (auto strong = weakThis.get())
                        {
                            strong->m_updateDownloadInProgress = false;
                        }
                        if (s_settingsWindow)
                        {
                            auto active = winrt::get_self<winrt::ClickBrightness::implementation::SettingsWindow>(s_settingsWindow);
                            if (active && !active->m_isAppExiting && !active->m_isClosing)
                            {
                                active->OnUpdateDownloadFailed(err);
                            }
                        }
                    });
                    return;
                }

                if (isExiting())
                {
                    cleanupDownloadedFile();
                    return;
                }

                dispatcher.TryEnqueue([weakThis]()
                {
                    auto strong = weakThis.get();
                    if (!strong || strong->m_isAppExiting || strong->m_isClosing) return;
                    strong->UpdateDownloadProgressBar().IsIndeterminate(true);
                    strong->DownloadInstallUpdateButtonText().Text(g_Loc.Get(L"Update_StatusApplying", L"Preparing update and restarting ClickBrightness..."));
                });

                auto installRes = UpdateManager::ApplyUpdateSync(releaseCopy, dl.filePath, isExiting);
                downloadGuard.active = false;
                UpdateManager::EndUpdateDownload();
                dispatcher.TryEnqueue([weakThis, exitingFlag, installRes = std::move(installRes)]()
                {
                    if (auto strong = weakThis.get())
                    {
                        strong->m_updateDownloadInProgress = false;
                    }
                    if (installRes.success && installRes.shouldExitApp)
                    {
                        // The updater helper script is already running; exit even if the Settings window closed
                        // so the script does not wait forever on this PID.
                        if (!(exitingFlag && exitingFlag->load(std::memory_order_acquire)))
                        {
                            ExitApp();
                        }
                        return;
                    }
                    if (s_settingsWindow)
                    {
                        auto active = winrt::get_self<winrt::ClickBrightness::implementation::SettingsWindow>(s_settingsWindow);
                        if (active && !active->m_isAppExiting && !active->m_isClosing)
                        {
                            active->OnUpdateDownloadFailed(installRes.errorMessage);
                            return;
                        }
                    }
                    if (!(exitingFlag && exitingFlag->load(std::memory_order_acquire)))
                    {
                        g_TrayIcon.ShowBalloonNotification(
                            g_Loc.Get(L"Update_StatusErrorTitle", L"Update check failed"),
                            installRes.errorMessage);
                    }
                });
            }
            catch (...)
            {
                downloadGuard.active = false;
                UpdateManager::EndUpdateDownload();
                dispatcher.TryEnqueue([weakThis, exitingFlag]()
                {
                    if (auto strong = weakThis.get())
                    {
                        strong->m_updateDownloadInProgress = false;
                    }
                    std::wstring err = L"Unexpected error while installing update.";
                    if (s_settingsWindow)
                    {
                        auto active = winrt::get_self<winrt::ClickBrightness::implementation::SettingsWindow>(s_settingsWindow);
                        if (active && !active->m_isAppExiting && !active->m_isClosing)
                        {
                            active->OnUpdateDownloadFailed(err);
                            return;
                        }
                    }
                    if (!(exitingFlag && exitingFlag->load(std::memory_order_acquire)))
                    {
                        g_TrayIcon.ShowBalloonNotification(
                            g_Loc.Get(L"Update_StatusErrorTitle", L"Update check failed"),
                            err);
                    }
                });
            }
        }).detach();
    }

    void SettingsWindow::ShowWindow()
    {
        LoadSettingsToUI();
        ApplyTheme();
        PopulateMonitorsInfo();

        if (m_windowPresenter && m_windowPresenter.State() == Microsoft::UI::Windowing::OverlappedPresenterState::Minimized)
        {
            m_windowPresenter.Restore();
        }
        if (m_appWindow && !m_appWindow.IsVisible())
        {
            m_appWindow.Show();
        }
        this->Activate();
        if (m_hwnd)
        {
            SetForegroundWindow(m_hwnd);
        }
    }

    void SettingsWindow::HideWindow()
    {
        StopCapture(false);
        FlushPendingSave();
        if (m_scheduleTimelineTimer) m_scheduleTimelineTimer.Stop();
        if (m_appWindow)
        {
            m_appWindow.Hide();
        }
    }

    void SettingsWindow::PopulateMonitorsInfo(bool preserveUnsavedConfig)
    {
        bool isRemote = g_MonitorManager.IsRemoteSession();
        bool isSafeMode = g_MonitorManager.IsDdcSafeModeActive();
        bool driverOk = g_MonitorManager.IsDriverAvailable();
        if (isRemote)
        {
            HardwareStatusInfoBar().IsOpen(true);
            HardwareStatusInfoBar().Severity(winrt::Microsoft::UI::Xaml::Controls::InfoBarSeverity::Warning);
            HardwareStatusInfoBar().Title(g_Loc.Get(L"Status_Rdp_Title", L"Brightness Control Disabled"));
            HardwareStatusInfoBar().Message(g_Loc.Get(L"Status_Rdp_Msg", L"Brightness control is disabled while connected via Remote Desktop (RDP)."));
            MonitorsSummaryText().Text(g_Loc.Get(L"Status_Summary_Rdp", L"Brightness control disabled during Remote Desktop session."));
        }
        else if (isSafeMode)
        {
            HardwareStatusInfoBar().IsOpen(true);
            HardwareStatusInfoBar().Severity(winrt::Microsoft::UI::Xaml::Controls::InfoBarSeverity::Warning);
            HardwareStatusInfoBar().Title(g_Loc.Get(L"Status_SafeMode_Title", L"DDC/CI Safe Mode Active"));
            HardwareStatusInfoBar().Message(g_Loc.Get(L"Status_SafeMode_Msg", L"External monitor probing was paused after an unexpected exit during detection. Click Re-detect to retry."));
            MonitorsSummaryText().Text(g_Loc.Get(L"Status_Summary_SafeMode", L"DDC/CI probing paused (safe mode). Click Re-detect to re-enable."));
        }
        else if (driverOk)
        {
            HardwareStatusInfoBar().IsOpen(false);
            MonitorsSummaryText().Text(g_Loc.Get(L"Status_Summary_Ready", L"DDC/CI driver active. Hardware brightness control enabled."));
        }
        else
        {
            HardwareStatusInfoBar().IsOpen(true);
            HardwareStatusInfoBar().Severity(winrt::Microsoft::UI::Xaml::Controls::InfoBarSeverity::Warning);
            HardwareStatusInfoBar().Title(g_Loc.Get(L"Status_Offline_Title", L"DDC/CI Driver Offline"));
            HardwareStatusInfoBar().Message(g_Loc.Get(L"Status_Offline_Msg", L"No DDC/CI compatible monitor answered, or driver is still initializing."));
            MonitorsSummaryText().Text(g_Loc.Get(L"Status_Summary_Offline", L"DDC/CI communication unavailable. Using fallback state."));
        }
        PopulateMonitorsSelectionList(preserveUnsavedConfig);
    }

    void SettingsWindow::PopulateLanguageList()
    {
        bool prevUpdating = m_isUpdatingUI;
        m_isUpdatingUI = true;

        auto langs = g_Loc.GetAvailableLanguages();
        auto items = winrt::single_threaded_observable_vector<winrt::hstring>();
        int selectedIndex = 0;
        for (size_t i = 0; i < langs.size(); ++i)
        {
            std::wstring display = langs[i].displayName;
            if (langs[i].code == L"default")
            {
                display = g_Loc.Get(L"Lang_WindowsDefault", L"Follow Windows");
                std::wstring winLang = g_Loc.GetWindowsDisplayLanguage();
                if (!winLang.empty())
                {
                    display += L" (" + winLang + L")";
                }
            }
            items.Append(winrt::hstring(display));
            if (_wcsicmp(langs[i].code.c_str(), g_Settings.language.c_str()) == 0)
            {
                selectedIndex = static_cast<int>(i);
            }
        }

        LanguageComboBox().ItemsSource(items);
        LanguageComboBox().SelectedIndex(selectedIndex);
        m_isUpdatingUI = prevUpdating;
    }

    void SettingsWindow::PopulateMonitorsSelectionList(bool preserveUnsavedConfig)
    {
        bool prevUpdating = m_isUpdatingUI;
        m_isUpdatingUI = true;

        auto monitors = g_MonitorManager.GetMonitors();
        m_cachedMonitorIds.clear();
        MainMonitorComboBox().Items().Clear();
        ConfigMonitorComboBox().Items().Clear();

        if (monitors.empty())
        {
            m_selectedConfigMonitorId.clear();
            m_isUpdatingUI = prevUpdating;
            UpdateMonitorsSelectionUI();
            return;
        }

        const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
        {
            std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
            if (g_Settings.mainMonitorId.empty())
            {
                g_Settings.mainMonitorId = effMainId.empty() ? monitors[0].id : effMainId;
            }
        }

        if (m_selectedConfigMonitorId.empty())
        {
            m_selectedConfigMonitorId = effMainId;
        }
        int displayIndex = 1;
        int mainIdx = 0;
        int configIdx = 0;
        bool configFound = false;

        for (const auto& mon : monitors)
        {
            m_cachedMonitorIds.push_back(mon.id);
            std::wstring monName = !mon.friendlyName.empty() ? mon.friendlyName : mon.description;
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                auto& cfg = g_Settings.GetOrCreateMonitorConfig(mon.id, monName);
                if (cfg.customName.empty())
                {
                    cfg.customName = AppSettings::SanitizeMonitorName(monName, 20);
                }
            }

            std::wstring dispNum = std::to_wstring(displayIndex);
            std::wstring fmt = g_Loc.Get(L"Monitors_DisplayFormat", L"Display %s: %s");
            std::wstring label = LocalizationManager::Format(fmt, { dispNum, monName });
            if (mon.isInternal)
            {
                label += L" (" + g_Loc.Get(L"InternalBadge", L"Internal") + L")";
            }
            if (mon.isPoweredOff)
            {
                label += L" (" + g_Loc.Get(L"Common_Off", L"Off") + L")";
            }
            else if (mon.isPrimary)
            {
                label += L" (" + g_Loc.Get(L"PrimaryBadge", L"Primary") + L")";
            }

            MainMonitorComboBox().Items().Append(box_value(label));
            ConfigMonitorComboBox().Items().Append(box_value(label));

            if (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0)
            {
                mainIdx = displayIndex - 1;
            }
            if (_wcsicmp(mon.id.c_str(), m_selectedConfigMonitorId.c_str()) == 0)
            {
                configIdx = displayIndex - 1;
                configFound = true;
            }

            displayIndex++;
        }

        if (!configFound)
        {
            m_selectedConfigMonitorId = effMainId;
            configIdx = mainIdx;
        }

        MainMonitorComboBox().SelectedIndex(mainIdx);
        ConfigMonitorComboBox().SelectedIndex(configIdx);

        m_isUpdatingUI = prevUpdating;
        UpdateMonitorsSelectionUI();
        if (!preserveUnsavedConfig || !configFound)
        {
            LoadMonitorConfigToUI();
        }
    }

    void SettingsWindow::UpdateMonitorsSelectionUI()
    {
        bool prevUpdating = m_isUpdatingUI;
        m_isUpdatingUI = true;

        ShowSeparateInMultiFlyoutToggle().IsOn(g_Settings.showSeparateInMultiFlyout);
        ShowSeparateInMultiFlyoutStatusText().Text(g_Settings.showSeparateInMultiFlyout ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        DisableTurnedOffControlToggle().IsOn(g_Settings.disableTurnedOffControl);
        DisableTurnedOffControlStatusText().Text(g_Settings.disableTurnedOffControl ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        m_isUpdatingUI = prevUpdating;
    }

    void SettingsWindow::SaveCurrentMonitorConfigFromUI()
    {
        if (m_selectedConfigMonitorId.empty()) return;
        const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
        if (!g_Settings.FindMonitorConfig(m_selectedConfigMonitorId)) return;
        auto& cfg = g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId);
        int savedCachedBrightness = cfg.cachedBrightness;
        int savedPreBatteryBrightness = cfg.preBatteryBrightness;
        int savedPreEnergySaverBrightness = cfg.preEnergySaverBrightness;
        bool isMain = (effMainId.empty() ||
                       _wcsicmp(m_selectedConfigMonitorId.c_str(), effMainId.c_str()) == 0);
        if (!isMain && cfg.controlMode == 0)
        {
            // Non-main Sync monitors borrow hotkeys, tray wheel, middle-click, and flyout scroll from Main;
            // preserve their own stored values so editing Sync-mode appearance/schedule never copies Main's controls.
            MonitorControlConfig preserved = cfg;
            g_Settings.CopyCustomizationToMonitor(cfg);
            cfg.hotkeyAdjustEnabled = preserved.hotkeyAdjustEnabled;
            cfg.hotkeyAdjustShowOsd = preserved.hotkeyAdjustShowOsd;
            cfg.hotkeyUpMods = preserved.hotkeyUpMods;
            cfg.hotkeyUpKey = preserved.hotkeyUpKey;
            cfg.hotkeyDownMods = preserved.hotkeyDownMods;
            cfg.hotkeyDownKey = preserved.hotkeyDownKey;
            cfg.hotkeyPresetsEnabled = preserved.hotkeyPresetsEnabled;
            cfg.hotkeyPresetsShowOsd = preserved.hotkeyPresetsShowOsd;
            cfg.hotkeyPreset1Mods = preserved.hotkeyPreset1Mods;
            cfg.hotkeyPreset1Key = preserved.hotkeyPreset1Key;
            cfg.hotkeyPreset1Brightness = preserved.hotkeyPreset1Brightness;
            cfg.hotkeyPreset2Mods = preserved.hotkeyPreset2Mods;
            cfg.hotkeyPreset2Key = preserved.hotkeyPreset2Key;
            cfg.hotkeyPreset2Brightness = preserved.hotkeyPreset2Brightness;
            cfg.hotkeyPresetToggleEnabled = preserved.hotkeyPresetToggleEnabled;
            cfg.hotkeyPresetToggleShowOsd = preserved.hotkeyPresetToggleShowOsd;
            cfg.hotkeyPresetToggleMods = preserved.hotkeyPresetToggleMods;
            cfg.hotkeyPresetToggleKey = preserved.hotkeyPresetToggleKey;
            cfg.hotkeyPresetToggle1Brightness = preserved.hotkeyPresetToggle1Brightness;
            cfg.hotkeyPresetToggle2Brightness = preserved.hotkeyPresetToggle2Brightness;
            cfg.hotkeyStep = preserved.hotkeyStep;
            cfg.trayWheelEnabled = preserved.trayWheelEnabled;
            cfg.trayWheelStep = preserved.trayWheelStep;
            cfg.trayWheelShowOsd = preserved.trayWheelShowOsd;
            cfg.trayMainWheelEnabled = preserved.trayMainWheelEnabled;
            cfg.trayMainWheelKey = preserved.trayMainWheelKey;
            cfg.trayMainWheelMods = preserved.trayMainWheelMods;
            cfg.trayMainWheelStep = preserved.trayMainWheelStep;
            cfg.trayMainWheelShowOsd = preserved.trayMainWheelShowOsd;
            cfg.trayMiddleClickEnabled = preserved.trayMiddleClickEnabled;
            cfg.trayMiddleClickShowOsd = preserved.trayMiddleClickShowOsd;
            cfg.trayMiddleClickBrightness = preserved.trayMiddleClickBrightness;
            cfg.flyoutScrollEnabled = preserved.flyoutScrollEnabled;
            cfg.flyoutScrollStep = preserved.flyoutScrollStep;
        }
        else
        {
            g_Settings.CopyCustomizationToMonitor(cfg);
        }
        cfg.cachedBrightness = savedCachedBrightness;
        cfg.preBatteryBrightness = savedPreBatteryBrightness;
        cfg.preEnergySaverBrightness = savedPreEnergySaverBrightness;
    }

    void SettingsWindow::OpenMonitorsSubpage(const std::wstring& subpageTag)
    {
        std::wstring prevSubpage = m_currentMonitorsSubpage;
        m_currentMonitorsSubpage = subpageTag;

        if (m_currentMonitorsSubpage != L"Schedule_Location")
        {
            m_scheduleLocationReturnSubpage.clear();
        }
        if (m_currentMonitorsSubpage != L"Schedule_Levels")
        {
            m_scheduleLevelsReturnSubpage.clear();
        }
        if (m_currentMonitorsSubpage != L"Schedule_EnergyLevels")
        {
            m_scheduleEnergyLevelsReturnSubpage.clear();
        }

        std::optional<MonitorControlConfig> cfg = g_Settings.FindMonitorConfig(m_selectedConfigMonitorId);
        const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
        bool isMain = (_wcsicmp(m_selectedConfigMonitorId.c_str(), effMainId.c_str()) == 0);
        bool isSyncNonMain = (!isMain && (!cfg || cfg->controlMode == 0));

        bool isScheduleSub = (m_currentMonitorsSubpage.rfind(L"Schedule_", 0) == 0);
        if ((m_currentMonitorsSubpage == L"Shortcuts" || m_currentMonitorsSubpage == L"Schedule" || isScheduleSub) && isSyncNonMain)
        {
            m_currentMonitorsSubpage.clear();
            isScheduleSub = false;
        }

        SetBackButtonUsable(!m_currentMonitorsSubpage.empty());

        auto hostChildren = MonitorsViewHost().Children();
        bool prevWasMonitorSub = !prevSubpage.empty();
        bool curIsMonitorSub = !m_currentMonitorsSubpage.empty();
        bool viewChanged = (prevWasMonitorSub != curIsMonitorSub) || hostChildren.Size() != 1;

        if (m_currentMonitorsSubpage.empty())
        {
            if (!prevSubpage.empty())
            {
                // Returning from a submenu: slide left-to-right
                MonitorsViewTransition().FromHorizontalOffset(-40);
                MonitorsViewTransition().FromVerticalOffset(0);
            }
            else
            {
                // Entering Monitors from top-level NavigationView: slide bottom-to-top
                MonitorsViewTransition().FromHorizontalOffset(0);
                MonitorsViewTransition().FromVerticalOffset(20);
            }
            if (viewChanged)
            {
                hostChildren.Clear();
                m_monitorsMainView.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
                hostChildren.Append(m_monitorsMainView);
                SettingsScrollViewer().ChangeView(nullptr, 0.0, nullptr, true);
            }
            return;
        }

        bool returningToSchedule = (m_currentMonitorsSubpage == L"Schedule" && prevSubpage.rfind(L"Schedule_", 0) == 0);
        MonitorsViewTransition().FromHorizontalOffset(40);
        MonitorsViewTransition().FromVerticalOffset(0);

        std::wstring dispLabel = (cfg && !cfg->customName.empty()) ? cfg->customName : m_selectedConfigMonitorId;
        MonitorsBreadcrumbTargetText().Text(dispLabel);

        bool showBrightness = (m_currentMonitorsSubpage == L"Brightness");
        bool showShortcuts = (m_currentMonitorsSubpage == L"Shortcuts" && !isSyncNonMain);
        bool showOsd = (m_currentMonitorsSubpage == L"OSD");
        bool showTray = (m_currentMonitorsSubpage == L"Tray");
        bool showFlyout = (m_currentMonitorsSubpage == L"Flyout");
        bool showScheduleMenu = (m_currentMonitorsSubpage == L"Schedule" && !isSyncNonMain);
        bool showScheduleTime = (m_currentMonitorsSubpage == L"Schedule_Time" && !isSyncNonMain);
        bool showScheduleLevels = (m_currentMonitorsSubpage == L"Schedule_Levels" && !isSyncNonMain);
        bool showScheduleEnergyLevels = (m_currentMonitorsSubpage == L"Schedule_EnergyLevels" && !isSyncNonMain);
        bool showScheduleBattery = (m_currentMonitorsSubpage == L"Schedule_Battery" && !isSyncNonMain);
        bool showScheduleEnergySaver = (m_currentMonitorsSubpage == L"Schedule_EnergySaver" && !isSyncNonMain);
        bool showScheduleLocation = (m_currentMonitorsSubpage == L"Schedule_Location" && !isSyncNonMain);
        bool showScheduleAny = showScheduleMenu || showScheduleTime || showScheduleLevels || showScheduleEnergyLevels || showScheduleBattery || showScheduleEnergySaver || showScheduleLocation;

        auto crumbs = winrt::single_threaded_observable_vector<winrt::Windows::Foundation::IInspectable>();
        crumbs.Append(winrt::box_value(g_Loc.Get(L"Nav_Monitors", L"Monitors")));
        if (isScheduleSub)
        {
            crumbs.Append(winrt::box_value(g_Loc.Get(L"Nav_Schedule", L"Schedule")));
        }

        std::wstring currentCrumb;
        if (showBrightness) currentCrumb = g_Loc.Get(L"Nav_Brightness", L"Brightness");
        else if (showShortcuts) currentCrumb = g_Loc.Get(L"Nav_Shortcuts", L"Shortcuts");
        else if (showOsd) currentCrumb = g_Loc.Get(L"Nav_OSD", L"On-Screen Display");
        else if (showTray) currentCrumb = g_Loc.Get(L"Nav_Tray", L"System Tray");
        else if (showFlyout) currentCrumb = g_Loc.Get(L"Nav_FlyoutSlider", L"Flyout Slider");
        else if (showScheduleMenu) currentCrumb = g_Loc.Get(L"Nav_Schedule", L"Schedule");
        else if (showScheduleTime) currentCrumb = g_Loc.Get(L"Opt_ScheduleMode", L"Automatic Schedule");
        else if (showScheduleLevels) currentCrumb = g_Loc.Get(L"ScheduleLevelsSubcard_Title", L"Schedule Mode & Levels");
        else if (showScheduleEnergyLevels) currentCrumb = g_Loc.Get(L"ScheduleEnergyLevelsSubcard_Title", L"Schedule Mode & Levels on Energy Saver");
        else if (showScheduleBattery) currentCrumb = g_Loc.Get(L"ScheduleBatterySubcard_Title", L"On Battery (DC)");
        else if (showScheduleEnergySaver) currentCrumb = g_Loc.Get(L"ScheduleEnergySaverSubcard_Title", L"Energy Saver");
        else if (showScheduleLocation) currentCrumb = g_Loc.Get(L"ScheduleLocationSubcard_Title", L"Solar & Location");
        if (!currentCrumb.empty())
        {
            crumbs.Append(winrt::box_value(currentCrumb));
        }
        MonitorsBreadcrumbBar().ItemsSource(crumbs);

        BrightnessCustomSection().Visibility(showBrightness ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ShortcutsCustomSection().Visibility(showShortcuts ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        OsdAccentCustomSection().Visibility(showOsd ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayAppearanceCustomSection().Visibility(showTray ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayPctHideItem().Visibility(isMain ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible);
        TrayPctHideItem().IsEnabled(!isMain);
        TrayWheelCustomSection().Visibility((showTray && !isSyncNonMain) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        FlyoutBehaviorCustomSection().Visibility((showFlyout && !isSyncNonMain) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        FlyoutAccentCustomSection().Visibility(showFlyout ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleCustomSection().Visibility(showScheduleAny ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        if (showScheduleAny)
        {
            winrt::Microsoft::UI::Xaml::Controls::StackPanel targetScheduleView{ nullptr };
            if (showScheduleMenu) targetScheduleView = m_scheduleMenuView;
            else if (showScheduleTime) targetScheduleView = m_scheduleTimeView;
            else if (showScheduleLevels) targetScheduleView = m_scheduleLevelsView;
            else if (showScheduleEnergyLevels) targetScheduleView = m_scheduleEnergyLevelsView;
            else if (showScheduleLocation) targetScheduleView = m_scheduleLocationView;
            else if (showScheduleBattery) targetScheduleView = m_scheduleBatteryView;
            else if (showScheduleEnergySaver) targetScheduleView = m_scheduleEnergySaverView;

            if (targetScheduleView)
            {
                auto schedChildren = ScheduleViewHost().Children();
                bool alreadyShowing = (schedChildren.Size() == 1 && schedChildren.GetAt(0) == targetScheduleView);
                if (!alreadyShowing)
                {
                    ScheduleViewTransition().FromHorizontalOffset(returningToSchedule ? -40 : 40);
                    ScheduleViewTransition().FromVerticalOffset(0);
                    schedChildren.Clear();
                    targetScheduleView.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
                    schedChildren.Append(targetScheduleView);
                    SettingsScrollViewer().ChangeView(nullptr, 0.0, nullptr, true);
                }
            }
        }

        if (viewChanged)
        {
            hostChildren.Clear();
            m_monitorsSubpageView.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
            hostChildren.Append(m_monitorsSubpageView);
            SettingsScrollViewer().ChangeView(nullptr, 0.0, nullptr, true);
        }
    }

    void SettingsWindow::OpenTimingsSubpage(const std::wstring& subpageTag)
    {
        std::wstring prevSubpage = m_currentTimingsSubpage;
        m_currentTimingsSubpage = subpageTag;

        SetBackButtonUsable(!m_currentTimingsSubpage.empty());

        auto hostChildren = TimingsViewHost().Children();
        bool viewChanged = (prevSubpage.empty() != m_currentTimingsSubpage.empty()) ||
                           (!m_currentTimingsSubpage.empty() && prevSubpage != m_currentTimingsSubpage) ||
                           hostChildren.Size() != 1;

        if (m_currentTimingsSubpage.empty())
        {
            if (!prevSubpage.empty())
            {
                TimingsViewTransition().FromHorizontalOffset(-40);
                TimingsViewTransition().FromVerticalOffset(0);
            }
            else
            {
                TimingsViewTransition().FromHorizontalOffset(0);
                TimingsViewTransition().FromVerticalOffset(20);
            }
            if (viewChanged)
            {
                hostChildren.Clear();
                m_timingsMainView.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
                hostChildren.Append(m_timingsMainView);
                SettingsScrollViewer().ChangeView(nullptr, 0.0, nullptr, true);
            }
            return;
        }

        TimingsViewTransition().FromHorizontalOffset(40);
        TimingsViewTransition().FromVerticalOffset(0);

        bool showShortcuts = (m_currentTimingsSubpage == L"Shortcuts");
        bool showOsd = (m_currentTimingsSubpage == L"OSD");
        bool showTray = (m_currentTimingsSubpage == L"Tray");
        bool showFlyout = (m_currentTimingsSubpage == L"Flyout");

        auto crumbs = winrt::single_threaded_observable_vector<winrt::Windows::Foundation::IInspectable>();
        crumbs.Append(winrt::box_value(g_Loc.Get(L"Nav_Timings", L"Timings & Global")));
        std::wstring currentCrumb;
        if (showShortcuts) currentCrumb = g_Loc.Get(L"Nav_Shortcuts", L"Shortcuts");
        else if (showOsd) currentCrumb = g_Loc.Get(L"Nav_OSD", L"On-Screen Display");
        else if (showTray) currentCrumb = g_Loc.Get(L"Nav_Tray", L"System Tray");
        else if (showFlyout) currentCrumb = g_Loc.Get(L"Nav_FlyoutSlider", L"Flyout Slider");
        if (!currentCrumb.empty())
        {
            crumbs.Append(winrt::box_value(currentCrumb));
        }
        TimingsBreadcrumbBar().ItemsSource(crumbs);

        TimingsShortcutsSection().Visibility(showShortcuts ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TimingsOsdSection().Visibility(showOsd ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TimingsTraySection().Visibility(showTray ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TimingsFlyoutSection().Visibility(showFlyout ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);

        if (viewChanged)
        {
            hostChildren.Clear();
            m_timingsSubpageView.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
            hostChildren.Append(m_timingsSubpageView);
            SettingsScrollViewer().ChangeView(nullptr, 0.0, nullptr, true);
        }
    }

    void SettingsWindow::LoadMonitorConfigToUI()
    {
        bool prevUpdating = m_isUpdatingUI;
        m_isUpdatingUI = true;

        const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
        std::optional<MonitorControlConfig> cfg = g_Settings.FindMonitorConfig(m_selectedConfigMonitorId);
        if (!cfg && !effMainId.empty())
        {
            m_selectedConfigMonitorId = effMainId;
            cfg = g_Settings.FindMonitorConfig(m_selectedConfigMonitorId);
        }

        if (!cfg)
        {
            m_isUpdatingUI = prevUpdating;
            return;
        }

        bool isMain = false;
        {
            std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
            isMain = (_wcsicmp(m_selectedConfigMonitorId.c_str(), effMainId.c_str()) == 0);
            if (isMain)
            {
                if (!cfg->enabled)
                {
                    cfg->enabled = true;
                    g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId).enabled = true;
                }
                if (cfg->controlMode != 0)
                {
                    cfg->controlMode = 0;
                    g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId).controlMode = 0;
                }
                if (cfg->trayPercentageMode == 3)
                {
                    cfg->trayPercentageMode = 0;
                    g_Settings.GetOrCreateMonitorConfig(m_selectedConfigMonitorId).trayPercentageMode = 0;
                }
            }
        }

        MonitorEnabledCard().Visibility(isMain ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible);
        MonitorEnabledToggle().IsOn(cfg->enabled);
        MonitorEnabledStatusText().Text(cfg->enabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        MonitorCustomNameTextBox().Text(cfg->customName);

        MonitorControlModeComboBox().IsEnabled(!isMain);
        MonitorControlModeComboBox().SelectedIndex((isMain || cfg->controlMode == 0) ? 0 : 1);

        bool isSync = (isMain || cfg->controlMode == 0);
        bool isSyncNonMain = (!isMain && cfg->controlMode == 0);
        MonitorOffsetCard().Visibility(isSyncNonMain ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        SyncOverscrollMaxCard().Visibility(isSync ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        SyncOverscrollMinCard().Visibility(isSync ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        MonitorSyncNoticeBanner().Visibility(isSyncNonMain ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        MonitorsShortcutsCard().Visibility(isSyncNonMain ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible);
        MonitorsScheduleCard().Visibility(isSyncNonMain ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible);

        g_Settings.ApplyMonitorCustomizationToLegacy(*cfg);
        OpenMonitorsSubpage(m_currentMonitorsSubpage);

        MonitorMinBrightnessSlider().Value(cfg->minBrightnessPct);
        MonitorMinBrightnessNumberBox().Value(cfg->minBrightnessPct);
        MonitorMaxBrightnessSlider().Value(cfg->maxBrightnessPct);
        MonitorMaxBrightnessNumberBox().Value(cfg->maxBrightnessPct);
        ApplyMonitorLimitsButton().IsEnabled(false);
        MonitorForceVcp10Toggle().IsOn(cfg->forceLowLevelVcp10);
        MonitorForceVcp10StatusText().Text(cfg->forceLowLevelVcp10 ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        MonitorBlockDdcCiToggle().IsOn(cfg->blockDdcCi);
        MonitorBlockDdcCiStatusText().Text(cfg->blockDdcCi ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        MonitorPreferDdcOverHdrToggle().IsOn(cfg->preferDdcOverHdr);
        MonitorPreferDdcOverHdrStatusText().Text(cfg->preferDdcOverHdr ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        MonitorOffsetSlider().Value(cfg->offset);
        MonitorOffsetNumberBox().Value(cfg->offset);
        ApplyMonitorOffsetButton().IsEnabled(false);
        SyncOverscrollMaxToggle().IsOn(cfg->syncOverscrollMax);
        SyncOverscrollMaxStatusText().Text(cfg->syncOverscrollMax ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        SyncOverscrollMinToggle().IsOn(cfg->syncOverscrollMin);
        SyncOverscrollMinStatusText().Text(cfg->syncOverscrollMin ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        m_isUpdatingUI = prevUpdating;
        LoadSettingsToUI();
    }

    void SettingsWindow::UpdateLocalizedStrings()
    {
        bool prevUpdating = m_isUpdatingUI;
        m_isUpdatingUI = true;

        if (m_appWindow)
        {
            m_appWindow.Title(g_Loc.Get(L"AppTitle", L"ClickBrightness"));
        }
        AppTitleBar().Title(g_Loc.Get(L"AppTitle", L"ClickBrightness"));

        // Navigation
        NavItemGeneral().Content(box_value(g_Loc.Get(L"Nav_General", L"General")));
        NavItemMonitors().Content(box_value(g_Loc.Get(L"Nav_Monitors", L"Monitors")));
        NavItemTimings().Content(box_value(g_Loc.Get(L"Nav_Timings", L"Timings & Global")));
        NavItemAbout().Content(box_value(g_Loc.Get(L"Nav_About", L"About")));

        auto ensureNavIcon = [](winrt::Microsoft::UI::Xaml::Controls::NavigationViewItem const& item, winrt::hstring const& glyph)
        {
            if (!item) return;
            auto fi = item.Icon().try_as<winrt::Microsoft::UI::Xaml::Controls::FontIcon>();
            if (!fi)
            {
                winrt::Microsoft::UI::Xaml::Controls::FontIcon newIcon;
                newIcon.Glyph(glyph);
                newIcon.FontFamily(winrt::Microsoft::UI::Xaml::Media::FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets"));
                item.Icon(newIcon);
            }
            else
            {
                fi.FontFamily(winrt::Microsoft::UI::Xaml::Media::FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets"));
            }
        };

        ensureNavIcon(NavItemGeneral(), L"\uE713");
        ensureNavIcon(NavItemMonitors(), L"\uE7F4");
        ensureNavIcon(NavItemTimings(), L"\uE916");
        ensureNavIcon(NavItemAbout(), L"\uE946");

        SettingsSearchBox().PlaceholderText(g_Loc.Get(L"Search_Placeholder", L"Search settings"));
        SearchResultsHeaderTitle().Text(g_Loc.Get(L"SearchResults_Title", L"Search Results"));
        SearchResultsEmptyText().Text(g_Loc.Get(L"Search_NoResults", L"No results found"));
        if (m_isShowingSearchResults)
        {
            std::wstring subtitleFmt = g_Loc.Get(L"SearchResults_Subtitle", L"Showing results for \"{0}\"").c_str();
            size_t ph = subtitleFmt.find(L"{0}");
            if (ph != std::wstring::npos)
            {
                subtitleFmt.replace(ph, 3, m_lastSearchQuery);
            }
            SearchResultsHeaderSubtitle().Text(subtitleFmt);
        }

        // General
        GeneralHeaderTitle().Text(g_Loc.Get(L"General_Title", L"General Settings"));
        GeneralHeaderSubtitle().Text(g_Loc.Get(L"General_Subtitle", L"Windows 11 DDC/CI Hardware Monitor Brightness Control"));
        ImportExportTitleText().Text(g_Loc.Get(L"Opt_ImportExport", L"Import & Export Settings"));
        ImportExportDescText().Text(g_Loc.Get(L"Desc_ImportExport", L"Export your settings to an .ini file or import a previously saved configuration"));
        ImportSettingsButtonText().Text(g_Loc.Get(L"Btn_Import", L"Import"));
        ExportSettingsButtonText().Text(g_Loc.Get(L"Btn_Export", L"Export"));
        ToolTipService::SetToolTip(ImportSettingsButton(), box_value(g_Loc.Get(L"Tip_Import", L"Import settings from an .ini file")));
        ToolTipService::SetToolTip(ExportSettingsButton(), box_value(g_Loc.Get(L"Tip_Export", L"Export current settings to an .ini file")));

        ResetDefaultsTitleText().Text(g_Loc.Get(L"Opt_ResetDefaults", L"Reset Settings"));
        ResetDefaultsDescText().Text(g_Loc.Get(L"Desc_ResetDefaults", L"Restore all settings to their default values"));
        ResetDefaultsButtonText().Text(g_Loc.Get(L"Btn_ResetDefaults", L"Reset Defaults"));
        ResetDefaultsConfirmText().Text(g_Loc.Get(L"Confirm_ResetDefaults", L"All settings will be reset. Do you want to continue?"));
        ConfirmResetDefaultsButton().Content(box_value(g_Loc.Get(L"Btn_ConfirmResetDefaults", L"Yes, reset settings")));
        ApplyScheduleBrightnessButton().Content(box_value(g_Loc.Get(L"Btn_Apply", L"Apply")));
        ToolTipService::SetToolTip(ResetDefaultsButton(), box_value(g_Loc.Get(L"Tip_ResetDefaults", L"Reset all settings to default values")));

        AppearanceSectionTitle().Text(g_Loc.Get(L"Sec_Appearance", L"Appearance"));
        LanguageTitleText().Text(g_Loc.Get(L"Opt_Language", L"Language"));
        LanguageDescText().Text(g_Loc.Get(L"Desc_Language", L"Select application display language. If the Windows language is unsupported, English (United States) is used."));

        AppThemeTitleText().Text(g_Loc.Get(L"Opt_AppTheme", L"App Theme"));
        AppThemeDescText().Text(g_Loc.Get(L"Desc_AppTheme", L"Visual appearance of the settings window"));
        AppThemeItemFollowWindows().Content(box_value(g_Loc.Get(L"Theme_FollowWindows", L"Follow Windows (app)")));
        AppThemeItemDark().Content(box_value(g_Loc.Get(L"Theme_Dark", L"Dark")));
        AppThemeItemLight().Content(box_value(g_Loc.Get(L"Theme_Light", L"Light")));
        int curAppTheme = AppThemeComboBox().SelectedIndex();
        if (curAppTheme >= 0)
        {
            AppThemeComboBox().SelectedIndex(-1);
            AppThemeComboBox().SelectedIndex(curAppTheme);
        }

        TransparencyEffectsTitleText().Text(g_Loc.Get(L"Opt_TransparencyEffects", L"Transparency Effects"));
        TransparencyEffectsDescText().Text(g_Loc.Get(L"Desc_TransparencyEffects", L"Enable Mica and Acrylic backdrop transparency across all app windows"));
        TransparencyEffectsStatusText().Text(TransparencyEffectsToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        StartupDisplaysSectionTitle().Text(g_Loc.Get(L"Sec_StartupDisplays", L"Startup & Displays"));
        StartWithWindowsTitleText().Text(g_Loc.Get(L"Opt_StartWithWindows", L"Start with Windows"));
        bool isInstalled = AppSettings::IsInstalledInProgramFiles();
        bool startWithWin = AppSettings::IsStartWithWindowsEnabled();
        if (isInstalled)
        {
            StartWithWindowsDescText().Text(g_Loc.Get(L"Desc_StartWithWindows", L"Launch ClickBrightness automatically on system logon"));
            StartWithWindowsToggle().IsEnabled(true);
        }
        else
        {
            StartWithWindowsDescText().Text(g_Loc.Get(L"Desc_StartWithWindows_NotInstalled", L"Launch ClickBrightness automatically on system logon (Available when installed in Program Files)"));
            StartWithWindowsToggle().IsEnabled(false);
        }
        StartWithWindowsToggle().IsOn(startWithWin);
        StartWithWindowsStatusText().Text(startWithWin ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        PhysicalMonitorsTitleText().Text(g_Loc.Get(L"Opt_PhysicalMonitors", L"Physical Monitors"));
        RedetectMonitorsButton().Content(box_value(g_Loc.Get(L"Btn_Redetect", L"Re-detect")));

        // Monitors & Timings Headers
        MonitorsHeaderTitle().Text(g_Loc.Get(L"Monitors_Title", L"Monitors & Displays"));
        MonitorsHeaderSubtitle().Text(g_Loc.Get(L"Monitors_Subtitle", L"Configure main display, sync/separate modes, offsets, and per-monitor controls"));
        MonitorSubmenusSectionTitle().Text(g_Loc.Get(L"Sec_MonitorSubmenus", L"Customization & Controls"));
        SubmenuShortcutsTitleText().Text(g_Loc.Get(L"Shortcuts_Title", L"Keyboard Shortcuts"));
        SubmenuShortcutsDescText().Text(g_Loc.Get(L"Shortcuts_Subtitle", L"Global hotkeys for brightness stepping and preset jumping"));
        SubmenuOsdTitleText().Text(g_Loc.Get(L"OSD_Title", L"On-Screen Display (OSD)"));
        SubmenuOsdDescText().Text(g_Loc.Get(L"Desc_SubmenuOsd", L"Overlay accent color for this display"));
        SubmenuTrayTitleText().Text(g_Loc.Get(L"Tray_Title", L"System Tray Icon"));
        SubmenuTrayDescText().Text(g_Loc.Get(L"Tray_Subtitle", L"Taskbar indicator, live percentage typography, and mouse actions"));
        SubmenuFlyoutTitleText().Text(g_Loc.Get(L"Flyout_Title", L"Flyout Slider"));
        SubmenuFlyoutDescText().Text(g_Loc.Get(L"Desc_SubmenuFlyout", L"Flyout scrolling and slider accent color"));
        SubmenuBrightnessTitleText().Text(g_Loc.Get(L"Nav_Brightness", L"Brightness"));
        SubmenuBrightnessDescText().Text(g_Loc.Get(L"Desc_SubmenuBrightness", L"Minimum/maximum limits, overscroll, VCP 0x10 compatibility, and offset"));
        BrightnessSectionTitle().Text(g_Loc.Get(L"Sec_BrightnessCompat", L"Brightness & Compatibility"));
        SchedulePowerSectionTitle().Text(g_Loc.Get(L"ScheduleBatterySubcard_Title", L"On Battery (DC)"));
        ScheduleEnergySaverSectionTitle().Text(g_Loc.Get(L"ScheduleEnergySaverSubcard_Title", L"Energy Saver"));
        ScheduleMenuSectionTitle().Text(g_Loc.Get(L"Sec_ScheduleMenu", L"Schedule & Power Rules"));
        ScheduleTimeSubcardTitleText().Text(g_Loc.Get(L"Opt_ScheduleMode", L"Automatic Schedule"));
        ScheduleTimeSubcardDescText().Text(g_Loc.Get(L"Desc_ScheduleTimeSubcard", L"Enable automatic schedule, OSD, and gradual transitions"));
        ScheduleLevelsSubcardTitleText().Text(g_Loc.Get(L"ScheduleLevelsSubcard_Title", L"Schedule Mode & Levels"));
        ScheduleLevelsSubcardDescText().Text(g_Loc.Get(L"Desc_ScheduleLevelsSubcard", L"Custom time or sunrise/sunset, brightness levels, and 24-hour preview"));
        ScheduleEnergySaverLevelsSubcardTitleText().Text(g_Loc.Get(L"ScheduleEnergyLevelsSubcard_Title", L"Schedule Mode & Levels on Energy Saver"));
        ScheduleEnergySaverLevelsSubcardDescText().Text(g_Loc.Get(L"Desc_ScheduleEnergyLevelsSubcard", L"Custom time or sunrise/sunset brightness levels while on battery or Energy Saver"));
        ScheduleBatterySubcardTitleText().Text(g_Loc.Get(L"ScheduleBatterySubcard_Title", L"On Battery (DC)"));
        ScheduleBatterySubcardDescText().Text(g_Loc.Get(L"Desc_ScheduleBatterySubcard", L"Change brightness on battery power and restore on AC"));
        ScheduleEnergySaverSubcardTitleText().Text(g_Loc.Get(L"ScheduleEnergySaverSubcard_Title", L"Energy Saver"));
        ScheduleEnergySaverSubcardDescText().Text(g_Loc.Get(L"Desc_ScheduleEnergySaverSubcard", L"Change brightness when Energy Saver is active and restore when disabled"));
        ScheduleLocationSubcardTitleText().Text(g_Loc.Get(L"ScheduleLocationSubcard_Title", L"Solar & Location"));
        ScheduleLocationSubcardDescText().Text(g_Loc.Get(L"Desc_ScheduleLocationSubcard", L"Sunrise/sunset times, coordinates, and solar offsets"));
        ScheduleTimeLocationShortcutTitleText().Text(g_Loc.Get(L"ScheduleLevelsSubcard_Title", L"Schedule Mode & Levels"));
        ScheduleTimeLocationShortcutDescText().Text(g_Loc.Get(L"Desc_ScheduleLevelsSubcard", L"Custom time or sunrise/sunset, brightness levels, and 24-hour preview"));
        ScheduleLevelsLocationShortcutTitleText().Text(g_Loc.Get(L"ScheduleLocationSubcard_Title", L"Solar & Location"));
        ScheduleLevelsLocationShortcutDescText().Text(g_Loc.Get(L"Desc_ScheduleLocationSubcard", L"Sunrise/sunset times, coordinates, and solar offsets"));
        ScheduleBatteryLocationShortcutTitleText().Text(g_Loc.Get(L"ScheduleLevelsSubcard_Title", L"Schedule Mode & Levels"));
        ScheduleBatteryLocationShortcutDescText().Text(g_Loc.Get(L"Desc_ScheduleLevelsSubcard", L"Custom time or sunrise/sunset, brightness levels, and 24-hour preview"));
        ScheduleBatteryEnergySaverLevelsShortcutTitleText().Text(g_Loc.Get(L"ScheduleEnergyLevelsSubcard_Title", L"Schedule Mode & Levels on Energy Saver"));
        ScheduleBatteryEnergySaverLevelsShortcutDescText().Text(g_Loc.Get(L"Desc_ScheduleEnergyLevelsSubcard", L"Custom time or sunrise/sunset brightness levels while on battery or Energy Saver"));
        ScheduleEnergySaverLocationShortcutTitleText().Text(g_Loc.Get(L"ScheduleLevelsSubcard_Title", L"Schedule Mode & Levels"));
        ScheduleEnergySaverLocationShortcutDescText().Text(g_Loc.Get(L"Desc_ScheduleLevelsSubcard", L"Custom time or sunrise/sunset, brightness levels, and 24-hour preview"));
        ScheduleEnergySaverEnergyLevelsShortcutTitleText().Text(g_Loc.Get(L"ScheduleEnergyLevelsSubcard_Title", L"Schedule Mode & Levels on Energy Saver"));
        ScheduleEnergySaverEnergyLevelsShortcutDescText().Text(g_Loc.Get(L"Desc_ScheduleEnergyLevelsSubcard", L"Custom time or sunrise/sunset brightness levels while on battery or Energy Saver"));
        ScheduleBatteryTitleText().Text(g_Loc.Get(L"Opt_ScheduleBattery", L"Change brightness on battery"));
        ScheduleBatteryDescText().Text(g_Loc.Get(L"Desc_ScheduleBattery", L"Automatically switch to a target brightness when running on battery power (DC)"));
        ScheduleBatteryShowOsdTitleText().Text(g_Loc.Get(L"Opt_ScheduleBatteryShowOsd", L"Show OSD On Battery Switch"));
        ScheduleBatteryShowOsdDescText().Text(g_Loc.Get(L"Desc_ScheduleBatteryShowOsd", L"Display the on-screen brightness banner when switching between AC and battery power"));
        ScheduleBatteryBrightnessTitleText().Text(g_Loc.Get(L"Opt_ScheduleBatteryBrightness", L"Battery Brightness (%)"));
        ScheduleBatteryBrightnessDescText().Text(g_Loc.Get(L"Desc_ScheduleBatteryBrightness", L"Target brightness while on battery power"));
        ScheduleBatteryRestoreModeTitleText().Text(g_Loc.Get(L"Opt_ScheduleBatteryRestoreMode", L"Restore Brightness on AC"));
        ScheduleBatteryRestoreModeDescText().Text(g_Loc.Get(L"Desc_ScheduleBatteryRestoreMode", L"Choose how brightness is restored when switching back to AC power"));
        ScheduleBatteryRestoreItem().Content(box_value(g_Loc.Get(L"Opt_RestoreMode_Restore", L"Restore")));
        ScheduleBatteryCustomItem().Content(box_value(g_Loc.Get(L"Opt_RestoreMode_Custom", L"Custom")));
        ScheduleBatterySunItem().Content(box_value(g_Loc.Get(L"Opt_RestoreMode_CustomTime", L"Custom (time)")));
        ScheduleBatteryRestoreBrightnessTitleText().Text(g_Loc.Get(L"Opt_ScheduleBatteryRestoreBrightness", L"Custom AC Brightness (%)"));
        ScheduleBatteryRestoreBrightnessDescText().Text(g_Loc.Get(L"Desc_ScheduleBatteryRestoreBrightness", L"Target brightness when switching back to AC power"));
        ScheduleEnergySaverTitleText().Text(g_Loc.Get(L"Opt_ScheduleEnergySaver", L"Change brightness on energy saver"));
        ScheduleEnergySaverDescText().Text(g_Loc.Get(L"Desc_ScheduleEnergySaver", L"Automatically switch to a target brightness when Windows Energy Saver is active"));
        ScheduleEnergySaverShowOsdTitleText().Text(g_Loc.Get(L"Opt_ScheduleEnergySaverShowOsd", L"Show OSD On Energy Saver Switch"));
        ScheduleEnergySaverShowOsdDescText().Text(g_Loc.Get(L"Desc_ScheduleEnergySaverShowOsd", L"Display the on-screen brightness banner when Energy Saver is enabled or disabled"));
        ScheduleEnergySaverBrightnessTitleText().Text(g_Loc.Get(L"Opt_ScheduleEnergySaverBrightness", L"Energy Saver Brightness (%)"));
        ScheduleEnergySaverBrightnessDescText().Text(g_Loc.Get(L"Desc_ScheduleEnergySaverBrightness", L"Target brightness while Energy Saver is enabled"));
        ScheduleEnergySaverRestoreModeTitleText().Text(g_Loc.Get(L"Opt_ScheduleEnergySaverRestoreMode", L"Restore Brightness on Disable"));
        ScheduleEnergySaverRestoreModeDescText().Text(g_Loc.Get(L"Desc_ScheduleEnergySaverRestoreMode", L"Choose how brightness is restored when Energy Saver is turned off"));
        ScheduleEnergySaverRestoreItem().Content(box_value(g_Loc.Get(L"Opt_RestoreMode_Restore", L"Restore")));
        ScheduleEnergySaverCustomItem().Content(box_value(g_Loc.Get(L"Opt_RestoreMode_Custom", L"Custom")));
        ScheduleEnergySaverSunItem().Content(box_value(g_Loc.Get(L"Opt_RestoreMode_CustomTime", L"Custom (time)")));
        ScheduleEnergySaverRestoreBrightnessTitleText().Text(g_Loc.Get(L"Opt_ScheduleEnergySaverRestoreBrightness", L"Custom Restore Brightness (%)"));
        ScheduleEnergySaverRestoreBrightnessDescText().Text(g_Loc.Get(L"Desc_ScheduleEnergySaverRestoreBrightness", L"Target brightness when Energy Saver is turned off"));
        SubmenuScheduleTitleText().Text(g_Loc.Get(L"Nav_Schedule", L"Schedule"));
        SubmenuScheduleDescText().Text(g_Loc.Get(L"Desc_SubmenuSchedule", L"Automatic day and night brightness schedule"));
        ScheduleAutoSectionTitle().Text(g_Loc.Get(L"Opt_ScheduleMode", L"Automatic Schedule"));
        ScheduleEnabledTitleText().Text(g_Loc.Get(L"Opt_ScheduleMode", L"Automatic Schedule"));
        ScheduleEnabledDescText().Text(g_Loc.Get(L"Desc_ScheduleMode", L"Automatically switch between daytime and nighttime brightness levels"));
        ScheduleEnabledStatusText().Text(g_Settings.scheduleEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleModeSectionTitle().Text(g_Loc.Get(L"Sec_ScheduleMode", L"Schedule Mode"));
        ScheduleModeTitleText().Text(g_Loc.Get(L"Sec_ScheduleMode", L"Schedule Mode"));
        ScheduleModeDescText().Text(g_Loc.Get(L"Desc_ScheduleModeSelect", L"Choose how daytime and nighttime schedule times are determined"));
        ScheduleModeCustomItem().Content(box_value(g_Loc.Get(L"ScheduleMode_Custom", L"Custom Time Schedule")));
        ScheduleModeSunItem().Content(box_value(g_Loc.Get(L"ScheduleMode_Sun", L"Sunrise / Sunset Sync")));
        ScheduleShowOsdTitleText().Text(g_Loc.Get(L"Opt_ScheduleShowOsd", L"Show OSD On Scheduled Switch"));
        ScheduleShowOsdDescText().Text(g_Loc.Get(L"Desc_ScheduleShowOsd", L"Display the on-screen brightness banner when an automatic transition occurs"));
        ScheduleGradualTitleText().Text(g_Loc.Get(L"Opt_ScheduleGradual", L"Gradual Transitions"));
        ScheduleGradualDescText().Text(g_Loc.Get(L"Desc_ScheduleGradual", L"Smoothly ramp brightness over time (rate-limited for DDC/CI safety)"));
        ScheduleGradualStatusText().Text(g_Settings.scheduleGradualEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleGradualDurationTitleText().Text(g_Loc.Get(L"Opt_ScheduleGradualDuration", L"Transition Duration"));
        ScheduleGradualDurationDescText().Text(g_Loc.Get(L"Desc_ScheduleGradualDuration", L"Time to gradually fade to the scheduled brightness"));
        ScheduleUseEnergyLevelsTitleText().Text(g_Loc.Get(L"Opt_ScheduleUseEnergyLevels", L"Use Energy Saver levels on battery / Energy Saver"));
        ScheduleUseEnergyLevelsDescText().Text(g_Loc.Get(L"Desc_ScheduleUseEnergyLevels", L"When Automatic Schedule runs while on battery or Energy Saver, apply brightness from Schedule Mode & Levels on Energy Saver"));
        ScheduleUseEnergyLevelsStatusText().Text(g_Settings.scheduleUseEnergyLevelsOnPowerRules ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        {
            static constexpr int kDurations[] = { 1, 5, 10, 15, 30, 45, 60 };
            std::wstring minFmt = g_Loc.Get(L"ScheduleGradual_Min", L"%d min");
            auto items = ScheduleGradualDurationComboBox().Items();
            for (uint32_t i = 0; i < items.Size() && i < 7; ++i)
            {
                if (auto cbi = items.GetAt(i).try_as<winrt::Microsoft::UI::Xaml::Controls::ComboBoxItem>())
                {
                    cbi.Content(box_value(LocalizationManager::Format(minFmt, { std::to_wstring(kDurations[i]) })));
                }
            }
        }
        ScheduleMoreTitleText().Text(g_Loc.Get(L"Opt_ScheduleMore", L"Enable More Schedules"));
        ScheduleMoreDescText().Text(g_Loc.Get(L"Desc_ScheduleMore", L"Add extra scheduled time and brightness levels (1-10)"));
        ScheduleMoreStatusText().Text(g_Settings.scheduleMoreEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleTimelineTitleText().Text(g_Loc.Get(L"Opt_ScheduleTimeline", L"24-Hour Schedule Preview"));
        ScheduleMoreSectionTitle().Text(g_Loc.Get(L"Sec_ScheduleMore", L"Extra Schedules"));
        ApplyScheduleMoreBrightnessButton().Content(box_value(g_Loc.Get(L"Btn_Apply", L"Apply")));
        ScheduleMoreCountTitleText().Text(g_Loc.Get(L"Opt_ScheduleMoreCount", L"Extra Schedules Count"));
        ScheduleMoreCountDescText().Text(g_Loc.Get(L"Desc_ScheduleMoreCount", L"Number of additional scheduled brightness transitions (1-10)"));
        {
            std::wstring timeTitleFmt = g_Loc.Get(L"Opt_ScheduleExtraTime", L"Schedule #%d Start Time");
            std::wstring timeDescFmt = g_Loc.Get(L"Desc_ScheduleExtraTime", L"Time of day when Schedule #%d brightness is applied");
            std::wstring brightTitleFmt = g_Loc.Get(L"Opt_ScheduleExtraBrightness", L"Schedule #%d Brightness (%)");
            std::wstring brightDescFmt = g_Loc.Get(L"Desc_ScheduleExtraBrightness", L"Target brightness for Schedule #%d");
            for (int i = 0; i < static_cast<int>(m_scheduleExtraSlotsUI.size()); ++i)
            {
                int slotNum = i + 1;
                m_scheduleExtraSlotsUI[i].timeTitleText.Text(FormatIntPlaceholder(timeTitleFmt, slotNum));
                m_scheduleExtraSlotsUI[i].timeDescText.Text(FormatIntPlaceholder(timeDescFmt, slotNum));
                m_scheduleExtraSlotsUI[i].brightTitleText.Text(FormatIntPlaceholder(brightTitleFmt, slotNum));
                m_scheduleExtraSlotsUI[i].brightDescText.Text(FormatIntPlaceholder(brightDescFmt, slotNum));
            }
        }
        ScheduleBrightnessSectionTitle().Text(g_Loc.Get(L"Sec_ScheduleBrightness", L"Brightness Levels"));
        ApplyScheduleBrightnessButton().Content(box_value(g_Loc.Get(L"Btn_Apply", L"Apply")));
        ScheduleDayBrightnessTitleText().Text(g_Loc.Get(L"Opt_ScheduleDayBrightness", L"Daytime Brightness (%)"));
        ScheduleDayBrightnessDescText().Text(g_Loc.Get(L"Desc_ScheduleDayBrightness", L"Target brightness during daytime or after sunrise"));
        ScheduleEnergyModeSectionTitle().Text(g_Loc.Get(L"Opt_ScheduleMode", L"Schedule Mode"));
        ScheduleEnergyModeTitleText().Text(g_Loc.Get(L"Opt_ScheduleMode", L"Schedule Mode"));
        ScheduleEnergyModeDescText().Text(g_Loc.Get(L"Desc_ScheduleModeType", L"Choose how daytime and nighttime schedule times are determined"));
        ScheduleEnergyModeCustomItem().Content(box_value(g_Loc.Get(L"ScheduleMode_Custom", L"Custom Time Schedule")));
        ScheduleEnergyModeSunItem().Content(box_value(g_Loc.Get(L"ScheduleMode_Sun", L"Sunrise / Sunset Sync")));
        ScheduleEnergyTimelineTitleText().Text(g_Loc.Get(L"Opt_ScheduleTimeline", L"24-Hour Schedule Preview"));
        ScheduleEnergyLevelsLocationShortcutTitleText().Text(g_Loc.Get(L"ScheduleLocationSubcard_Title", L"Solar & Location"));
        ScheduleEnergyLevelsLocationShortcutDescText().Text(g_Loc.Get(L"Desc_ScheduleLocationSubcard", L"Sunrise/sunset times, coordinates, and solar offsets"));
        ScheduleEnergyMoreTitleText().Text(g_Loc.Get(L"Opt_ScheduleMore", L"Enable More Schedules"));
        ScheduleEnergyMoreDescText().Text(g_Loc.Get(L"Desc_ScheduleMore", L"Add extra scheduled time and brightness levels (1-10)"));
        ScheduleEnergyMoreStatusText().Text(g_Settings.scheduleEnergyMoreEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleEnergyBrightnessSectionTitle().Text(g_Loc.Get(L"Sec_ScheduleBrightness", L"Brightness Levels"));
        ApplyScheduleEnergyBrightnessButton().Content(box_value(g_Loc.Get(L"Btn_Apply", L"Apply")));
        ScheduleEnergyDayBrightnessTitleText().Text(g_Loc.Get(L"Opt_ScheduleDayBrightness", L"Daytime Brightness (%)"));
        ScheduleEnergyDayBrightnessDescText().Text(g_Loc.Get(L"Desc_ScheduleDayBrightness", L"Target brightness during daytime or after sunrise"));
        ScheduleEnergyNightBrightnessTitleText().Text(g_Loc.Get(L"Opt_ScheduleNightBrightness", L"Nighttime Brightness (%)"));
        ScheduleEnergyNightBrightnessDescText().Text(g_Loc.Get(L"Desc_ScheduleNightBrightness", L"Target brightness during nighttime or after sunset"));
        CustomScheduleEnergySectionTitle().Text(g_Loc.Get(L"Sec_CustomSchedule", L"Custom Time Schedule"));
        ScheduleEnergyDayStartTitleText().Text(g_Loc.Get(L"Opt_ScheduleDayStart", L"Daytime Start Time"));
        ScheduleEnergyDayStartDescText().Text(g_Loc.Get(L"Desc_ScheduleDayStart", L"Time of day when Daytime Brightness is applied"));
        ScheduleEnergyNightStartTitleText().Text(g_Loc.Get(L"Opt_ScheduleNightStart", L"Nighttime Start Time"));
        ScheduleEnergyNightStartDescText().Text(g_Loc.Get(L"Desc_ScheduleNightStart", L"Time of day when Nighttime Brightness is applied"));
        ScheduleEnergyMoreSectionTitle().Text(g_Loc.Get(L"Sec_ScheduleMore", L"Extra Schedules"));
        ApplyScheduleEnergyMoreBrightnessButton().Content(box_value(g_Loc.Get(L"Btn_Apply", L"Apply")));
        ScheduleEnergyMoreCountTitleText().Text(g_Loc.Get(L"Opt_ScheduleMoreCount", L"Extra Schedules Count"));
        ScheduleEnergyMoreCountDescText().Text(g_Loc.Get(L"Desc_ScheduleMoreCount", L"Number of additional scheduled brightness transitions (1-10)"));
        {
            std::wstring timeTitleFmt = g_Loc.Get(L"Opt_ScheduleExtraTime", L"Schedule #%d Start Time");
            std::wstring timeDescFmt = g_Loc.Get(L"Desc_ScheduleExtraTime", L"Time of day when Schedule #%d brightness is applied");
            std::wstring brightTitleFmt = g_Loc.Get(L"Opt_ScheduleExtraBrightness", L"Schedule #%d Brightness (%)");
            std::wstring brightDescFmt = g_Loc.Get(L"Desc_ScheduleExtraBrightness", L"Target brightness for Schedule #%d");
            for (int i = 0; i < static_cast<int>(m_scheduleEnergyExtraSlotsUI.size()); ++i)
            {
                int slotNum = i + 1;
                m_scheduleEnergyExtraSlotsUI[i].timeTitleText.Text(FormatIntPlaceholder(timeTitleFmt, slotNum));
                m_scheduleEnergyExtraSlotsUI[i].timeDescText.Text(FormatIntPlaceholder(timeDescFmt, slotNum));
                m_scheduleEnergyExtraSlotsUI[i].brightTitleText.Text(FormatIntPlaceholder(brightTitleFmt, slotNum));
                m_scheduleEnergyExtraSlotsUI[i].brightDescText.Text(FormatIntPlaceholder(brightDescFmt, slotNum));
            }
        }
        ScheduleNightBrightnessTitleText().Text(g_Loc.Get(L"Opt_ScheduleNightBrightness", L"Nighttime Brightness (%)"));
        ScheduleNightBrightnessDescText().Text(g_Loc.Get(L"Desc_ScheduleNightBrightness", L"Target brightness during nighttime or after sunset"));
        CustomScheduleSectionTitle().Text(g_Loc.Get(L"Sec_CustomSchedule", L"Custom Time Schedule"));
        ScheduleDayStartTitleText().Text(g_Loc.Get(L"Opt_ScheduleDayStart", L"Daytime Start Time"));
        ScheduleDayStartDescText().Text(g_Loc.Get(L"Desc_ScheduleDayStart", L"Time of day when Daytime Brightness is applied"));
        ScheduleNightStartTitleText().Text(g_Loc.Get(L"Opt_ScheduleNightStart", L"Nighttime Start Time"));
        ScheduleNightStartDescText().Text(g_Loc.Get(L"Desc_ScheduleNightStart", L"Time of day when Nighttime Brightness is applied"));
        SunScheduleSectionTitle().Text(g_Loc.Get(L"Sec_SunSchedule", L"Sunrise / Sunset Sync"));
        ScheduleSunTimesTitleText().Text(g_Loc.Get(L"Opt_ScheduleSunTimes", L"Today's Solar Times"));
        ScheduleRefreshSunButton().Content(box_value(g_Loc.Get(L"Btn_Refresh", L"Refresh")));
        ScheduleSunSourceTitleText().Text(g_Loc.Get(L"Opt_ScheduleSunSource", L"Location Source"));
        ScheduleSunSourceDescText().Text(g_Loc.Get(L"Desc_ScheduleSunSource", L"Choose how geographic location is obtained for solar calculations"));
        ScheduleSunLocItem().Content(box_value(g_Loc.Get(L"ScheduleSun_LocService", L"Windows Location Service")));
        ScheduleSunCoordsItem().Content(box_value(g_Loc.Get(L"ScheduleSun_Coords", L"Geographic Coordinates")));
        ScheduleLocationTitleText().Text(g_Loc.Get(L"Opt_ScheduleLocation", L"Detected Location"));
        ScheduleDetectLocationButton().Content(box_value(g_Loc.Get(L"Btn_DetectLocation", L"Detect Location")));
        ScheduleLatTitleText().Text(g_Loc.Get(L"Opt_ScheduleLat", L"Latitude"));
        ScheduleLatDescText().Text(g_Loc.Get(L"Desc_ScheduleLat", L"Geographic coordinate north or south of the equator (-90.0° to 90.0°)"));
        ScheduleLonTitleText().Text(g_Loc.Get(L"Opt_ScheduleLon", L"Longitude"));
        ScheduleLonDescText().Text(g_Loc.Get(L"Desc_ScheduleLon", L"Geographic coordinate east or west of the prime meridian (-180.0° to 180.0°)"));
        ScheduleSunriseOffsetTitleText().Text(g_Loc.Get(L"Opt_ScheduleSunriseOffset", L"Sunrise Offset (minutes)"));
        ScheduleSunriseOffsetDescText().Text(g_Loc.Get(L"Desc_ScheduleSunriseOffset", L"Shift Daytime Brightness switch earlier (negative) or later (positive) relative to sunrise"));
        ScheduleSunsetOffsetTitleText().Text(g_Loc.Get(L"Opt_ScheduleSunsetOffset", L"Sunset Offset (minutes)"));
        ScheduleSunsetOffsetDescText().Text(g_Loc.Get(L"Desc_ScheduleSunsetOffset", L"Shift Nighttime Brightness switch earlier (negative) or later (positive) relative to sunset"));
        MainMonitorTitleText().Text(g_Loc.Get(L"Opt_MainMonitor", L"Main Display"));
        MainMonitorDescText().Text(g_Loc.Get(L"Desc_MainMonitor", L"Primary reference display used for brightness offsets and Sync mode"));
        MainMonitorConfirmText().Text(g_Loc.Get(L"Confirm_MainMonitor", L"Changing the main display will update Sync mode and tray icons. Do you want to continue?"));
        ConfirmMainMonitorButton().Content(box_value(g_Loc.Get(L"Btn_ConfirmMainMonitor", L"Yes, change main display")));
        ShowSeparateInMultiFlyoutTitleText().Text(g_Loc.Get(L"Opt_ShowSeparateInMultiFlyout", L"Show Separate Monitors in Multi-Monitor Flyout"));
        ShowSeparateInMultiFlyoutDescText().Text(g_Loc.Get(L"Desc_ShowSeparateInMultiFlyout", L"Include Separate-mode displays with their individual preset buttons in the main multi-monitor flyout"));
        DisableTurnedOffControlTitleText().Text(g_Loc.Get(L"Opt_DisableTurnedOffControl", L"Disable Control for Turned-Off Monitors"));
        DisableTurnedOffControlDescText().Text(g_Loc.Get(L"Desc_DisableTurnedOffControl", L"Prevent brightness changes and OSD popups for displays detected as switched off"));
        MonitorConfigSectionTitle().Text(g_Loc.Get(L"Sec_MonitorConfig", L"Display Configuration"));
        ConfigMonitorSelectTitleText().Text(g_Loc.Get(L"Opt_ConfigMonitor", L"Selected Display"));
        ConfigMonitorSelectDescText().Text(g_Loc.Get(L"Desc_ConfigMonitor", L"Choose a detected display to configure its mode, name, and controls"));
        MonitorEnabledTitleText().Text(g_Loc.Get(L"Opt_MonitorEnabled", L"Brightness Control"));
        MonitorEnabledDescText().Text(g_Loc.Get(L"Desc_MonitorEnabled", L"Enable or disable brightness adjustments for this display"));
        MonitorCustomNameTitleText().Text(g_Loc.Get(L"Opt_MonitorCustomName", L"Monitor Name"));
        MonitorCustomNameDescText().Text(g_Loc.Get(L"Desc_MonitorCustomName", L"Display label shown in the OSD banner and flyout slider (max 20 characters)"));
        MonitorControlModeTitleText().Text(g_Loc.Get(L"Opt_MonitorControlMode", L"Control Mode"));
        MonitorControlModeDescText().Text(g_Loc.Get(L"Desc_MonitorControlMode", L"Sync follows the Main Display with an offset; Separate uses independent controls"));
        MonitorModeItemSync().Content(box_value(g_Loc.Get(L"MonitorMode_Sync", L"Sync")));
        MonitorModeItemSeparate().Content(box_value(g_Loc.Get(L"MonitorMode_Separate", L"Separate")));
        {
            int curModeIdx = MonitorControlModeComboBox().SelectedIndex();
            if (curModeIdx >= 0)
            {
                bool prev = m_isUpdatingUI;
                m_isUpdatingUI = true;
                MonitorControlModeComboBox().SelectedIndex(-1);
                MonitorControlModeComboBox().SelectedIndex(curModeIdx);
                m_isUpdatingUI = prev;
            }
        }
        MonitorMinBrightnessTitleText().Text(g_Loc.Get(L"Opt_MonitorMinBrightness", L"Minimum Brightness (%)"));
        MonitorMinBrightnessDescText().Text(g_Loc.Get(L"Desc_MonitorMinBrightness", L"Lowest brightness percentage allowed for this display (0-100%)"));
        ApplyMonitorLimitsButton().Content(box_value(g_Loc.Get(L"Btn_Apply", L"Apply")));
        ApplyMonitorOffsetButton().Content(box_value(g_Loc.Get(L"Btn_Apply", L"Apply")));
        MonitorMaxBrightnessTitleText().Text(g_Loc.Get(L"Opt_MonitorMaxBrightness", L"Maximum Brightness (%)"));
        MonitorMaxBrightnessDescText().Text(g_Loc.Get(L"Desc_MonitorMaxBrightness", L"Highest brightness percentage allowed for this display (0-100%)"));
        MonitorForceVcp10TitleText().Text(g_Loc.Get(L"Opt_MonitorForceVcp10", L"Force Low-Level DDC/CI (VCP 0x10)"));
        MonitorForceVcp10DescText().Text(g_Loc.Get(L"Desc_MonitorForceVcp10", L"Use direct VCP 0x10 commands instead of standard Windows DDC/CI brightness APIs for this display"));
        MonitorBlockDdcCiTitleText().Text(g_Loc.Get(L"Opt_MonitorBlockDdcCi", L"Block DDC/CI Communication"));
        MonitorBlockDdcCiDescText().Text(g_Loc.Get(L"Desc_MonitorBlockDdcCi", L"Skip all DDC/CI probing and commands for this display model to avoid stalls from unresponsive cables or adapters"));
        MonitorPreferDdcOverHdrTitleText().Text(g_Loc.Get(L"Opt_MonitorPreferDdcOverHdr", L"Prefer DDC/CI in HDR Mode"));
        MonitorPreferDdcOverHdrDescText().Text(g_Loc.Get(L"Desc_MonitorPreferDdcOverHdr", L"Use hardware DDC/CI brightness instead of Windows HDR SDR white level for this display"));
        MonitorOffsetTitleText().Text(g_Loc.Get(L"Opt_MonitorOffset", L"Brightness Offset (%)"));
        MonitorOffsetDescText().Text(g_Loc.Get(L"Desc_MonitorOffset", L"Relative brightness offset applied compared to the Main Display"));
        SyncOverscrollMaxTitleText().Text(g_Loc.Get(L"Opt_SyncOverscrollMax", L"Overscroll at maximum limit"));
        SyncOverscrollMaxDescText().Text(g_Loc.Get(L"Desc_SyncOverscrollMax", L"Continue increasing other synced displays even when at least one synced display has reached its maximum brightness limit"));
        SyncOverscrollMinTitleText().Text(g_Loc.Get(L"Opt_SyncOverscrollMin", L"Overscroll at minimum limit"));
        SyncOverscrollMinDescText().Text(g_Loc.Get(L"Desc_SyncOverscrollMin", L"Continue decreasing other synced displays even when at least one synced display has reached its minimum brightness limit"));
        MonitorSyncNoticeText().Text(g_Loc.Get(L"Monitor_SyncNotice", L"This display is in Sync mode and uses the Main Display's shortcuts and wheel controls. You can customize its OSD color, Flyout color, and optional tray icon below."));

        TimingsHeaderTitle().Text(g_Loc.Get(L"Timings_Title", L"Timings & Global"));
        TimingsHeaderSubtitle().Text(g_Loc.Get(L"Timings_Subtitle", L"Global hardware delays, OSD appearance, and flyout keyboard navigation"));
        if (!m_currentMonitorsSubpage.empty()) OpenMonitorsSubpage(m_currentMonitorsSubpage);
        if (!m_currentTimingsSubpage.empty()) OpenTimingsSubpage(m_currentTimingsSubpage);
        GlobalOsdFlyoutSectionTitle().Text(g_Loc.Get(L"Nav_OSD", L"On-Screen Display"));
        TimingsSubmenusSectionTitle().Text(g_Loc.Get(L"Sec_TimingsSubmenus", L"Feature Settings & Delays"));
        SubmenuTimingsShortcutsTitleText().Text(g_Loc.Get(L"Nav_Shortcuts", L"Shortcuts"));
        SubmenuTimingsShortcutsDescText().Text(g_Loc.Get(L"Desc_SubmenuTimingsShortcuts", L"Hotkey debounce delay and key hold repeat interval"));
        SubmenuTimingsFlyoutTitleText().Text(g_Loc.Get(L"Nav_FlyoutSlider", L"Flyout Slider"));
        SubmenuTimingsFlyoutDescText().Text(g_Loc.Get(L"Desc_SubmenuTimingsFlyout", L"Keyboard controls, scrolling delay, and button debounce delay"));
        SubmenuTimingsOsdTitleText().Text(g_Loc.Get(L"Nav_OSD", L"On-Screen Display"));
        SubmenuTimingsOsdDescText().Text(g_Loc.Get(L"Desc_SubmenuTimingsOsd", L"Auto-hide duration, Do Not Disturb, and animation"));
        SubmenuTimingsTrayTitleText().Text(g_Loc.Get(L"Nav_Tray", L"System Tray"));
        SubmenuTimingsTrayDescText().Text(g_Loc.Get(L"Desc_SubmenuTimingsTray", L"Mouse wheel scrolling debounce delay on the tray icon"));
        TimingsWmiSectionTitle().Text(g_Loc.Get(L"Sec_TimingsWmi", L"WMI Displays"));
        TimingsHdrSectionTitle().Text(g_Loc.Get(L"Sec_TimingsHdr", L"HDR Displays"));
        TimingsAppearanceSectionTitle().Text(g_Loc.Get(L"Sec_Appearance", L"Appearance"));
        DisableWmiLimitsTitleText().Text(g_Loc.Get(L"Opt_DisableWmiLimits", L"Disable limits for WMI displays"));
        DisableWmiLimitsDescText().Text(g_Loc.Get(L"Desc_DisableWmiLimits", L"Skip debounce and hardware command delays when only internal (WMI) displays are targeted"));
        DisableWmiLimitsStatusText().Text(DisableWmiLimitsToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        DisableHdrLimitsTitleText().Text(g_Loc.Get(L"Opt_DisableHdrLimits", L"Disable limits for HDR displays"));
        DisableHdrLimitsDescText().Text(g_Loc.Get(L"Desc_DisableHdrLimits", L"Skip debounce and hardware command delays when brightness is controlled via Windows DisplayConfig SDR white level"));
        DisableHdrLimitsStatusText().Text(DisableHdrLimitsToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        // Shortcuts
        ShortcutsAdjustSectionTitle().Text(g_Loc.Get(L"Sec_ShortcutsAdjust", L"Brightness Stepping Shortcuts"));
        HotkeyAdjustTitleText().Text(g_Loc.Get(L"Opt_HotkeyAdjust", L"Increase & Decrease Shortcuts"));
        HotkeyAdjustDescText().Text(g_Loc.Get(L"Desc_HotkeyAdjust", L"Enable global keyboard shortcuts to raise and lower brightness"));
        HotkeyAdjustStatusText().Text(HotkeyAdjustToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        KeyUpTitleText().Text(g_Loc.Get(L"Opt_KeyUp", L"Increase Brightness"));
        KeyUpDescText().Text(g_Loc.Get(L"Desc_KeyUp", L"Global shortcut to raise hardware brightness"));
        KeyDownTitleText().Text(g_Loc.Get(L"Opt_KeyDown", L"Decrease Brightness"));
        KeyDownDescText().Text(g_Loc.Get(L"Desc_KeyDown", L"Global shortcut to lower hardware brightness"));
        StepTitleText().Text(g_Loc.Get(L"Opt_Step", L"Brightness Step"));
        StepDescText().Text(g_Loc.Get(L"Desc_Step", L"Percentage adjustment per hotkey press"));
        HotkeyAdjustShowOsdTitleText().Text(g_Loc.Get(L"Opt_HotkeyAdjustShowOsd", L"Show OSD Banner"));
        HotkeyAdjustShowOsdDescText().Text(g_Loc.Get(L"Desc_HotkeyAdjustShowOsd", L"Display the on-screen brightness banner when pressing stepping hotkeys"));
        HotkeyAdjustShowOsdStatusText().Text(HotkeyAdjustShowOsdToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        ShortcutsPresetsSectionTitle().Text(g_Loc.Get(L"Sec_ShortcutsPresets", L"Preset Shortcuts"));
        HotkeyPresetsTitleText().Text(g_Loc.Get(L"Opt_HotkeyPresets", L"Preset Shortcuts"));
        HotkeyPresetsDescText().Text(g_Loc.Get(L"Desc_HotkeyPresets", L"Enable global keyboard shortcuts to jump to brightness presets"));
        HotkeyPresetsStatusText().Text(HotkeyPresetsToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        Preset1KeyTitleText().Text(g_Loc.Get(L"Opt_KeyPreset1", L"Preset 1 Shortcut"));
        Preset1KeyDescText().Text(g_Loc.Get(L"Desc_KeyPreset1", L"Global shortcut to set brightness to Preset 1"));
        Preset1BrightnessTitleText().Text(g_Loc.Get(L"Opt_Preset1Brightness", L"Preset 1 Brightness (%)"));
        Preset1BrightnessDescText().Text(g_Loc.Get(L"Desc_Preset1Brightness", L"Target brightness level applied by the Preset 1 shortcut"));

        Preset2KeyTitleText().Text(g_Loc.Get(L"Opt_KeyPreset2", L"Preset 2 Shortcut"));
        Preset2KeyDescText().Text(g_Loc.Get(L"Desc_KeyPreset2", L"Global shortcut to set brightness to Preset 2"));
        Preset2BrightnessTitleText().Text(g_Loc.Get(L"Opt_Preset2Brightness", L"Preset 2 Brightness (%)"));
        Preset2BrightnessDescText().Text(g_Loc.Get(L"Desc_Preset2Brightness", L"Target brightness level applied by the Preset 2 shortcut"));
        HotkeyPresetsShowOsdTitleText().Text(g_Loc.Get(L"Opt_HotkeyPresetsShowOsd", L"Show OSD Banner"));
        HotkeyPresetsShowOsdDescText().Text(g_Loc.Get(L"Desc_HotkeyPresetsShowOsd", L"Display the on-screen brightness banner when switching presets"));
        HotkeyPresetsShowOsdStatusText().Text(HotkeyPresetsShowOsdToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        // Preset Toggle Shortcut
        ShortcutsPresetToggleSectionTitle().Text(g_Loc.Get(L"Sec_ShortcutsPresetToggle", L"Preset Toggle Shortcut"));
        HotkeyPresetToggleTitleText().Text(g_Loc.Get(L"Opt_HotkeyPresetToggle", L"Preset Toggle Shortcut"));
        HotkeyPresetToggleDescText().Text(g_Loc.Get(L"Desc_HotkeyPresetToggle", L"Toggle between two brightness presets using a single shortcut"));
        HotkeyPresetToggleStatusText().Text(HotkeyPresetToggleToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        PresetToggleKeyTitleText().Text(g_Loc.Get(L"Opt_KeyPresetToggle", L"Toggle Shortcut Key"));
        PresetToggleKeyDescText().Text(g_Loc.Get(L"Desc_KeyPresetToggle", L"Press shortcut to toggle between Preset 1 and Preset 2"));
        PresetToggle1BrightnessTitleText().Text(g_Loc.Get(L"Opt_PresetToggle1Brightness", L"Preset 1 Brightness (%)"));
        PresetToggle1BrightnessDescText().Text(g_Loc.Get(L"Desc_PresetToggle1Brightness", L"First target brightness level toggled by the shortcut"));
        PresetToggle2BrightnessTitleText().Text(g_Loc.Get(L"Opt_PresetToggle2Brightness", L"Preset 2 Brightness (%)"));
        PresetToggle2BrightnessDescText().Text(g_Loc.Get(L"Desc_PresetToggle2Brightness", L"Second target brightness level toggled by the shortcut"));
        HotkeyPresetToggleShowOsdTitleText().Text(g_Loc.Get(L"Opt_HotkeyPresetToggleShowOsd", L"Show OSD Banner"));
        HotkeyPresetToggleShowOsdDescText().Text(g_Loc.Get(L"Desc_HotkeyPresetToggleShowOsd", L"Display the on-screen brightness banner when toggling presets"));
        HotkeyPresetToggleShowOsdStatusText().Text(HotkeyPresetToggleShowOsdToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        ResetShortcutsTitleText().Text(g_Loc.Get(L"Opt_ResetShortcuts", L"Reset Shortcuts"));
        ResetShortcutsDescText().Text(g_Loc.Get(L"Desc_ResetShortcuts", L"Restore hotkeys to defaults (F14, F13, F15, F16, F17)"));
        ResetHotkeysButton().Content(box_value(g_Loc.Get(L"Btn_ResetHotkeys", L"Reset Hotkeys")));

        TimingDelaySectionTitle().Text(g_Loc.Get(L"Sec_TimingDelay", L"Timing & Hardware Delay"));
        DelayEnabledTitleText().Text(g_Loc.Get(L"Opt_DelayEnabled", L"Delayed Brightness Change"));
        DelayEnabledDescText().Text(g_Loc.Get(L"Desc_DelayEnabled", L"Debounce rapid key presses before hardware adjustments"));
        DelayEnabledStatusText().Text(DelayEnabledToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        WaitTimeTitleText().Text(g_Loc.Get(L"Opt_WaitTime", L"Wait Time (ms)"));
        WaitTimeDescText().Text(g_Loc.Get(L"Desc_WaitTime", L"Hardware debounce delay before updating monitor"));
        HoldSpeedTitleText().Text(g_Loc.Get(L"Opt_HoldSpeed", L"Hold Speed (ms)"));
        HoldSpeedDescText().Text(g_Loc.Get(L"Desc_HoldSpeed", L"Key hold interval for smooth stepping (higher = slower)"));

        // OSD
        OverlayThemeTitleText().Text(g_Loc.Get(L"Opt_OverlayTheme", L"OSD, Flyout & Right-Click Menu Theme"));
        OverlayThemeDescText().Text(g_Loc.Get(L"Desc_OverlayTheme", L"Visual appearance and color theme of the OSD banner, flyout slider, and tray right-click menu"));
        OverlayThemeItemFollowWindows().Content(box_value(g_Loc.Get(L"Theme_FollowWindowsSystem", L"Follow Windows (system)")));
        OverlayThemeItemDark().Content(box_value(g_Loc.Get(L"Theme_Dark", L"Dark")));
        OverlayThemeItemLight().Content(box_value(g_Loc.Get(L"Theme_Light", L"Light")));
        int curOverlayTheme = OverlayThemeComboBox().SelectedIndex();
        if (curOverlayTheme >= 0)
        {
            OverlayThemeComboBox().SelectedIndex(-1);
            OverlayThemeComboBox().SelectedIndex(curOverlayTheme);
        }

        OsdAccentSectionTitle().Text(g_Loc.Get(L"Sec_OverlayAccent", L"Accent Color"));
        OverlayUseWindowsAccentTitleText().Text(g_Loc.Get(L"Opt_OverlayUseWindowsAccent", L"Use Windows Accent Color"));
        OverlayUseWindowsAccentDescText().Text(g_Loc.Get(L"Desc_OverlayUseWindowsAccent", L"Apply system accent color to the overlay brightness bar"));
        OverlayUseWindowsAccentStatusText().Text(OverlayUseWindowsAccentToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        OverlayCustomAccentTitleText().Text(g_Loc.Get(L"Opt_OverlayCustomAccent", L"Custom Accent Color"));
        OverlayCustomAccentDescText().Text(g_Loc.Get(L"Desc_OverlayCustomAccent", L"Fill color for overlay brightness bar (configured when Windows accent is off)"));
        OverlayDualColorTitleText().Text(g_Loc.Get(L"Opt_OverlayDualColor", L"Separate Dark & Light Colors"));
        OverlayDualColorDescText().Text(g_Loc.Get(L"Desc_OverlayDualColor", L"Use a different overlay accent color when OSD is in dark mode"));
        OverlayDarkColorTitleText().Text(g_Loc.Get(L"Opt_OverlayDarkColor", L"Dark Mode Color"));
        OverlayDarkColorDescText().Text(g_Loc.Get(L"Desc_OverlayDarkColor", L"Custom accent color for the overlay brightness bar in dark mode"));

        OverlayTimeoutTitleText().Text(g_Loc.Get(L"Opt_OverlayTimeout", L"Hide Time (ms)"));
        OverlayTimeoutDescText().Text(g_Loc.Get(L"Desc_OverlayTimeout", L"Auto-hide timeout for banner overlay"));
        OsdDndTitleText().Text(g_Loc.Get(L"Opt_OsdDnd", L"Suppress in Do Not Disturb"));
        OsdDndDescText().Text(g_Loc.Get(L"Desc_OsdDnd", L"Do not show on-screen display when Windows Do Not Disturb or Focus Assist is active"));
        OsdDndStatusText().Text(OsdDndToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        OsdShowAnimTitleText().Text(g_Loc.Get(L"Opt_OsdShowAnim", L"Show OSD Animation"));
        OsdShowAnimDescText().Text(g_Loc.Get(L"Desc_OsdShowAnim", L"Animate the on-screen display when showing and hiding"));
        OsdShowAnimStatusText().Text(OsdShowAnimToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        OsdIconAnimTitleText().Text(g_Loc.Get(L"Opt_OsdIconAnim", L"Animate OSD Icon"));
        OsdIconAnimDescText().Text(g_Loc.Get(L"Desc_OsdIconAnim", L"Animate the sun icon and brightness bar; when off, uses the static sun icon"));
        OsdIconAnimStatusText().Text(OsdIconAnimToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        OsdAboveWinOsdTitleText().Text(g_Loc.Get(L"Opt_OsdAboveWinOsd", L"Show Above Windows 11 OSD"));
        OsdAboveWinOsdDescText().Text(g_Loc.Get(L"Desc_OsdAboveWinOsd", L"Position the on-screen display above the default Windows 11 volume and brightness overlay"));
        OsdAboveWinOsdStatusText().Text(OsdAboveWinOsdToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        // System Tray
        TrayAppearanceSectionTitle().Text(g_Loc.Get(L"Sec_TrayAppearance", L"System Tray Icon"));
        TrayShowPercentageTitleText().Text(g_Loc.Get(L"Opt_TrayShowPercentage", L"Tray Icon"));
        TrayShowPercentageDescText().Text(g_Loc.Get(L"Desc_TrayShowPercentage", L"Choose how the brightness percentage is displayed on the system tray icon"));
        TrayPctFollowWindowsItem().Content(box_value(g_Loc.Get(L"Opt_TrayPctFollowWindows", L"Follow Windows")));
        TrayPctColoredItem().Content(box_value(g_Loc.Get(L"Opt_TrayPctColored", L"Colored")));
        TrayPctDisabledItem().Content(box_value(g_Loc.Get(L"Opt_TrayPctDisabled", L"Disabled")));
        TrayPctHideItem().Content(box_value(g_Loc.Get(L"Opt_TrayPctHide", L"Hide")));
        TrayPctCustomItem().Content(box_value(g_Loc.Get(L"Opt_TrayPctCustom", L"Custom")));
        TrayCustomIconTitleText().Text(TrayIconDualCustomIconToggle().IsOn() ? g_Loc.Get(L"Opt_TrayCustomIconLight", L"Light Mode Icon") : g_Loc.Get(L"Opt_TrayCustomIcon", L"Custom Icon"));
        TrayCustomIconDescText().Text(g_Loc.Get(L"Desc_TrayCustomIcon", L"Choose a preset sun icon or browse for a custom .ico file"));
        TrayCustomIconBrowseButton().Content(box_value(g_Loc.Get(L"Common_Browse", L"Browse...")));
        TrayIconDualCustomIconTitleText().Text(g_Loc.Get(L"Opt_TrayIconDualCustomIcons", L"Separate Dark & Light Icons"));
        TrayIconDualCustomIconDescText().Text(g_Loc.Get(L"Desc_TrayIconDualCustomIcons", L"Use a different custom tray icon when Windows is in dark mode"));
        TrayIconDualCustomIconStatusText().Text(TrayIconDualCustomIconToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayCustomIconDarkTitleText().Text(g_Loc.Get(L"Opt_TrayCustomIconDark", L"Dark Mode Icon"));
        TrayCustomIconDarkDescText().Text(g_Loc.Get(L"Desc_TrayCustomIconDark", L"Choose a preset sun icon or browse for a custom .ico file in dark mode"));
        {
            bool prev = m_isUpdatingUI;
            m_isUpdatingUI = true;
            PopulateSunPresetComboBox(TrayCustomIconPresetComboBox(), true);
            PopulateSunPresetComboBox(TrayCustomIconDarkPresetComboBox(), true);
            m_isUpdatingUI = prev;
        }
        TrayCustomIconDarkBrowseButton().Content(box_value(g_Loc.Get(L"Common_Browse", L"Browse...")));
        TrayIconColorTitleText().Text(TrayIconDualColorToggle().IsOn() ? g_Loc.Get(L"Opt_TrayIconColorLight", L"Light Mode Color") : g_Loc.Get(L"Opt_TrayIconColor", L"Icon Color"));
        TrayIconColorDescText().Text(g_Loc.Get(L"Desc_TrayIconColor", L"Custom color for the system tray percentage text"));
        TrayIconDualColorTitleText().Text(g_Loc.Get(L"Opt_TrayIconDualColor", L"Separate Dark & Light Colors"));
        TrayIconDualColorDescText().Text(g_Loc.Get(L"Desc_TrayIconDualColor", L"Use a different tray icon color when Windows is in dark mode"));
        TrayIconDualColorStatusText().Text(TrayIconDualColorToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayIconDarkColorTitleText().Text(g_Loc.Get(L"Opt_TrayIconColorDark", L"Dark Mode Color"));
        TrayIconDarkColorDescText().Text(g_Loc.Get(L"Desc_TrayIconColorDark", L"Custom color for the system tray percentage text in dark mode"));
        TrayTypographySectionTitle().Text(g_Loc.Get(L"Sec_TrayTypography", L"System Tray Icon Typography"));
        TrayFontTitleText().Text(g_Loc.Get(L"Opt_TrayFont", L"Number Font"));
        TrayFontDescText().Text(g_Loc.Get(L"Desc_TrayFont", L"DirectWrite rendered font for tray icon"));
        TrayFontWeightTitleText().Text(g_Loc.Get(L"Opt_TrayFontWeight", L"Font Weight"));
        TrayFontWeightDescText().Text(g_Loc.Get(L"Desc_TrayFontWeight", L"Stroke thickness from 100 to 900 (e.g. 300 Light, 350 Semilight, 400 Regular)"));
        TrayFontSizeTitleText().Text(g_Loc.Get(L"Opt_TrayFontSize", L"Font Size (%)"));
        TrayFontSizeDescText().Text(g_Loc.Get(L"Desc_TrayFontSize", L"Scale for 1-2 digits (0-99%)"));
        TrayFontSize100TitleText().Text(g_Loc.Get(L"Opt_TrayFontSize100", L"100% Width (%)"));
        TrayFontSize100DescText().Text(g_Loc.Get(L"Desc_TrayFontSize100", L"Condensed horizontal scale for 3 digits (100%)"));
        TrayYOffsetTitleText().Text(g_Loc.Get(L"Opt_TrayYOffset", L"Vertical Offset (px)"));
        TrayYOffsetDescText().Text(g_Loc.Get(L"Desc_TrayYOffset", L"Baseline vertical adjustment (e.g. 0.0, -0.5, 1.5)"));

        TrayWheelSectionTitle().Text(g_Loc.Get(L"Sec_TrayWheel", L"System Tray Mouse Wheel Control"));
        TrayWheelTitleText().Text(g_Loc.Get(L"Opt_TrayWheel", L"Scroll on Tray Icon"));
        TrayWheelDescText().Text(g_Loc.Get(L"Desc_TrayWheel", L"Adjust brightness by scrolling the mouse wheel directly over the notification tray icon"));
        TrayWheelStatusText().Text(TrayWheelToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayWheelStepTitleText().Text(g_Loc.Get(L"Opt_TrayWheelStep", L"Brightness Step"));
        TrayWheelStepDescText().Text(g_Loc.Get(L"Desc_TrayWheelStep", L"Percentage adjustment per mouse wheel notch"));
        TrayWheelShowOsdTitleText().Text(g_Loc.Get(L"Opt_TrayWheelShowOsd", L"Show OSD When Scrolling"));
        TrayWheelShowOsdDescText().Text(g_Loc.Get(L"Desc_TrayWheelShowOsd", L"Display the on-screen brightness banner while scrolling over the tray icon"));
        TrayWheelShowOsdStatusText().Text(TrayWheelShowOsdToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayMainWheelSectionTitle().Text(g_Loc.Get(L"Sec_TrayMainWheel", L"Main Tray Icon Key Scrolling"));
        TrayMainWheelTitleText().Text(g_Loc.Get(L"Opt_TrayMainWheel", L"Scroll on Main Tray Icon with Key"));
        TrayMainWheelDescText().Text(g_Loc.Get(L"Desc_TrayMainWheel", L"Adjust this monitor's brightness by holding the specified key while scrolling over the main monitor tray icon"));
        TrayMainWheelStatusText().Text(TrayMainWheelToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayMainWheelKeyTitleText().Text(g_Loc.Get(L"Opt_TrayMainWheelKey", L"Scroll Key"));
        TrayMainWheelKeyDescText().Text(g_Loc.Get(L"Desc_TrayMainWheelKey", L"Hold this key while scrolling over the main monitor tray icon"));
        TrayMainWheelKeyClearButton().Content(winrt::box_value(g_Loc.Get(L"Common_Clear", L"Clear")));
        TrayMainWheelStepTitleText().Text(g_Loc.Get(L"Opt_TrayWheelStep", L"Brightness Step"));
        TrayMainWheelStepDescText().Text(g_Loc.Get(L"Desc_TrayWheelStep", L"Percentage adjustment per mouse wheel notch"));
        TrayMainWheelShowOsdTitleText().Text(g_Loc.Get(L"Opt_TrayMainWheelShowOsd", L"Show OSD When Scrolling"));
        TrayMainWheelShowOsdDescText().Text(g_Loc.Get(L"Desc_TrayMainWheelShowOsd", L"Display the on-screen brightness banner while scrolling over the main tray icon"));
        TrayMainWheelShowOsdStatusText().Text(TrayMainWheelShowOsdToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayWheelDelayTitleText().Text(g_Loc.Get(L"Opt_TrayWheelDelay", L"Scrolling Hardware Delay"));
        TrayWheelDelayDescText().Text(g_Loc.Get(L"Desc_TrayWheelDelay", L"Debounce rapid mouse wheel scrolling before updating monitor hardware"));
        TrayWheelDelayStatusText().Text(TrayWheelDelayToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayWheelWaitTimeTitleText().Text(g_Loc.Get(L"Opt_TrayWheelWaitTime", L"Scrolling Wait Time (ms)"));
        TrayWheelWaitTimeDescText().Text(g_Loc.Get(L"Desc_TrayWheelWaitTime", L"Delay in milliseconds before sending hardware brightness commands to the display"));

        TrayMiddleClickSectionTitle().Text(g_Loc.Get(L"Sec_TrayMiddleClick", L"System Tray Middle-Click Action"));
        TrayMiddleClickTitleText().Text(g_Loc.Get(L"Opt_TrayMiddleClick", L"Middle-Click Quick Action"));
        TrayMiddleClickDescText().Text(g_Loc.Get(L"Desc_TrayMiddleClick", L"Set a specific brightness level when clicking the middle mouse button on the tray icon"));
        TrayMiddleClickStatusText().Text(TrayMiddleClickToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayMiddleClickShowOsdTitleText().Text(g_Loc.Get(L"Opt_TrayMiddleClickShowOsd", L"Show OSD On Middle-Click"));
        TrayMiddleClickShowOsdDescText().Text(g_Loc.Get(L"Desc_TrayMiddleClickShowOsd", L"Display the on-screen brightness banner when middle-clicking the tray icon"));
        TrayMiddleClickShowOsdStatusText().Text(TrayMiddleClickShowOsdToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayMiddleClickBrightnessTitleText().Text(g_Loc.Get(L"Opt_TrayMiddleClickBrightness", L"Target Brightness (%)"));
        TrayMiddleClickBrightnessDescText().Text(g_Loc.Get(L"Desc_TrayMiddleClickBrightness", L"Brightness percentage applied when middle-clicking the tray icon"));

        // Flyout
        FlyoutSliderSectionTitle().Text(g_Loc.Get(L"Flyout_Title", L"Flyout Slider"));
        FlyoutScrollEnabledTitleText().Text(g_Loc.Get(L"Opt_FlyoutScrollEnabled", L"Slider Scrolling"));
        FlyoutScrollEnabledDescText().Text(g_Loc.Get(L"Desc_FlyoutScrollEnabled", L"Adjust brightness by scrolling the mouse wheel over the flyout slider"));
        FlyoutScrollEnabledStatusText().Text(FlyoutScrollEnabledToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        FlyoutScrollStepTitleText().Text(g_Loc.Get(L"Opt_FlyoutScrollStep", L"Scrolling Brightness Step"));
        FlyoutScrollStepDescText().Text(g_Loc.Get(L"Desc_FlyoutScrollStep", L"Percentage adjustment per mouse wheel notch on the flyout slider"));
        FlyoutKeyboardEnabledTitleText().Text(g_Loc.Get(L"Opt_FlyoutKeyboardEnabled", L"Keyboard Controls"));
        FlyoutKeyboardEnabledDescText().Text(g_Loc.Get(L"Desc_FlyoutKeyboardEnabled", L"Adjust brightness using keyboard arrow keys, Page Up/Down, and Home/End"));
        FlyoutKeyboardEnabledStatusText().Text(FlyoutKeyboardEnabledToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        FlyoutTimingDelaySectionTitle().Text(g_Loc.Get(L"Sec_FlyoutTimingDelay", L"Timing & Hardware Delay"));

        FlyoutScrollDelayTitleText().Text(g_Loc.Get(L"Opt_FlyoutScrollDelay", L"Slider Scrolling Delay"));
        FlyoutScrollDelayDescText().Text(g_Loc.Get(L"Desc_FlyoutScrollDelay", L"Debounce rapid mouse wheel scrolling before hardware adjustments"));
        FlyoutScrollDelayStatusText().Text(FlyoutScrollDelayToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        FlyoutScrollWaitTimeTitleText().Text(g_Loc.Get(L"Opt_FlyoutScrollWaitTime", L"Scrolling Wait Time (ms)"));
        FlyoutScrollWaitTimeDescText().Text(g_Loc.Get(L"Desc_FlyoutScrollWaitTime", L"Hardware debounce delay after scrolling before updating monitor"));

        FlyoutButtonDelayTitleText().Text(g_Loc.Get(L"Opt_FlyoutButtonDelay", L"Button Clicking Delay"));
        FlyoutButtonDelayDescText().Text(g_Loc.Get(L"Desc_FlyoutButtonDelay", L"Debounce rapid preset button clicks before hardware adjustments"));
        FlyoutButtonDelayStatusText().Text(FlyoutButtonDelayToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        FlyoutButtonWaitTimeTitleText().Text(g_Loc.Get(L"Opt_FlyoutButtonWaitTime", L"Button Wait Time (ms)"));
        FlyoutButtonWaitTimeDescText().Text(g_Loc.Get(L"Desc_FlyoutButtonWaitTime", L"Hardware debounce delay after clicking buttons before updating monitor"));

        FlyoutAccentSectionTitle().Text(g_Loc.Get(L"Sec_FlyoutAccent", L"Accent Color"));
        FlyoutUseWindowsAccentTitleText().Text(g_Loc.Get(L"Opt_FlyoutUseWindowsAccent", L"Use Windows Accent Color"));
        FlyoutUseWindowsAccentDescText().Text(g_Loc.Get(L"Desc_FlyoutUseWindowsAccent", L"Apply system accent color to the flyout slider filled track"));
        FlyoutUseWindowsAccentStatusText().Text(FlyoutUseWindowsAccentToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        FlyoutCustomAccentTitleText().Text(g_Loc.Get(L"Opt_FlyoutCustomAccent", L"Custom Accent Color"));
        FlyoutCustomAccentDescText().Text(g_Loc.Get(L"Desc_FlyoutCustomAccent", L"Fill color for flyout slider track (configured when Windows accent is off)"));
        FlyoutDualColorTitleText().Text(g_Loc.Get(L"Opt_FlyoutDualColor", L"Separate Dark & Light Colors"));
        FlyoutDualColorDescText().Text(g_Loc.Get(L"Desc_FlyoutDualColor", L"Use a different flyout accent color when the flyout is in dark mode"));
        FlyoutDarkColorTitleText().Text(g_Loc.Get(L"Opt_FlyoutDarkColor", L"Dark Mode Color"));
        FlyoutDarkColorDescText().Text(g_Loc.Get(L"Desc_FlyoutDarkColor", L"Custom accent color for the flyout slider track in dark mode"));

        // About
        AboutHeaderTitle().Text(g_Loc.Get(L"About_Title", L"About ClickBrightness"));
        AboutHeaderSubtitle().Text(g_Loc.Get(L"About_Subtitle", L"Lightweight, modern Windows 11 DDC/CI monitor brightness utility"));
        AboutAppNameText().Text(g_Loc.Get(L"About_AppInfo", L"ClickBrightness"));
        {
            std::wstring verTmpl = g_Loc.Get(L"About_Version", L"Version %s (%s)");
            AboutVersionText().Text(LocalizationManager::Format(verTmpl, { APP_VERSION_WSTR, APP_BUILD_LABEL_WSTR }));
        }
        AboutAppTypeText().Text(g_Loc.Get(L"About_AppType", L"Native WinUI 3 Desktop Application"));
        AboutCopyrightText().Text(g_Loc.Get(L"About_Copyright", L"Copyright (C) 2026 andris155"));
        AboutDescTitleText().Text(g_Loc.Get(L"About_DescTitle", L"Description"));
        AboutDescContentText().Text(g_Loc.Get(L"About_Description", L"A modern, lightweight Windows 11 utility for controlling hardware monitor brightness via DDC/CI (VCP code 0x10). Supports on-screen display (OSD), system tray live indicator with mouse wheel stepping, and a smooth flyout slider."));
        AboutLicenseTitleText().Text(g_Loc.Get(L"About_LicenseTitle", L"License"));
        AboutLicenseContentText().Text(g_Loc.Get(L"About_License", L"Free and Open Source under the MIT License."));

        // Updates
        UpdatesSectionTitle().Text(g_Loc.Get(L"Update_SectionTitle", L"Updates"));
        AutoCheckUpdatesTitleText().Text(g_Loc.Get(L"Update_AutoCheckTitle", L"Automatically check for updates"));
        AutoCheckUpdatesDescText().Text(g_Loc.Get(L"Update_AutoCheckDesc", L"Periodically check GitHub Releases for new versions in the background"));
        AutoCheckUpdatesStatusText().Text(AutoCheckUpdatesToggle().IsOn() ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        UpdateCheckTitleText().Text(g_Loc.Get(L"Update_CheckTitle", L"Software Updates"));
        UpdateCheckDescText().Text(g_Loc.Get(L"Update_CheckDesc", L"Check GitHub Releases for the latest version of ClickBrightness"));
        if (!m_updateCheckInProgress)
        {
            CheckUpdatesButtonText().Text(g_Loc.Get(L"Update_BtnCheck", L"Check for updates"));
        }
        if (!m_updateDownloadInProgress)
        {
            DownloadInstallUpdateButtonText().Text(g_Loc.Get(L"Update_BtnDownloadInstall", L"Download & Install"));
        }
        OpenReleasePageButtonText().Text(g_Loc.Get(L"Update_BtnOpenRelease", L"View on GitHub"));
        SkipUpdateButtonText().Text(g_Loc.Get(L"Update_BtnSkip", L"Skip version"));
        if (m_hasAvailableUpdate)
        {
            std::wstring titleTmpl = g_Loc.Get(L"Update_StatusAvailableTitle", L"Update available: v%s");
            UpdateAvailableTitleText().Text(LocalizationManager::Format(titleTmpl, { m_availableUpdate.version }));
            if (m_availableUpdate.downloadUrl.empty())
            {
                UpdateAvailableDescText().Text(g_Loc.Get(L"Update_StatusNoAsset", L"No matching package was found for this platform. You can download it from GitHub."));
            }
            else
            {
                std::wstring modeLabel = (m_availableUpdate.mode == UpdateManager::UpdateMode::PortableZip)
                    ? g_Loc.Get(L"Update_ModePortable", L"Portable ZIP")
                    : g_Loc.Get(L"Update_ModeInstaller", L"MSI Installer");
                std::wstring descTmpl = g_Loc.Get(L"Update_StatusAvailableDesc", L"A newer version is ready to download from GitHub Releases (%s).");
                UpdateAvailableDescText().Text(LocalizationManager::Format(descTmpl, { modeLabel }));
            }
        }

        m_isUpdatingUI = prevUpdating;
    }

    void SettingsWindow::StartCapture(int target)
    {
        StopCapture(false);
        s_currentCaptureInstance = this;
        s_captureMods = 0;
        s_captureModMask = 0;
        s_capturePeakMods = 0;
        s_captureModOnly = false;
        s_captureLastModVk = 0;
        m_captureTarget = target;

        UpdateCaptureHint(0);

        s_hKeyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandleW(NULL), 0);
    }

    void SettingsWindow::StopCapture(bool saveKey)
    {
        UNREFERENCED_PARAMETER(saveKey);
        if (s_hKeyboardHook)
        {
            UnhookWindowsHookEx(s_hKeyboardHook);
            s_hKeyboardHook = NULL;
        }
        s_currentCaptureInstance = nullptr;
        s_captureMods = 0;
        s_captureModMask = 0;
        s_capturePeakMods = 0;
        s_captureModOnly = false;
        s_captureLastModVk = 0;

        m_captureTarget = 0;
        try
        {
            KeyUpButton().Content(box_value(HotkeyManager::FormatHotkey(m_curUpMods, m_curUpKey)));
            KeyDownButton().Content(box_value(HotkeyManager::FormatHotkey(m_curDownMods, m_curDownKey)));
            KeyPreset1Button().Content(box_value(HotkeyManager::FormatHotkey(m_curPreset1Mods, m_curPreset1Key)));
            KeyPreset2Button().Content(box_value(HotkeyManager::FormatHotkey(m_curPreset2Mods, m_curPreset2Key)));
            KeyPresetToggleButton().Content(box_value(HotkeyManager::FormatHotkey(m_curPresetToggleMods, m_curPresetToggleKey)));
            TrayMainWheelKeyButton().Content(box_value(HotkeyManager::FormatHotkey(g_Settings.trayMainWheelMods, g_Settings.trayMainWheelKey)));
        }
        catch (...)
        {
        }
    }

    void SettingsWindow::UpdateCaptureHint(UINT mods)
    {
        if (m_captureTarget == 0) return;

        std::wstring hint = L"[ ";
        if (mods != 0)
        {
            hint += HotkeyManager::GetModifiersDisplayName(mods);
            hint += g_Loc.Get(L"PressKey", L"Press key...") + L" ]";
        }
        else
        {
            hint += g_Loc.Get(L"PressAnyKey", L"Press any key...") + L" ]";
        }

        if (m_captureTarget == 1) KeyUpButton().Content(box_value(hint));
        else if (m_captureTarget == 2) KeyDownButton().Content(box_value(hint));
        else if (m_captureTarget == 3) KeyPreset1Button().Content(box_value(hint));
        else if (m_captureTarget == 4) KeyPreset2Button().Content(box_value(hint));
        else if (m_captureTarget == 5) KeyPresetToggleButton().Content(box_value(hint));
        else if (m_captureTarget == 6) TrayMainWheelKeyButton().Content(box_value(hint));
    }

    void SettingsWindow::HandleCapturedKey(UINT vkCode, UINT mods)
    {
        if (m_captureTarget == 0) return;

        if (vkCode == VK_ESCAPE && mods == 0)
        {
            StopCapture(false);
            return;
        }

        // Main tray scroll modifier/key capture (target 6) — ensure uniqueness across all monitors
        if (m_captureTarget == 6)
        {
            UINT normVk = AppSettings::NormalizeScrollKeyVk(vkCode);
            if (normVk != 0)
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                for (auto& kv : g_Settings.monitorConfigs)
                {
                    if (_wcsicmp(kv.first.c_str(), m_selectedConfigMonitorId.c_str()) == 0) continue;
                    AppSettings::ClearMatchingTrayWheelKey(kv.second, normVk, mods);
                }
            }
            g_Settings.trayMainWheelKey = normVk;
            g_Settings.trayMainWheelMods = mods;
            StopCapture(true);
            LoadSettingsToUI();
            ApplyAndSave();
            g_TrayIcon.UpdateWheelHook();
            return;
        }

        // Require at least one modifier or a function key (F1-F24) for global hotkeys
        bool isFunctionKey = (vkCode >= VK_F1 && vkCode <= VK_F24);
        if (vkCode != 0 && mods == 0 && !isFunctionKey)
        {
            return;
        }

        // Ensure one hotkey is not used multiple times at once (same monitor or across monitors)
        if (vkCode != 0)
        {
            if (m_captureTarget != 1 && m_curUpKey == vkCode && m_curUpMods == mods)
            {
                m_curUpKey = 0; m_curUpMods = 0;
                g_Settings.hotkeyUpKey = 0; g_Settings.hotkeyUpMods = 0;
            }
            if (m_captureTarget != 2 && m_curDownKey == vkCode && m_curDownMods == mods)
            {
                m_curDownKey = 0; m_curDownMods = 0;
                g_Settings.hotkeyDownKey = 0; g_Settings.hotkeyDownMods = 0;
            }
            if (m_captureTarget != 3 && m_curPreset1Key == vkCode && m_curPreset1Mods == mods)
            {
                m_curPreset1Key = 0; m_curPreset1Mods = 0;
                g_Settings.hotkeyPreset1Key = 0; g_Settings.hotkeyPreset1Mods = 0;
            }
            if (m_captureTarget != 4 && m_curPreset2Key == vkCode && m_curPreset2Mods == mods)
            {
                m_curPreset2Key = 0; m_curPreset2Mods = 0;
                g_Settings.hotkeyPreset2Key = 0; g_Settings.hotkeyPreset2Mods = 0;
            }
            if (m_captureTarget != 5 && m_curPresetToggleKey == vkCode && m_curPresetToggleMods == mods)
            {
                m_curPresetToggleKey = 0; m_curPresetToggleMods = 0;
                g_Settings.hotkeyPresetToggleKey = 0; g_Settings.hotkeyPresetToggleMods = 0;
            }
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                for (auto& kv : g_Settings.monitorConfigs)
                {
                    if (_wcsicmp(kv.first.c_str(), m_selectedConfigMonitorId.c_str()) == 0) continue;
                    AppSettings::ClearMatchingHotkey(kv.second, vkCode, mods);
                }
            }
        }

        if (m_captureTarget == 1)
        {
            m_curUpKey = vkCode;
            m_curUpMods = mods;
            g_Settings.hotkeyUpKey = m_curUpKey;
            g_Settings.hotkeyUpMods = m_curUpMods;
        }
        else if (m_captureTarget == 2)
        {
            m_curDownKey = vkCode;
            m_curDownMods = mods;
            g_Settings.hotkeyDownKey = m_curDownKey;
            g_Settings.hotkeyDownMods = m_curDownMods;
        }
        else if (m_captureTarget == 3)
        {
            m_curPreset1Key = vkCode;
            m_curPreset1Mods = mods;
            g_Settings.hotkeyPreset1Key = m_curPreset1Key;
            g_Settings.hotkeyPreset1Mods = m_curPreset1Mods;
        }
        else if (m_captureTarget == 4)
        {
            m_curPreset2Key = vkCode;
            m_curPreset2Mods = mods;
            g_Settings.hotkeyPreset2Key = m_curPreset2Key;
            g_Settings.hotkeyPreset2Mods = m_curPreset2Mods;
        }
        else if (m_captureTarget == 5)
        {
            m_curPresetToggleKey = vkCode;
            m_curPresetToggleMods = mods;
            g_Settings.hotkeyPresetToggleKey = m_curPresetToggleKey;
            g_Settings.hotkeyPresetToggleMods = m_curPresetToggleMods;
        }

        StopCapture(true);
        LoadSettingsToUI();
        ApplyAndSave();
    }

    LRESULT CALLBACK SettingsWindow::LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
    {
        if (nCode == HC_ACTION && s_currentCaptureInstance)
        {
            if (s_currentCaptureInstance->m_hwnd && GetForegroundWindow() != s_currentCaptureInstance->m_hwnd)
            {
                auto* inst = s_currentCaptureInstance;
                if (auto dq = inst->DispatcherQueue())
                {
                    auto weak = inst->get_weak();
                    dq.TryEnqueue([weak]() {
                        if (auto strong = weak.get())
                        {
                            strong->StopCapture(false);
                        }
                    });
                }
                return CallNextHookEx(s_hKeyboardHook, nCode, wParam, lParam);
            }
            bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
            if (isDown || isUp)
            {
                KBDLLHOOKSTRUCT* pKey = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
                if (pKey)
                {
                    UINT vkCode = pKey->vkCode;
                    UINT modBit = 0;
                    UINT sideBit = 0;
                    if (vkCode == VK_LCONTROL) { modBit = MOD_CONTROL; sideBit = 1u << 0; }
                    else if (vkCode == VK_RCONTROL) { modBit = MOD_CONTROL; sideBit = 1u << 1; }
                    else if (vkCode == VK_CONTROL) { modBit = MOD_CONTROL; sideBit = (1u << 0) | (1u << 1); }
                    else if (vkCode == VK_LMENU) { modBit = MOD_ALT; sideBit = 1u << 2; }
                    else if (vkCode == VK_RMENU) { modBit = MOD_ALT; sideBit = 1u << 3; }
                    else if (vkCode == VK_MENU) { modBit = MOD_ALT; sideBit = (1u << 2) | (1u << 3); }
                    else if (vkCode == VK_LSHIFT) { modBit = MOD_SHIFT; sideBit = 1u << 4; }
                    else if (vkCode == VK_RSHIFT) { modBit = MOD_SHIFT; sideBit = 1u << 5; }
                    else if (vkCode == VK_SHIFT) { modBit = MOD_SHIFT; sideBit = (1u << 4) | (1u << 5); }
                    else if (vkCode == VK_LWIN) { modBit = MOD_WIN; sideBit = 1u << 6; }
                    else if (vkCode == VK_RWIN) { modBit = MOD_WIN; sideBit = 1u << 7; }

                    if (sideBit != 0)
                    {
                        int target = s_currentCaptureInstance->m_captureTarget;
                        bool allowSingleMod = (target == 6);
                        if (isDown)
                        {
                            if (allowSingleMod)
                            {
                                s_captureModOnly = true;
                                s_captureLastModVk = AppSettings::NormalizeScrollKeyVk(vkCode);
                            }
                            s_captureModMask |= sideBit;
                            s_captureMods = 0;
                            if (s_captureModMask & ((1u << 0) | (1u << 1))) s_captureMods |= MOD_CONTROL;
                            if (s_captureModMask & ((1u << 2) | (1u << 3))) s_captureMods |= MOD_ALT;
                            if (s_captureModMask & ((1u << 4) | (1u << 5))) s_captureMods |= MOD_SHIFT;
                            if (s_captureModMask & ((1u << 6) | (1u << 7))) s_captureMods |= MOD_WIN;
                            if (allowSingleMod)
                            {
                                s_capturePeakMods |= modBit;
                            }
                        }
                        else
                        {
                            UINT normVk = AppSettings::NormalizeScrollKeyVk(vkCode);
                            s_captureModMask &= ~sideBit;
                            s_captureMods = 0;
                            if (s_captureModMask & ((1u << 0) | (1u << 1))) s_captureMods |= MOD_CONTROL;
                            if (s_captureModMask & ((1u << 2) | (1u << 3))) s_captureMods |= MOD_ALT;
                            if (s_captureModMask & ((1u << 4) | (1u << 5))) s_captureMods |= MOD_SHIFT;
                            if (s_captureModMask & ((1u << 6) | (1u << 7))) s_captureMods |= MOD_WIN;
                            if (allowSingleMod && s_captureModOnly && s_captureMods == 0)
                            {
                                UINT finalMods = s_capturePeakMods & ~modBit;
                                s_capturePeakMods = 0;
                                s_captureModOnly = false;
                                auto* inst = s_currentCaptureInstance;
                                if (auto dq = inst->DispatcherQueue())
                                {
                                    auto weak = inst->get_weak();
                                    dq.TryEnqueue([weak, normVk, finalMods]() {
                                        if (auto strong = weak.get())
                                        {
                                            strong->HandleCapturedKey(normVk, finalMods);
                                        }
                                    });
                                }
                                return CallNextHookEx(s_hKeyboardHook, nCode, wParam, lParam);
                            }
                        }
                        auto* inst = s_currentCaptureInstance;
                        UINT modsSnapshot = s_captureMods;
                        if (auto dq = inst->DispatcherQueue())
                        {
                            auto weak = inst->get_weak();
                            dq.TryEnqueue([weak, modsSnapshot]() {
                                if (auto strong = weak.get())
                                {
                                    strong->UpdateCaptureHint(modsSnapshot);
                                }
                            });
                        }
                        return isUp ? CallNextHookEx(s_hKeyboardHook, nCode, wParam, lParam) : 1;
                    }

                    if (isDown)
                    {
                        s_captureModOnly = false;
                        s_capturePeakMods = 0;
                        auto* inst = s_currentCaptureInstance;
                        UINT modsSnapshot = s_captureMods;
                        if (auto dq = inst->DispatcherQueue())
                        {
                            auto weak = inst->get_weak();
                            dq.TryEnqueue([weak, vkCode, modsSnapshot]() {
                                if (auto strong = weak.get())
                                {
                                    strong->HandleCapturedKey(vkCode, modsSnapshot);
                                }
                            });
                        }
                        return 1;
                    }
                    return CallNextHookEx(s_hKeyboardHook, nCode, wParam, lParam);
                }
            }
        }
        return CallNextHookEx(s_hKeyboardHook, nCode, wParam, lParam);
    }

    LRESULT CALLBACK SettingsWindow::SubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
    {
        auto* pThis = reinterpret_cast<SettingsWindow*>(dwRefData);
        if (!pThis) return DefSubclassProc(hWnd, uMsg, wParam, lParam);

        if (uMsg == WM_GETICON)
        {
            if (wParam == ICON_BIG || wParam == 2 /* ICON_BIG2 */)
            {
                if (pThis->m_hIconBig) return reinterpret_cast<LRESULT>(pThis->m_hIconBig);
            }
            else if (wParam == ICON_SMALL)
            {
                if (pThis->m_hIconSmall) return reinterpret_cast<LRESULT>(pThis->m_hIconSmall);
            }
            if (pThis->m_hIconSmall) return reinterpret_cast<LRESULT>(pThis->m_hIconSmall);
            if (pThis->m_hIconBig) return reinterpret_cast<LRESULT>(pThis->m_hIconBig);
        }
        else if (uMsg == WM_ERASEBKGND)
        {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            if (hdc)
            {
                RECT rc;
                GetClientRect(hWnd, &rc);
                bool isDark = ThemeHelper::IsAppInDarkMode(g_Settings.appTheme);
                COLORREF bg = isDark ? RGB(32, 32, 32) : RGB(243, 243, 243);
                HBRUSH hbr = CreateSolidBrush(bg);
                FillRect(hdc, &rc, hbr);
                DeleteObject(hbr);
                return 1;
            }
        }
        else if (uMsg == WM_GETMINMAXINFO)
        {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mmi)
            {
                UINT dpi = GetDpiForWindow(hWnd);
                if (dpi == 0) dpi = 96;
                mmi->ptMinTrackSize.x = MulDiv(640, dpi, 96);
                mmi->ptMinTrackSize.y = MulDiv(500, dpi, 96);
                return 0;
            }
        }
        else if (uMsg == WM_SHOWWINDOW)
        {
            if (wParam && pThis->ScheduleTimelineCard().Visibility() == winrt::Microsoft::UI::Xaml::Visibility::Visible)
            {
                pThis->UpdateScheduleTimeline();
            }
            pThis->UpdateScheduleTimelineTimer();
        }
        else if (uMsg == WM_NCDESTROY)
        {
            RemoveWindowSubclass(hWnd, SubclassProc, uIdSubclass);
        }

        return DefSubclassProc(hWnd, uMsg, wParam, lParam);
    }

    void SettingsWindow::LoadSettingsToUI()
    {
        m_isUpdatingUI = true;

        // Select current language in LanguageComboBox without rebuilding the items
        auto langs = g_Loc.GetAvailableLanguages();
        int selectedLangIndex = 0;
        for (size_t i = 0; i < langs.size(); ++i)
        {
            if (_wcsicmp(langs[i].code.c_str(), g_Settings.language.c_str()) == 0)
            {
                selectedLangIndex = static_cast<int>(i);
                break;
            }
        }
        LanguageComboBox().SelectedIndex(selectedLangIndex);

        // App Theme (0 = Follow Windows, 1 = Dark, 2 = Light)
        int aTheme = g_Settings.appTheme;
        if (aTheme < 0 || aTheme > 2) aTheme = 0;
        AppThemeComboBox().SelectedIndex(aTheme);

        // Transparency Effects
        TransparencyEffectsToggle().IsOn(g_Settings.transparencyEnabled);
        TransparencyEffectsStatusText().Text(g_Settings.transparencyEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        // Auto Updater
        AutoCheckUpdatesToggle().IsOn(g_Settings.autoCheckUpdates);
        AutoCheckUpdatesStatusText().Text(g_Settings.autoCheckUpdates ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        // Hotkey Adjust Toggle & Cards
        HotkeyAdjustToggle().IsOn(g_Settings.hotkeyAdjustEnabled);
        HotkeyAdjustStatusText().Text(g_Settings.hotkeyAdjustEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        KeyUpCard().Visibility(g_Settings.hotkeyAdjustEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        KeyDownCard().Visibility(g_Settings.hotkeyAdjustEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        StepCard().Visibility(g_Settings.hotkeyAdjustEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        HotkeyAdjustShowOsdCard().Visibility(g_Settings.hotkeyAdjustEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        HotkeyAdjustShowOsdToggle().IsOn(g_Settings.hotkeyAdjustShowOsd);
        HotkeyAdjustShowOsdStatusText().Text(g_Settings.hotkeyAdjustShowOsd ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        m_curUpKey = g_Settings.hotkeyUpKey;
        m_curUpMods = g_Settings.hotkeyUpMods;
        m_curDownKey = g_Settings.hotkeyDownKey;
        m_curDownMods = g_Settings.hotkeyDownMods;

        // Hotkey Presets Toggle & Cards
        HotkeyPresetsToggle().IsOn(g_Settings.hotkeyPresetsEnabled);
        HotkeyPresetsStatusText().Text(g_Settings.hotkeyPresetsEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        Preset1KeyCard().Visibility(g_Settings.hotkeyPresetsEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        Preset1BrightnessCard().Visibility(g_Settings.hotkeyPresetsEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        Preset2KeyCard().Visibility(g_Settings.hotkeyPresetsEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        Preset2BrightnessCard().Visibility(g_Settings.hotkeyPresetsEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        HotkeyPresetsShowOsdCard().Visibility(g_Settings.hotkeyPresetsEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        HotkeyPresetsShowOsdToggle().IsOn(g_Settings.hotkeyPresetsShowOsd);
        HotkeyPresetsShowOsdStatusText().Text(g_Settings.hotkeyPresetsShowOsd ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        m_curPreset1Key = g_Settings.hotkeyPreset1Key;
        m_curPreset1Mods = g_Settings.hotkeyPreset1Mods;
        m_curPreset2Key = g_Settings.hotkeyPreset2Key;
        m_curPreset2Mods = g_Settings.hotkeyPreset2Mods;
        KeyUpButton().Content(box_value(HotkeyManager::FormatHotkey(m_curUpMods, m_curUpKey)));
        KeyDownButton().Content(box_value(HotkeyManager::FormatHotkey(m_curDownMods, m_curDownKey)));
        KeyPreset1Button().Content(box_value(HotkeyManager::FormatHotkey(m_curPreset1Mods, m_curPreset1Key)));
        KeyPreset2Button().Content(box_value(HotkeyManager::FormatHotkey(m_curPreset2Mods, m_curPreset2Key)));
        Preset1BrightnessSlider().Value(g_Settings.hotkeyPreset1Brightness);
        Preset1BrightnessNumberBox().Value(g_Settings.hotkeyPreset1Brightness);
        Preset2BrightnessSlider().Value(g_Settings.hotkeyPreset2Brightness);
        Preset2BrightnessNumberBox().Value(g_Settings.hotkeyPreset2Brightness);

        // Hotkey Preset Toggle & Cards
        HotkeyPresetToggleToggle().IsOn(g_Settings.hotkeyPresetToggleEnabled);
        HotkeyPresetToggleStatusText().Text(g_Settings.hotkeyPresetToggleEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        PresetToggleKeyCard().Visibility(g_Settings.hotkeyPresetToggleEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        PresetToggle1BrightnessCard().Visibility(g_Settings.hotkeyPresetToggleEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        PresetToggle2BrightnessCard().Visibility(g_Settings.hotkeyPresetToggleEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        HotkeyPresetToggleShowOsdCard().Visibility(g_Settings.hotkeyPresetToggleEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        HotkeyPresetToggleShowOsdToggle().IsOn(g_Settings.hotkeyPresetToggleShowOsd);
        HotkeyPresetToggleShowOsdStatusText().Text(g_Settings.hotkeyPresetToggleShowOsd ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        m_curPresetToggleKey = g_Settings.hotkeyPresetToggleKey;
        m_curPresetToggleMods = g_Settings.hotkeyPresetToggleMods;
        KeyPresetToggleButton().Content(box_value(HotkeyManager::FormatHotkey(m_curPresetToggleMods, m_curPresetToggleKey)));
        PresetToggle1BrightnessSlider().Value(g_Settings.hotkeyPresetToggle1Brightness);
        PresetToggle1BrightnessNumberBox().Value(g_Settings.hotkeyPresetToggle1Brightness);
        PresetToggle2BrightnessSlider().Value(g_Settings.hotkeyPresetToggle2Brightness);
        PresetToggle2BrightnessNumberBox().Value(g_Settings.hotkeyPresetToggle2Brightness);

        // Step ComboBox (1, 2, 5, 10, 15, 20)
        int stepIdx = 2; // default 5%
        if (g_Settings.hotkeyStep == 1) stepIdx = 0;
        else if (g_Settings.hotkeyStep == 2) stepIdx = 1;
        else if (g_Settings.hotkeyStep == 5) stepIdx = 2;
        else if (g_Settings.hotkeyStep == 10) stepIdx = 3;
        else if (g_Settings.hotkeyStep == 15) stepIdx = 4;
        else if (g_Settings.hotkeyStep == 20) stepIdx = 5;
        StepComboBox().SelectedIndex(stepIdx);

        // Delay & Repeat
        DisableWmiLimitsToggle().IsOn(g_Settings.disableWmiDelayLimits);
        DisableWmiLimitsStatusText().Text(g_Settings.disableWmiDelayLimits ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        DisableHdrLimitsToggle().IsOn(g_Settings.disableHdrDelayLimits);
        DisableHdrLimitsStatusText().Text(g_Settings.disableHdrDelayLimits ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        DelayEnabledToggle().IsOn(g_Settings.hotkeyDelayEnabled);
        DelayEnabledStatusText().Text(g_Settings.hotkeyDelayEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        DelayWaitTimeCard().Visibility(g_Settings.hotkeyDelayEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        DelaySlider().Value(g_Settings.hotkeyDelayMs);
        DelayNumberBox().Value(g_Settings.hotkeyDelayMs);

        RepeatSlider().Value(g_Settings.hotkeyRepeatIntervalMs);
        RepeatNumberBox().Value(g_Settings.hotkeyRepeatIntervalMs);

        // Overlay
        int oTheme = g_Settings.overlayTheme;
        if (oTheme < 0 || oTheme > 2) oTheme = 0;
        OverlayThemeComboBox().SelectedIndex(oTheme);

        OverlayTimeoutSlider().Value(g_Settings.overlayTimeoutMs);
        OverlayTimeoutNumberBox().Value(g_Settings.overlayTimeoutMs);
        OsdDndToggle().IsOn(g_Settings.osdSuppressOnDnd);
        OsdDndStatusText().Text(g_Settings.osdSuppressOnDnd ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        OsdShowAnimToggle().IsOn(g_Settings.osdShowAnimation);
        OsdShowAnimStatusText().Text(g_Settings.osdShowAnimation ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        OsdIconAnimToggle().IsOn(g_Settings.osdAnimateIcon);
        OsdIconAnimStatusText().Text(g_Settings.osdAnimateIcon ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        OsdAboveWinOsdToggle().IsOn(g_Settings.osdAboveWindowsOsd);
        OsdAboveWinOsdStatusText().Text(g_Settings.osdAboveWindowsOsd ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        OverlayUseWindowsAccentToggle().IsOn(g_Settings.overlayUseWindowsAccent);
        OverlayUseWindowsAccentStatusText().Text(g_Settings.overlayUseWindowsAccent ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        OverlayDualColorToggle().IsOn(g_Settings.overlayUseDualColors);
        OverlayDualColorStatusText().Text(g_Settings.overlayUseDualColors ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        OverlayAccentColorCard().Visibility(g_Settings.overlayUseWindowsAccent ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible);
        OverlayDualColorCard().Visibility(g_Settings.overlayUseWindowsAccent ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible);
        OverlayDarkColorCard().Visibility((!g_Settings.overlayUseWindowsAccent && g_Settings.overlayUseDualColors) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        OverlayCustomAccentTitleText().Text(g_Settings.overlayUseDualColors
            ? g_Loc.Get(L"Opt_TrayIconColorLight", L"Light Mode Color")
            : g_Loc.Get(L"Opt_OverlayCustomAccent", L"Custom Accent Color"));

        // Tray Percentage Icon Mode
        const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
        bool isMain = (_wcsicmp(m_selectedConfigMonitorId.c_str(), effMainId.c_str()) == 0);
        int pctMode = (g_Settings.trayPercentageMode >= 0 && g_Settings.trayPercentageMode <= 4) ? g_Settings.trayPercentageMode : 0;
        if (isMain && pctMode == 3) pctMode = 0;
        TrayPctHideItem().Visibility(isMain ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible);
        TrayPctHideItem().IsEnabled(!isMain);
        TrayPercentageModeComboBox().SelectedIndex(pctMode);
        TrayIconDualColorToggle().IsOn(g_Settings.trayIconUseDualColors);
        TrayIconDualColorStatusText().Text(g_Settings.trayIconUseDualColors ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayIconColorTitleText().Text(g_Settings.trayIconUseDualColors ? g_Loc.Get(L"Opt_TrayIconColorLight", L"Light Mode Color") : g_Loc.Get(L"Opt_TrayIconColor", L"Icon Color"));
        TrayIconColorCard().Visibility(pctMode == 1 ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayIconDualColorCard().Visibility(pctMode == 1 ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayIconDarkColorCard().Visibility((pctMode == 1 && g_Settings.trayIconUseDualColors) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayIconDualCustomIconToggle().IsOn(g_Settings.trayIconUseDualCustomIcons);
        TrayIconDualCustomIconStatusText().Text(g_Settings.trayIconUseDualCustomIcons ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayCustomIconTitleText().Text(g_Settings.trayIconUseDualCustomIcons ? g_Loc.Get(L"Opt_TrayCustomIconLight", L"Light Mode Icon") : g_Loc.Get(L"Opt_TrayCustomIcon", L"Custom Icon"));
        TrayCustomIconCard().Visibility(pctMode == 4 ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayIconDualCustomIconCard().Visibility(pctMode == 4 ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayCustomIconDarkCard().Visibility((pctMode == 4 && g_Settings.trayIconUseDualCustomIcons) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        SelectSunPresetInComboBox(TrayCustomIconPresetComboBox(), g_Settings.trayCustomIcon);
        SelectSunPresetInComboBox(TrayCustomIconDarkPresetComboBox(), g_Settings.trayCustomIconDark);
        UpdateCustomIconPreview(TrayCustomIconPreview(), g_Settings.trayCustomIcon);
        UpdateCustomIconPreview(TrayCustomIconDarkPreview(), g_Settings.trayCustomIconDark);
        TrayTypographyPanel().Visibility((pctMode == 0 || pctMode == 1) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);

        // Tray Font Weight
        int weightVal = (std::clamp)(g_Settings.trayFontWeight, 100, 900);
        TrayFontWeightSlider().Value(weightVal);
        TrayFontWeightNumberBox().Value(weightVal);

        // Tray Font
        if (m_trayTabLoaded)
        {
            std::wstring curFont = g_Settings.trayFont;
            int foundFontIdx = -1;
            for (uint32_t i = 0; i < TrayFontComboBox().Items().Size(); ++i)
            {
                auto itemStr = unbox_value<hstring>(TrayFontComboBox().Items().GetAt(i));
                if (itemStr == curFont)
                {
                    foundFontIdx = static_cast<int>(i);
                    break;
                }
            }
            if (foundFontIdx >= 0)
            {
                TrayFontComboBox().SelectedIndex(foundFontIdx);
            }
            else
            {
                TrayFontComboBox().Items().Append(box_value(curFont));
                TrayFontComboBox().SelectedIndex(static_cast<int>(TrayFontComboBox().Items().Size() - 1));
            }
        }

        // Font sizes
        TrayFontSizeSlider().Value(g_Settings.trayFontSize);
        TrayFontSizeNumberBox().Value(g_Settings.trayFontSize);

        TrayFontSize100Slider().Value(g_Settings.trayFontSize100);
        TrayFontSize100NumberBox().Value(g_Settings.trayFontSize100);

        TrayYOffsetSlider().Value(g_Settings.trayYOffset);
        TrayYOffsetTextBox().Text(AppSettings::FormatYOffset(g_Settings.trayYOffset, g_Settings.trayYOffsetUseComma));

        // Tray Mouse Wheel
        auto stepToIndex = [](int step) -> int
        {
            if (step == 1) return 0;
            if (step == 2) return 1;
            if (step == 5) return 2;
            if (step == 10) return 3;
            if (step == 15) return 4;
            if (step == 20) return 5;
            return 2; // default 5%
        };

        TrayWheelNormalSection().Visibility((!isMain && pctMode == 3) ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible);
        TrayWheelToggle().IsOn(g_Settings.trayWheelEnabled);
        TrayWheelStatusText().Text(g_Settings.trayWheelEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayWheelStepCard().Visibility(g_Settings.trayWheelEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayWheelStepComboBox().SelectedIndex(stepToIndex(g_Settings.trayWheelStep));
        TrayWheelShowOsdCard().Visibility(g_Settings.trayWheelEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);

        TrayMainWheelSection().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
        TrayMainWheelToggle().IsOn(g_Settings.trayMainWheelEnabled);
        TrayMainWheelStatusText().Text(g_Settings.trayMainWheelEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayMainWheelKeyCard().Visibility(g_Settings.trayMainWheelEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayMainWheelKeyButton().Content(box_value(HotkeyManager::FormatHotkey(g_Settings.trayMainWheelMods, g_Settings.trayMainWheelKey)));
        TrayMainWheelStepCard().Visibility(g_Settings.trayMainWheelEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayMainWheelStepComboBox().SelectedIndex(stepToIndex(g_Settings.trayMainWheelStep));
        TrayMainWheelShowOsdCard().Visibility(g_Settings.trayMainWheelEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayMainWheelShowOsdToggle().IsOn(g_Settings.trayMainWheelShowOsd);
        TrayMainWheelShowOsdStatusText().Text(g_Settings.trayMainWheelShowOsd ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        TrayWheelDelayCard().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);

        TrayWheelShowOsdToggle().IsOn(g_Settings.trayWheelShowOsd);
        TrayWheelShowOsdStatusText().Text(g_Settings.trayWheelShowOsd ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        TrayWheelDelayToggle().IsOn(g_Settings.trayWheelDelayEnabled);
        TrayWheelDelayStatusText().Text(g_Settings.trayWheelDelayEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayWheelWaitTimeCard().Visibility(g_Settings.trayWheelDelayEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayWheelDelaySlider().Value(g_Settings.trayWheelDelayMs);
        TrayWheelDelayNumberBox().Value(g_Settings.trayWheelDelayMs);

        // Tray Middle-Click Quick Action
        TrayMiddleClickToggle().IsOn(g_Settings.trayMiddleClickEnabled);
        TrayMiddleClickStatusText().Text(g_Settings.trayMiddleClickEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        TrayMiddleClickShowOsdCard().Visibility(g_Settings.trayMiddleClickEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        TrayMiddleClickCard().Visibility(g_Settings.trayMiddleClickEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);

        TrayMiddleClickShowOsdToggle().IsOn(g_Settings.trayMiddleClickShowOsd);
        TrayMiddleClickShowOsdStatusText().Text(g_Settings.trayMiddleClickShowOsd ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        TrayMiddleClickSlider().Value(g_Settings.trayMiddleClickBrightness);
        TrayMiddleClickNumberBox().Value(g_Settings.trayMiddleClickBrightness);

        // Schedule
        int schedMinB = 0, schedMaxB = 100;
        if (!m_selectedConfigMonitorId.empty())
        {
            g_MonitorManager.GetTargetBounds(m_selectedConfigMonitorId, schedMinB, schedMaxB);
        }
        schedMinB = (std::max)(0, schedMinB);
        schedMaxB = (std::min)(100, schedMaxB);
        if (schedMinB > schedMaxB) { schedMinB = 0; schedMaxB = 100; }
        ScheduleDayBrightnessSlider().Minimum(schedMinB);
        ScheduleDayBrightnessSlider().Maximum(schedMaxB);
        ScheduleDayBrightnessNumberBox().Minimum(schedMinB);
        ScheduleDayBrightnessNumberBox().Maximum(schedMaxB);
        ScheduleNightBrightnessSlider().Minimum(schedMinB);
        ScheduleNightBrightnessSlider().Maximum(schedMaxB);
        ScheduleNightBrightnessNumberBox().Minimum(schedMinB);
        ScheduleNightBrightnessNumberBox().Maximum(schedMaxB);
        int clampedDay = (std::clamp)(g_Settings.scheduleDayBrightness, schedMinB, schedMaxB);
        int clampedNight = (std::clamp)(g_Settings.scheduleNightBrightness, schedMinB, schedMaxB);
        ScheduleEnabledToggle().IsOn(g_Settings.scheduleEnabled);
        ScheduleEnabledStatusText().Text(g_Settings.scheduleEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleModeComboBox().SelectedIndex((g_Settings.scheduleMode == 2) ? 1 : 0);
        ScheduleShowOsdToggle().IsOn(g_Settings.scheduleShowOsd);
        ScheduleShowOsdStatusText().Text(g_Settings.scheduleShowOsd ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleDayBrightnessSlider().Value(clampedDay);
        ScheduleDayBrightnessNumberBox().Value(clampedDay);
        ScheduleNightBrightnessSlider().Value(clampedNight);
        ScheduleNightBrightnessNumberBox().Value(clampedNight);
        ApplyScheduleBrightnessButton().IsEnabled(false);
        ScheduleGradualToggle().IsOn(g_Settings.scheduleGradualEnabled);
        ScheduleGradualStatusText().Text(g_Settings.scheduleGradualEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        {
            static constexpr int kDurations[] = { 1, 5, 10, 15, 30, 45, 60 };
            int selIdx = 3;
            int bestDiff = 9999;
            for (int i = 0; i < 7; ++i)
            {
                int diff = std::abs(g_Settings.scheduleGradualDurationMin - kDurations[i]);
                if (diff < bestDiff) { bestDiff = diff; selIdx = i; }
            }
            ScheduleGradualDurationComboBox().SelectedIndex(selIdx);
        }
        ScheduleMoreToggle().IsOn(g_Settings.scheduleMoreEnabled);
        ScheduleMoreStatusText().Text(g_Settings.scheduleMoreEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleMoreCountComboBox().SelectedIndex((std::clamp)(g_Settings.scheduleMoreCount, 1, 10) - 1);
        for (int i = 0; i < static_cast<int>(m_scheduleExtraSlotsUI.size()) && i < 10; ++i)
        {
            const auto& slot = g_Settings.scheduleExtraSlots[i];
            int clampedSlotB = (std::clamp)(slot.brightness, schedMinB, schedMaxB);
            m_scheduleExtraSlotsUI[i].slider.Minimum(schedMinB);
            m_scheduleExtraSlotsUI[i].slider.Maximum(schedMaxB);
            m_scheduleExtraSlotsUI[i].numberBox.Minimum(schedMinB);
            m_scheduleExtraSlotsUI[i].numberBox.Maximum(schedMaxB);
            m_scheduleExtraSlotsUI[i].slider.Value(clampedSlotB);
            m_scheduleExtraSlotsUI[i].numberBox.Value(clampedSlotB);
            m_scheduleExtraSlotsUI[i].timePicker.Time(std::chrono::hours(slot.hour) + std::chrono::minutes(slot.minute));
        }
        ApplyScheduleMoreBrightnessButton().IsEnabled(false);
        ScheduleDayTimePicker().Time(std::chrono::hours(g_Settings.scheduleDayHour) + std::chrono::minutes(g_Settings.scheduleDayMinute));
        ScheduleNightTimePicker().Time(std::chrono::hours(g_Settings.scheduleNightHour) + std::chrono::minutes(g_Settings.scheduleNightMinute));

        // Load Schedule Mode & Levels on Energy Saver
        ScheduleEnergyModeComboBox().SelectedIndex(g_Settings.scheduleEnergyMode == 2 ? 1 : 0);
        int clampedEDay = (std::clamp)(g_Settings.scheduleEnergyDayBrightness, schedMinB, schedMaxB);
        int clampedENight = (std::clamp)(g_Settings.scheduleEnergyNightBrightness, schedMinB, schedMaxB);
        ScheduleEnergyDayBrightnessSlider().Minimum(schedMinB);
        ScheduleEnergyDayBrightnessSlider().Maximum(schedMaxB);
        ScheduleEnergyDayBrightnessNumberBox().Minimum(schedMinB);
        ScheduleEnergyDayBrightnessNumberBox().Maximum(schedMaxB);
        ScheduleEnergyNightBrightnessSlider().Minimum(schedMinB);
        ScheduleEnergyNightBrightnessSlider().Maximum(schedMaxB);
        ScheduleEnergyNightBrightnessNumberBox().Minimum(schedMinB);
        ScheduleEnergyNightBrightnessNumberBox().Maximum(schedMaxB);
        ScheduleEnergyDayBrightnessSlider().Value(clampedEDay);
        ScheduleEnergyDayBrightnessNumberBox().Value(clampedEDay);
        ScheduleEnergyNightBrightnessSlider().Value(clampedENight);
        ScheduleEnergyNightBrightnessNumberBox().Value(clampedENight);
        ApplyScheduleEnergyBrightnessButton().IsEnabled(false);
        ScheduleEnergyMoreToggle().IsOn(g_Settings.scheduleEnergyMoreEnabled);
        ScheduleEnergyMoreStatusText().Text(g_Settings.scheduleEnergyMoreEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleUseEnergyLevelsToggle().IsOn(g_Settings.scheduleUseEnergyLevelsOnPowerRules);
        ScheduleUseEnergyLevelsStatusText().Text(g_Settings.scheduleUseEnergyLevelsOnPowerRules ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleEnergyMoreCountComboBox().SelectedIndex((std::clamp)(g_Settings.scheduleEnergyMoreCount, 1, 10) - 1);
        for (int i = 0; i < static_cast<int>(m_scheduleEnergyExtraSlotsUI.size()) && i < 10; ++i)
        {
            const auto& slot = g_Settings.scheduleEnergyExtraSlots[i];
            int clampedSlotB = (std::clamp)(slot.brightness, schedMinB, schedMaxB);
            m_scheduleEnergyExtraSlotsUI[i].slider.Minimum(schedMinB);
            m_scheduleEnergyExtraSlotsUI[i].slider.Maximum(schedMaxB);
            m_scheduleEnergyExtraSlotsUI[i].numberBox.Minimum(schedMinB);
            m_scheduleEnergyExtraSlotsUI[i].numberBox.Maximum(schedMaxB);
            m_scheduleEnergyExtraSlotsUI[i].slider.Value(clampedSlotB);
            m_scheduleEnergyExtraSlotsUI[i].numberBox.Value(clampedSlotB);
            m_scheduleEnergyExtraSlotsUI[i].timePicker.Time(std::chrono::hours(slot.hour) + std::chrono::minutes(slot.minute));
        }
        ApplyScheduleEnergyMoreBrightnessButton().IsEnabled(false);
        ScheduleEnergyDayTimePicker().Time(std::chrono::hours(g_Settings.scheduleEnergyDayHour) + std::chrono::minutes(g_Settings.scheduleEnergyDayMinute));
        ScheduleEnergyNightTimePicker().Time(std::chrono::hours(g_Settings.scheduleEnergyNightHour) + std::chrono::minutes(g_Settings.scheduleEnergyNightMinute));
        ScheduleSunSourceComboBox().SelectedIndex(g_Settings.scheduleSunSource == 1 ? 1 : 0);
        ScheduleLatNumberBox().Value(g_Settings.scheduleLatitude);
        ScheduleLonNumberBox().Value(g_Settings.scheduleLongitude);
        ScheduleSunriseOffsetNumberBox().Value(g_Settings.scheduleSunriseOffset);
        ScheduleSunsetOffsetNumberBox().Value(g_Settings.scheduleSunsetOffset);

        // Power & Battery Rules
        auto loadBoundedPair = [schedMinB, schedMaxB](
            winrt::Microsoft::UI::Xaml::Controls::Slider const& slider,
            winrt::Microsoft::UI::Xaml::Controls::NumberBox const& numberBox,
            int val)
        {
            slider.Minimum(schedMinB);
            slider.Maximum(schedMaxB);
            numberBox.Minimum(schedMinB);
            numberBox.Maximum(schedMaxB);
            int clamped = (std::clamp)(val, schedMinB, schedMaxB);
            slider.Value(clamped);
            numberBox.Value(clamped);
        };
        ScheduleBatteryToggle().IsOn(g_Settings.scheduleBatteryEnabled);
        ScheduleBatteryStatusText().Text(g_Settings.scheduleBatteryEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleBatteryShowOsdToggle().IsOn(g_Settings.scheduleBatteryShowOsd);
        ScheduleBatteryShowOsdStatusText().Text(g_Settings.scheduleBatteryShowOsd ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleBatteryRestoreModeComboBox().SelectedIndex((std::clamp)(g_Settings.scheduleBatteryRestoreMode, 0, 2));
        loadBoundedPair(ScheduleBatteryBrightnessSlider(), ScheduleBatteryBrightnessNumberBox(), g_Settings.scheduleBatteryBrightness);
        loadBoundedPair(ScheduleBatteryRestoreBrightnessSlider(), ScheduleBatteryRestoreBrightnessNumberBox(), g_Settings.scheduleBatteryRestoreBrightness);

        ScheduleEnergySaverToggle().IsOn(g_Settings.scheduleEnergySaverEnabled);
        ScheduleEnergySaverStatusText().Text(g_Settings.scheduleEnergySaverEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleEnergySaverShowOsdToggle().IsOn(g_Settings.scheduleEnergySaverShowOsd);
        ScheduleEnergySaverShowOsdStatusText().Text(g_Settings.scheduleEnergySaverShowOsd ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        ScheduleEnergySaverRestoreModeComboBox().SelectedIndex((std::clamp)(g_Settings.scheduleEnergySaverRestoreMode, 0, 2));
        loadBoundedPair(ScheduleEnergySaverBrightnessSlider(), ScheduleEnergySaverBrightnessNumberBox(), g_Settings.scheduleEnergySaverBrightness);
        loadBoundedPair(ScheduleEnergySaverRestoreBrightnessSlider(), ScheduleEnergySaverRestoreBrightnessNumberBox(), g_Settings.scheduleEnergySaverRestoreBrightness);

        UpdateScheduleVisibility();
        UpdateScheduleSunPreview();

        // Start with Windows
        bool isInstalled = AppSettings::IsInstalledInProgramFiles();
        bool startWithWin = AppSettings::IsStartWithWindowsEnabled();
        StartWithWindowsToggle().IsEnabled(isInstalled);
        StartWithWindowsToggle().IsOn(startWithWin);
        StartWithWindowsStatusText().Text(startWithWin ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        // Flyout Handle Colors
        auto loadColorToUI = [](
            winrt::Microsoft::UI::Xaml::Controls::ColorPicker const& picker,
            winrt::Microsoft::UI::Xaml::Controls::TextBox const& textBox,
            winrt::Microsoft::UI::Xaml::Controls::Border const& preview,
            COLORREF col)
        {
            auto c = winrt::Microsoft::UI::ColorHelper::FromArgb(255, GetRValue(col), GetGValue(col), GetBValue(col));
            picker.Color(c);
            textBox.Text(AppSettings::FormatColor(col));
            preview.Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(c));
        };

        // Accent Colors
        loadColorToUI(OverlayAccentColorPicker(), OverlayAccentColorTextBox(), OverlayAccentColorPreview(), g_Settings.overlayAccentColor);
        loadColorToUI(OverlayDarkColorPicker(), OverlayDarkColorTextBox(), OverlayDarkColorPreview(), g_Settings.overlayAccentColorDark);
        loadColorToUI(TrayIconColorPicker(), TrayIconColorTextBox(), TrayIconColorPreview(), g_Settings.trayIconColor);
        loadColorToUI(TrayIconDarkColorPicker(), TrayIconDarkColorTextBox(), TrayIconDarkColorPreview(), g_Settings.trayIconColorDark);

        FlyoutUseWindowsAccentToggle().IsOn(g_Settings.flyoutUseWindowsAccent);
        FlyoutUseWindowsAccentStatusText().Text(g_Settings.flyoutUseWindowsAccent ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        FlyoutDualColorToggle().IsOn(g_Settings.flyoutUseDualColors);
        FlyoutDualColorStatusText().Text(g_Settings.flyoutUseDualColors ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        FlyoutAccentColorCard().Visibility(g_Settings.flyoutUseWindowsAccent ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible);
        FlyoutDualColorCard().Visibility(g_Settings.flyoutUseWindowsAccent ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed : winrt::Microsoft::UI::Xaml::Visibility::Visible);
        FlyoutDarkColorCard().Visibility((!g_Settings.flyoutUseWindowsAccent && g_Settings.flyoutUseDualColors) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        FlyoutCustomAccentTitleText().Text(g_Settings.flyoutUseDualColors
            ? g_Loc.Get(L"Opt_TrayIconColorLight", L"Light Mode Color")
            : g_Loc.Get(L"Opt_FlyoutCustomAccent", L"Custom Accent Color"));
        loadColorToUI(FlyoutAccentColorPicker(), FlyoutAccentColorTextBox(), FlyoutAccentColorPreview(), g_Settings.flyoutAccentColor);
        loadColorToUI(FlyoutDarkColorPicker(), FlyoutDarkColorTextBox(), FlyoutDarkColorPreview(), g_Settings.flyoutAccentColorDark);

        FlyoutScrollEnabledToggle().IsOn(g_Settings.flyoutScrollEnabled);
        FlyoutScrollEnabledStatusText().Text(g_Settings.flyoutScrollEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        FlyoutScrollStepCard().Visibility(g_Settings.flyoutScrollEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        FlyoutScrollDelayCard().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);

        FlyoutScrollStepComboBox().SelectedIndex(stepToIndex(g_Settings.flyoutScrollStep));

        FlyoutKeyboardEnabledToggle().IsOn(g_Settings.flyoutKeyboardEnabled);
        FlyoutKeyboardEnabledStatusText().Text(g_Settings.flyoutKeyboardEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));

        FlyoutScrollDelayToggle().IsOn(g_Settings.flyoutScrollDelayEnabled);
        FlyoutScrollDelayStatusText().Text(g_Settings.flyoutScrollDelayEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        FlyoutScrollWaitTimeCard().Visibility(g_Settings.flyoutScrollDelayEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        FlyoutScrollDelaySlider().Value(g_Settings.flyoutScrollDelayMs);
        FlyoutScrollDelayNumberBox().Value(g_Settings.flyoutScrollDelayMs);

        FlyoutButtonDelayToggle().IsOn(g_Settings.flyoutButtonDelayEnabled);
        FlyoutButtonDelayStatusText().Text(g_Settings.flyoutButtonDelayEnabled ? g_Loc.Get(L"Common_On", L"On") : g_Loc.Get(L"Common_Off", L"Off"));
        FlyoutButtonWaitTimeCard().Visibility(g_Settings.flyoutButtonDelayEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        FlyoutButtonDelaySlider().Value(g_Settings.flyoutButtonDelayMs);
        FlyoutButtonDelayNumberBox().Value(g_Settings.flyoutButtonDelayMs);

        UpdateMonitorsSelectionUI();

        m_isUpdatingUI = false;
    }

    void SettingsWindow::OnDisplayChanged()
    {
        try
        {
            PopulateMonitorsInfo(true);
            SetupBackdrop();
        }
        catch (...)
        {
        }
    }

    void SettingsWindow::UpdateScheduleVisibility()
    {
        bool enabled = g_Settings.scheduleEnabled;
        bool isCustom = (g_Settings.scheduleMode == 1);
        bool isSun = (g_Settings.scheduleMode == 2);
        bool isLocService = (g_Settings.scheduleSunSource == 0);

        ScheduleShowOsdCard().Visibility(enabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleGradualCard().Visibility(enabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleGradualDurationCard().Visibility((enabled && g_Settings.scheduleGradualEnabled) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleMoreCard().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
        ScheduleTimelineCard().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
        UpdateScheduleTimelineTimer();
        ScheduleBrightnessSection().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
        CustomScheduleSection().Visibility(isCustom ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleMoreSection().Visibility(g_Settings.scheduleMoreEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        int extraCount = (std::clamp)(g_Settings.scheduleMoreCount, 1, 10);
        for (int i = 0; i < static_cast<int>(m_scheduleExtraSlotsUI.size()); ++i)
        {
            m_scheduleExtraSlotsUI[i].container.Visibility((i < extraCount)
                ? winrt::Microsoft::UI::Xaml::Visibility::Visible
                : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        }
        bool isEnergyCustom = (g_Settings.scheduleEnergyMode == 1);
        bool isEnergySun = (g_Settings.scheduleEnergyMode == 2);
        bool batteryCustomTime = (g_Settings.scheduleBatteryEnabled && g_Settings.scheduleBatteryRestoreMode == 2);
        bool energySaverCustomTime = (g_Settings.scheduleEnergySaverEnabled && g_Settings.scheduleEnergySaverRestoreMode == 2);
        bool showLevelsCard = enabled || batteryCustomTime || energySaverCustomTime;
        bool showEnergyLevelsCard = batteryCustomTime || energySaverCustomTime;
        bool showSunCard = (showLevelsCard && isSun) || (showEnergyLevelsCard && isEnergySun);
        ScheduleLevelsSubcard().Visibility(showLevelsCard ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleEnergySaverLevelsSubcard().Visibility(showEnergyLevelsCard ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleUseEnergyLevelsCard().Visibility((enabled && showEnergyLevelsCard) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleLocationSubcard().Visibility(showSunCard ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleTimeLocationShortcutCard().Visibility(enabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleLevelsLocationShortcutCard().Visibility(isSun ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleEnergyLevelsLocationShortcutCard().Visibility(isEnergySun ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleBatteryLocationShortcutCard().Visibility(batteryCustomTime ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleBatteryEnergySaverLevelsShortcutCard().Visibility(batteryCustomTime ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleEnergySaverLocationShortcutCard().Visibility(energySaverCustomTime ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleEnergySaverEnergyLevelsShortcutCard().Visibility(energySaverCustomTime ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleLocationStatusCard().Visibility(isLocService ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleLatCard().Visibility(!isLocService ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleLonCard().Visibility(!isLocService ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);

        CustomScheduleEnergySection().Visibility(isEnergyCustom ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleEnergyMoreSection().Visibility(g_Settings.scheduleEnergyMoreEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        int energyExtraCount = (std::clamp)(g_Settings.scheduleEnergyMoreCount, 1, 10);
        for (int i = 0; i < static_cast<int>(m_scheduleEnergyExtraSlotsUI.size()); ++i)
        {
            m_scheduleEnergyExtraSlotsUI[i].container.Visibility((i < energyExtraCount)
                ? winrt::Microsoft::UI::Xaml::Visibility::Visible
                : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        }

        ScheduleBatteryDetailsPanel().Visibility(g_Settings.scheduleBatteryEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        bool batteryUsesEnergySchedule = (g_Settings.scheduleBatteryRestoreMode == 2 && g_Settings.scheduleUseEnergyLevelsOnPowerRules);
        ScheduleBatteryBrightnessCard().Visibility((g_Settings.scheduleBatteryEnabled && !batteryUsesEnergySchedule) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleBatteryBrightnessTitleText().Text(g_Loc.Get(L"Opt_ScheduleBatteryBrightness", L"Battery Brightness (%)"));
        ScheduleBatteryBrightnessDescText().Text(g_Loc.Get(L"Desc_ScheduleBatteryBrightness", L"Target brightness while on battery power"));
        ScheduleBatteryRestoreBrightnessCard().Visibility((g_Settings.scheduleBatteryEnabled && g_Settings.scheduleBatteryRestoreMode == 1) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleEnergySaverDetailsPanel().Visibility(g_Settings.scheduleEnergySaverEnabled ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        bool energySaverUsesEnergySchedule = (g_Settings.scheduleEnergySaverRestoreMode == 2 && g_Settings.scheduleUseEnergyLevelsOnPowerRules);
        ScheduleEnergySaverBrightnessCard().Visibility((g_Settings.scheduleEnergySaverEnabled && !energySaverUsesEnergySchedule) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        ScheduleEnergySaverBrightnessTitleText().Text(g_Loc.Get(L"Opt_ScheduleEnergySaverBrightness", L"Energy Saver Brightness (%)"));
        ScheduleEnergySaverBrightnessDescText().Text(g_Loc.Get(L"Desc_ScheduleEnergySaverBrightness", L"Target brightness while Energy Saver is enabled"));
        ScheduleEnergySaverRestoreBrightnessCard().Visibility((g_Settings.scheduleEnergySaverEnabled && g_Settings.scheduleEnergySaverRestoreMode == 1) ? winrt::Microsoft::UI::Xaml::Visibility::Visible : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        UpdateScheduleTimeline();
    }

    void SettingsWindow::UpdateScheduleSunPreview()
    {
        wchar_t locBuf[96];
        swprintf_s(locBuf, L"%.4f, %.4f", g_Settings.scheduleLatitude, g_Settings.scheduleLongitude);
        ScheduleLocationText().Text(locBuf);

        auto info = ScheduleManager::GetTodaySunInfo(
            g_Settings.scheduleLatitude,
            g_Settings.scheduleLongitude,
            g_Settings.scheduleSunriseOffset,
            g_Settings.scheduleSunsetOffset);
        if (info.valid)
        {
            std::wstring sunText;
            if (g_Settings.scheduleSunriseOffset != 0 || g_Settings.scheduleSunsetOffset != 0)
            {
                std::wstring fmt = g_Loc.Get(L"Schedule_SunPreviewEffective", L"Sunrise: %02d:%02d  |  Sunset: %02d:%02d  (Effective: %02d:%02d  |  %02d:%02d)");
                sunText = LocalizationManager::Format(fmt, {
                    std::to_wstring(info.riseHour), std::to_wstring(info.riseMin),
                    std::to_wstring(info.setHour), std::to_wstring(info.setMin),
                    std::to_wstring(info.effectiveRiseHour), std::to_wstring(info.effectiveRiseMin),
                    std::to_wstring(info.effectiveSetHour), std::to_wstring(info.effectiveSetMin) });
            }
            else
            {
                std::wstring fmt = g_Loc.Get(L"Schedule_SunPreview", L"Sunrise: %02d:%02d  |  Sunset: %02d:%02d");
                sunText = LocalizationManager::Format(fmt, {
                    std::to_wstring(info.riseHour), std::to_wstring(info.riseMin),
                    std::to_wstring(info.setHour), std::to_wstring(info.setMin) });
            }
            ScheduleSunTimesText().Text(sunText);
        }
        else if (info.isPolarDay)
        {
            ScheduleSunTimesText().Text(g_Loc.Get(L"Schedule_PolarDay", L"Polar day (always daytime, no sunset)"));
        }
        else if (info.isPolarNight)
        {
            ScheduleSunTimesText().Text(g_Loc.Get(L"Schedule_PolarNight", L"Polar night (always nighttime, no sunrise)"));
        }
        else
        {
            ScheduleSunTimesText().Text(g_Loc.Get(L"Schedule_SunUnavailable", L"Unable to calculate solar times for these coordinates."));
        }
        UpdateScheduleTimeline();
    }

    void SettingsWindow::UpdateScheduleTimeline()
    {
        RenderScheduleTimeline(false);
        RenderScheduleTimeline(true);
    }

    void SettingsWindow::RenderScheduleTimeline(bool isEnergy)
    {
        auto canvas = isEnergy ? ScheduleEnergyTimelineCanvas() : ScheduleTimelineCanvas();
        if (!canvas) return;
        canvas.Children().Clear();

        double width = canvas.ActualWidth();
        double height = canvas.ActualHeight();
        if (width < 20.0 || height < 20.0)
        {
            return;
        }

        int minB = 0, maxB = 100;
        if (!m_selectedConfigMonitorId.empty())
        {
            g_MonitorManager.GetTargetBounds(m_selectedConfigMonitorId, minB, maxB);
        }
        minB = (std::max)(0, minB);
        maxB = (std::min)(100, maxB);
        if (minB > maxB) { minB = 0; maxB = 100; }

        int mode = isEnergy ? g_Settings.scheduleEnergyMode : g_Settings.scheduleMode;
        int dayH = isEnergy ? g_Settings.scheduleEnergyDayHour : g_Settings.scheduleDayHour;
        int dayMin = isEnergy ? g_Settings.scheduleEnergyDayMinute : g_Settings.scheduleDayMinute;
        int nightH = isEnergy ? g_Settings.scheduleEnergyNightHour : g_Settings.scheduleNightHour;
        int nightMin = isEnergy ? g_Settings.scheduleEnergyNightMinute : g_Settings.scheduleNightMinute;
        bool moreEnabled = isEnergy ? g_Settings.scheduleEnergyMoreEnabled : g_Settings.scheduleMoreEnabled;
        int moreCount = isEnergy ? g_Settings.scheduleEnergyMoreCount : g_Settings.scheduleMoreCount;
        const auto& extraSlots = isEnergy ? g_Settings.scheduleEnergyExtraSlots : g_Settings.scheduleExtraSlots;
        const auto& extraSlotsUI = isEnergy ? m_scheduleEnergyExtraSlotsUI : m_scheduleExtraSlotsUI;
        auto daySlider = isEnergy ? ScheduleEnergyDayBrightnessSlider() : ScheduleDayBrightnessSlider();
        auto nightSlider = isEnergy ? ScheduleEnergyNightBrightnessSlider() : ScheduleNightBrightnessSlider();
        auto nowText = isEnergy ? ScheduleEnergyTimelineNowText() : ScheduleTimelineNowText();

        int dayB = (std::clamp)(static_cast<int>(std::round(daySlider.Value())), minB, maxB);
        int nightB = (std::clamp)(static_cast<int>(std::round(nightSlider.Value())), minB, maxB);

        struct TimelinePoint
        {
            int minute;
            int priority;
            int brightness;
            std::wstring label;
            int kind; // 0=night, 1=day, 2=extra
            int slotIndex;
        };
        std::vector<TimelinePoint> pts;
        pts.reserve(12);

        if (mode == 1)
        {
            auto dayTp = isEnergy ? ScheduleEnergyDayTimePicker() : ScheduleDayTimePicker();
            auto nightTp = isEnergy ? ScheduleEnergyNightTimePicker() : ScheduleNightTimePicker();
            int uiDayM = dayTp
                ? static_cast<int>(std::chrono::duration_cast<std::chrono::minutes>(dayTp.Time()).count())
                : (dayH * 60 + dayMin);
            int uiNightM = nightTp
                ? static_cast<int>(std::chrono::duration_cast<std::chrono::minutes>(nightTp.Time()).count())
                : (nightH * 60 + nightMin);
            int dayM = (std::clamp)(uiDayM, 0, 1439);
            int nightM = (std::clamp)(uiNightM, 0, 1439);
            pts.push_back({ dayM, 0, dayB, g_Loc.Get(L"Opt_ScheduleDayStart", L"Daytime Start Time"), 1, -1 });
            pts.push_back({ nightM, 1, nightB, g_Loc.Get(L"Opt_ScheduleNightStart", L"Nighttime Start Time"), 0, -1 });
        }
        else if (mode == 2)
        {
            auto info = ScheduleManager::GetTodaySunInfo(
                g_Settings.scheduleLatitude,
                g_Settings.scheduleLongitude,
                g_Settings.scheduleSunriseOffset,
                g_Settings.scheduleSunsetOffset);
            if (info.valid)
            {
                int riseM = info.effectiveRiseHour * 60 + info.effectiveRiseMin;
                int setM = info.effectiveSetHour * 60 + info.effectiveSetMin;
                pts.push_back({ riseM, 0, dayB, g_Loc.Get(L"Opt_ScheduleDayBrightness", L"Daytime Brightness (%)"), 1, -1 });
                pts.push_back({ setM, 1, nightB, g_Loc.Get(L"Opt_ScheduleNightBrightness", L"Nighttime Brightness (%)"), 0, -1 });
            }
            else
            {
                int fallbackB = info.isPolarDay ? dayB : nightB;
                int fallbackState = info.isPolarDay ? 1 : 0;
                pts.push_back({ 0, 0, fallbackB, g_Loc.Get(L"Opt_ScheduleMode", L"Automatic Schedule"), fallbackState, -1 });
            }
        }

        if (moreEnabled)
        {
            int count = (std::clamp)(moreCount, 1, 10);
            std::wstring slotFmt = g_Loc.Get(L"Opt_ScheduleExtraSlot", L"Schedule #%d");
            for (int i = 0; i < count; ++i)
            {
                const auto& slot = extraSlots[i];
                int m = (i < static_cast<int>(extraSlotsUI.size()) && extraSlotsUI[i].timePicker)
                    ? (std::clamp)(static_cast<int>(std::chrono::duration_cast<std::chrono::minutes>(extraSlotsUI[i].timePicker.Time()).count()), 0, 1439)
                    : ((std::clamp)(slot.hour, 0, 23) * 60 + (std::clamp)(slot.minute, 0, 59));
                int b = (i < static_cast<int>(extraSlotsUI.size()))
                    ? (std::clamp)(static_cast<int>(std::round(extraSlotsUI[i].slider.Value())), minB, maxB)
                    : (std::clamp)(slot.brightness, minB, maxB);
                pts.push_back({ m, 2 + i, b, LocalizationManager::Format(slotFmt, { std::to_wstring(i + 1) }), 2, i });
            }
        }

        if (pts.empty()) return;

        std::sort(pts.begin(), pts.end(), [](const TimelinePoint& a, const TimelinePoint& b)
        {
            if (a.minute != b.minute) return a.minute < b.minute;
            return a.priority < b.priority;
        });

        // Deduplicate identical minutes (highest priority wins)
        std::vector<TimelinePoint> uniquePts;
        uniquePts.reserve(pts.size());
        for (const auto& p : pts)
        {
            if (!uniquePts.empty() && uniquePts.back().minute == p.minute)
            {
                uniquePts.back() = p;
            }
            else
            {
                uniquePts.push_back(p);
            }
        }

        auto textPrimaryBrush = TryGetThemeBrush(L"TextFillColorPrimaryBrush");
        auto accentCol = ThemeHelper::GetAccentColors().GetForTheme(!ThemeHelper::IsAppInDarkMode(g_Settings.appTheme));
        auto fillBrush = winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(
            winrt::Microsoft::UI::ColorHelper::FromArgb(56, GetRValue(accentCol), GetGValue(accentCol), GetBValue(accentCol)));
        auto lineBrush = winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(
            winrt::Microsoft::UI::ColorHelper::FromArgb(255, GetRValue(accentCol), GetGValue(accentCol), GetBValue(accentCol)));

        const double padY = 6.0;
        const double plotH = (std::max)(10.0, height - padY * 2.0);
        auto bToY = [padY, plotH](int b) -> double
        {
            return padY + plotH * (1.0 - (std::clamp)(b, 0, 100) / 100.0);
        };
        auto mToX = [width](int m) -> double
        {
            return width * ((std::clamp)(m, 0, 1440) / 1440.0);
        };

        // Initial brightness at 00:00 wraps from the last transition of the day
        int curB = uniquePts.back().brightness;
        int curM = 0;

        for (size_t i = 0; i <= uniquePts.size(); ++i)
        {
            int nextM = (i < uniquePts.size()) ? uniquePts[i].minute : 1440;
            if (nextM > curM)
            {
                double x1 = mToX(curM);
                double x2 = mToX(nextM);
                double yTop = bToY(curB);
                double barH = (std::max)(2.0, height - yTop);

                winrt::Microsoft::UI::Xaml::Shapes::Rectangle fillRect;
                fillRect.Width((std::max)(1.0, x2 - x1));
                fillRect.Height(barH);
                fillRect.Fill(fillBrush);
                winrt::Microsoft::UI::Xaml::Controls::Canvas::SetLeft(fillRect, x1);
                winrt::Microsoft::UI::Xaml::Controls::Canvas::SetTop(fillRect, yTop);
                canvas.Children().Append(fillRect);

                winrt::Microsoft::UI::Xaml::Shapes::Rectangle topEdge;
                topEdge.Width((std::max)(1.0, x2 - x1));
                topEdge.Height(2.0);
                topEdge.Fill(lineBrush);
                winrt::Microsoft::UI::Xaml::Controls::Canvas::SetLeft(topEdge, x1);
                winrt::Microsoft::UI::Xaml::Controls::Canvas::SetTop(topEdge, yTop);
                canvas.Children().Append(topEdge);
            }
            if (i < uniquePts.size())
            {
                int nextB = uniquePts[i].brightness;
                if (nextB != curB)
                {
                    double tx = mToX(uniquePts[i].minute);
                    double y1 = bToY(curB);
                    double y2 = bToY(nextB);
                    double yMin = (std::min)(y1, y2);
                    double yMax = (std::max)(y1, y2);
                    winrt::Microsoft::UI::Xaml::Shapes::Rectangle stepEdge;
                    stepEdge.Width(2.0);
                    stepEdge.Height((std::max)(2.0, yMax - yMin + 2.0));
                    stepEdge.Fill(lineBrush);
                    winrt::Microsoft::UI::Xaml::Controls::Canvas::SetLeft(stepEdge, (std::clamp)(tx - 1.0, 0.0, (std::max)(0.0, width - 2.0)));
                    winrt::Microsoft::UI::Xaml::Controls::Canvas::SetTop(stepEdge, yMin);
                    canvas.Children().Append(stepEdge);
                }
                curB = nextB;
                curM = uniquePts[i].minute;
            }
        }

        // Current time ("Now") marker
        SYSTEMTIME st;
        GetLocalTime(&st);
        int nowM = st.wHour * 60 + st.wMinute;
        int nowB = uniquePts.back().brightness;
        for (const auto& p : uniquePts)
        {
            if (p.minute <= nowM) nowB = p.brightness;
            else break;
        }
        std::wstring nowFmt = g_Loc.Get(L"Label_ScheduleTimelineNow", L"Now: %02d:%02d (%d%%)");
        nowText.Text(LocalizationManager::Format(nowFmt, {
            std::to_wstring((int)st.wHour), std::to_wstring((int)st.wMinute), std::to_wstring(nowB) }));

        double nowX = mToX(nowM);
        winrt::Microsoft::UI::Xaml::Shapes::Rectangle nowLine;
        nowLine.Width(1.5);
        nowLine.Height(height);
        nowLine.Opacity(0.65);
        if (textPrimaryBrush) nowLine.Fill(textPrimaryBrush);
        winrt::Microsoft::UI::Xaml::Controls::Canvas::SetLeft(nowLine, nowX - 0.75);
        winrt::Microsoft::UI::Xaml::Controls::Canvas::SetTop(nowLine, 0);
        canvas.Children().Append(nowLine);

        // Interactive transition point markers with hover tooltips & drag support
        for (const auto& p : uniquePts)
        {
            double px = mToX(p.minute);
            double py = bToY(p.brightness);

            winrt::Microsoft::UI::Xaml::Shapes::Ellipse dot;
            dot.Width(10.0);
            dot.Height(10.0);
            dot.Fill(lineBrush);
            if (textPrimaryBrush)
            {
                dot.Stroke(textPrimaryBrush);
                dot.StrokeThickness(1.5);
            }
            winrt::Microsoft::UI::Xaml::Controls::Canvas::SetLeft(dot, (std::clamp)(px - 5.0, 0.0, (std::max)(0.0, width - 10.0)));
            winrt::Microsoft::UI::Xaml::Controls::Canvas::SetTop(dot, (std::clamp)(py - 5.0, 0.0, (std::max)(0.0, height - 10.0)));

            wchar_t timePctBuf[32];
            swprintf_s(timePctBuf, L" (%02d:%02d) - %d%%", p.minute / 60, p.minute % 60, p.brightness);
            std::wstring tipText = p.label + timePctBuf;
            winrt::Microsoft::UI::Xaml::Controls::ToolTipService::SetToolTip(dot, winrt::box_value(tipText));

            int dragKind = p.kind;
            int dragSlot = p.slotIndex;
            dot.PointerPressed([this, isEnergy, dragKind, dragSlot](auto&&, winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e)
            {
                m_isDraggingTimeline = true;
                m_draggingTimelineIsEnergy = isEnergy;
                m_draggingTimelineKind = dragKind;
                m_draggingTimelineSlot = dragSlot;
                auto targetCanvas = isEnergy ? ScheduleEnergyTimelineCanvas() : ScheduleTimelineCanvas();
                targetCanvas.CapturePointer(e.Pointer());
                e.Handled(true);
            });

            canvas.Children().Append(dot);
        }
    }

    void SettingsWindow::ApplyTimelineDrag(double x, double y, bool commit)
    {
        bool isEnergy = m_draggingTimelineIsEnergy;
        auto canvas = isEnergy ? ScheduleEnergyTimelineCanvas() : ScheduleTimelineCanvas();
        if (!canvas) return;
        double width = canvas.ActualWidth();
        double height = canvas.ActualHeight();
        if (width < 20.0 || height < 20.0) return;

        int minB = 0, maxB = 100;
        if (!m_selectedConfigMonitorId.empty())
        {
            g_MonitorManager.GetTargetBounds(m_selectedConfigMonitorId, minB, maxB);
        }
        minB = (std::max)(0, minB);
        maxB = (std::min)(100, maxB);
        if (minB > maxB) { minB = 0; maxB = 100; }

        const double padY = 6.0;
        const double plotH = (std::max)(10.0, height - padY * 2.0);
        double normY = 1.0 - (std::clamp)((y - padY) / plotH, 0.0, 1.0);
        int newB = (std::clamp)(static_cast<int>(std::round(normY * 100.0)), minB, maxB);

        double normX = (std::clamp)(x / width, 0.0, 1.0);
        int snappedMin = (std::clamp)(static_cast<int>(std::round((normX * 1440.0) / 5.0)) * 5, 0, 1435);
        int newH = snappedMin / 60;
        int newM = snappedMin % 60;

        int& mode = isEnergy ? g_Settings.scheduleEnergyMode : g_Settings.scheduleMode;
        int& dayHour = isEnergy ? g_Settings.scheduleEnergyDayHour : g_Settings.scheduleDayHour;
        int& dayMinute = isEnergy ? g_Settings.scheduleEnergyDayMinute : g_Settings.scheduleDayMinute;
        int& nightHour = isEnergy ? g_Settings.scheduleEnergyNightHour : g_Settings.scheduleNightHour;
        int& nightMinute = isEnergy ? g_Settings.scheduleEnergyNightMinute : g_Settings.scheduleNightMinute;
        int& dayBright = isEnergy ? g_Settings.scheduleEnergyDayBrightness : g_Settings.scheduleDayBrightness;
        int& nightBright = isEnergy ? g_Settings.scheduleEnergyNightBrightness : g_Settings.scheduleNightBrightness;
        auto& extraSlots = isEnergy ? g_Settings.scheduleEnergyExtraSlots : g_Settings.scheduleExtraSlots;
        auto& extraSlotsUI = isEnergy ? m_scheduleEnergyExtraSlotsUI : m_scheduleExtraSlotsUI;
        auto daySlider = isEnergy ? ScheduleEnergyDayBrightnessSlider() : ScheduleDayBrightnessSlider();
        auto dayNumberBox = isEnergy ? ScheduleEnergyDayBrightnessNumberBox() : ScheduleDayBrightnessNumberBox();
        auto nightSlider = isEnergy ? ScheduleEnergyNightBrightnessSlider() : ScheduleNightBrightnessSlider();
        auto nightNumberBox = isEnergy ? ScheduleEnergyNightBrightnessNumberBox() : ScheduleNightBrightnessNumberBox();
        auto dayTimePicker = isEnergy ? ScheduleEnergyDayTimePicker() : ScheduleDayTimePicker();
        auto nightTimePicker = isEnergy ? ScheduleEnergyNightTimePicker() : ScheduleNightTimePicker();
        auto applyBtn = isEnergy ? ApplyScheduleEnergyBrightnessButton() : ApplyScheduleBrightnessButton();
        auto applyMoreBtn = isEnergy ? ApplyScheduleEnergyMoreBrightnessButton() : ApplyScheduleMoreBrightnessButton();

        bool prev = m_isUpdatingUI;
        m_isUpdatingUI = true;
        if (m_draggingTimelineKind == 1)
        {
            daySlider.Value(newB);
            dayNumberBox.Value(newB);
            if (mode == 1)
            {
                dayTimePicker.Time(std::chrono::hours(newH) + std::chrono::minutes(newM));
            }
            if (commit)
            {
                if (mode == 1)
                {
                    dayHour = newH;
                    dayMinute = newM;
                }
                dayBright = newB;
                int otherUi = static_cast<int>(std::round(nightSlider.Value()));
                applyBtn.IsEnabled(otherUi != nightBright);
            }
        }
        else if (m_draggingTimelineKind == 0)
        {
            nightSlider.Value(newB);
            nightNumberBox.Value(newB);
            if (mode == 1)
            {
                nightTimePicker.Time(std::chrono::hours(newH) + std::chrono::minutes(newM));
            }
            if (commit)
            {
                if (mode == 1)
                {
                    nightHour = newH;
                    nightMinute = newM;
                }
                nightBright = newB;
                int otherUi = static_cast<int>(std::round(daySlider.Value()));
                applyBtn.IsEnabled(otherUi != dayBright);
            }
        }
        else if (m_draggingTimelineKind == 2 &&
                 m_draggingTimelineSlot >= 0 &&
                 m_draggingTimelineSlot < 10 &&
                 m_draggingTimelineSlot < static_cast<int>(extraSlotsUI.size()))
        {
            int idx = m_draggingTimelineSlot;
            extraSlotsUI[idx].timePicker.Time(std::chrono::hours(newH) + std::chrono::minutes(newM));
            extraSlotsUI[idx].slider.Value(newB);
            extraSlotsUI[idx].numberBox.Value(newB);
            if (commit)
            {
                extraSlots[idx].hour = newH;
                extraSlots[idx].minute = newM;
                extraSlots[idx].brightness = newB;
                int count = (std::clamp)(isEnergy ? g_Settings.scheduleEnergyMoreCount : g_Settings.scheduleMoreCount, 0, 10);
                bool dirty = false;
                for (int i = 0; i < count && i < static_cast<int>(extraSlotsUI.size()); ++i)
                {
                    if (static_cast<int>(std::round(extraSlotsUI[i].slider.Value())) != extraSlots[i].brightness)
                    {
                        dirty = true;
                        break;
                    }
                }
                applyMoreBtn.IsEnabled(dirty);
            }
        }
        m_isUpdatingUI = prev;

        if (commit)
        {
            ApplyAndSave();
            if (isEnergy) ScheduleManager::CheckPowerRules(true);
            else ScheduleManager::Refresh();
        }
        RenderScheduleTimeline(isEnergy);
    }

    winrt::fire_and_forget SettingsWindow::DetectScheduleLocationAsync()
    {
        auto weak = get_weak();
        auto dispatcher = DispatcherQueue();
        winrt::apartment_context uiThread;
        std::wstring initialMonitorId = m_selectedConfigMonitorId;
        const uint64_t gen = ++m_locationDetectGeneration;
        bool showError = false;
        try
        {
            auto access = co_await winrt::Windows::Devices::Geolocation::Geolocator::RequestAccessAsync();
            if (access == winrt::Windows::Devices::Geolocation::GeolocationAccessStatus::Allowed)
            {
                winrt::Windows::Devices::Geolocation::Geolocator geolocator;
                auto pos = co_await geolocator.GetGeopositionAsync();
                co_await uiThread;
                auto self = weak.get();
                if (!self || self->m_isClosing || self->m_isAppExiting || gen != self->m_locationDetectGeneration) co_return;
                double lat = pos.Coordinate().Point().Position().Latitude;
                double lon = pos.Coordinate().Point().Position().Longitude;
                if (!std::isfinite(lat) || !std::isfinite(lon) ||
                    lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0 ||
                    (std::abs(lat) < 0.0001 && std::abs(lon) < 0.0001))
                {
                    self->ScheduleLocationText().Text(g_Loc.Get(L"Schedule_LocationDetectFailed", L"Could not detect location (using saved coordinates)"));
                    co_return;
                }
                if (!initialMonitorId.empty() && _wcsicmp(initialMonitorId.c_str(), self->m_selectedConfigMonitorId.c_str()) != 0)
                {
                    {
                        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                        auto& targetCfg = g_Settings.GetOrCreateMonitorConfig(initialMonitorId);
                        targetCfg.scheduleLatitude = lat;
                        targetCfg.scheduleLongitude = lon;
                    }
                    g_Settings.Save();
                    ScheduleManager::Refresh();
                    co_return;
                }
                g_Settings.scheduleLatitude = lat;
                g_Settings.scheduleLongitude = lon;
                bool prev = self->m_isUpdatingUI;
                self->m_isUpdatingUI = true;
                self->ScheduleLatNumberBox().Value(lat);
                self->ScheduleLonNumberBox().Value(lon);
                self->m_isUpdatingUI = prev;
                self->UpdateScheduleSunPreview();
                self->ApplyAndSave();
                ScheduleManager::Refresh();
            }
            else
            {
                co_await uiThread;
                auto self = weak.get();
                if (self && !self->m_isClosing && !self->m_isAppExiting && gen == self->m_locationDetectGeneration)
                {
                    self->ScheduleLocationText().Text(g_Loc.Get(L"Schedule_LocationPermissionDenied", L"Location permission denied (using saved coordinates)"));
                }
            }
        }
        catch (...)
        {
            showError = true;
        }
        if (showError && dispatcher)
        {
            dispatcher.TryEnqueue([weak, gen]() {
                auto self = weak.get();
                if (self && !self->m_isClosing && !self->m_isAppExiting && gen == self->m_locationDetectGeneration)
                {
                    self->ScheduleLocationText().Text(g_Loc.Get(L"Schedule_LocationDetectFailed", L"Could not detect location (using saved coordinates)"));
                }
            });
        }
    }
}

void ShowSettingsWindow()
{
    if (s_settingsWindow)
    {
        auto impl = winrt::get_self<winrt::ClickBrightness::implementation::SettingsWindow>(s_settingsWindow);
        if (impl && impl->IsClosing())
        {
            s_settingsWindow = nullptr;
        }
    }

    if (!s_settingsWindow)
    {
        s_settingsWindow = winrt::make<winrt::ClickBrightness::implementation::SettingsWindow>();
    }

    auto impl = winrt::get_self<winrt::ClickBrightness::implementation::SettingsWindow>(s_settingsWindow);
    if (impl)
    {
        impl->ShowWindow();
        g_MonitorManager.RefreshExternalPowerStatesAsync();
    }
}

void ShowSettingsAboutPage()
{
    ShowSettingsWindow();
    if (s_settingsWindow)
    {
        auto impl = winrt::get_self<winrt::ClickBrightness::implementation::SettingsWindow>(s_settingsWindow);
        if (impl)
        {
            impl->ShowAboutPage();
        }
    }
}

void StopSettingsReinitThread()
{
    s_settingsReinitStopping.store(true, std::memory_order_release);
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(s_settingsReinitMutex);
        s_settingsReinitRerun = false;
        s_settingsReinitPendingCbs.clear();
        if (s_settingsReinitThread.joinable())
        {
            toJoin = std::move(s_settingsReinitThread);
        }
    }
    if (toJoin.joinable())
    {
        toJoin.join();
    }
}

void CloseSettingsWindow()
{
    if (s_settingsWindow)
    {
        try
        {
            auto impl = winrt::get_self<winrt::ClickBrightness::implementation::SettingsWindow>(s_settingsWindow);
            if (impl)
            {
                impl->SetExiting(true);
                impl->StopCapture(false);
                impl->SetClosing(true);
                try { impl->SystemBackdrop(nullptr); } catch (...) {}
            }
            s_settingsWindow.Close();
            s_settingsWindow = nullptr;
        }
        catch (...) {}
    }
}

void FlushSettingsPendingSave()
{
    if (s_settingsWindow)
    {
        auto impl = winrt::get_self<winrt::ClickBrightness::implementation::SettingsWindow>(s_settingsWindow);
        if (impl && !impl->IsClosing())
        {
            impl->FlushPendingSave();
        }
    }
}

void OnSettingsThemeChanged()
{
    if (s_settingsWindow)
    {
        auto impl = winrt::get_self<winrt::ClickBrightness::implementation::SettingsWindow>(s_settingsWindow);
        if (impl && !impl->IsClosing())
        {
            auto dq = impl->DispatcherQueue();
            if (dq && !dq.HasThreadAccess())
            {
                auto weak = impl->get_weak();
                dq.TryEnqueue([weak]()
                {
                    if (auto strong = weak.get(); strong && !strong->IsClosing())
                    {
                        strong->ApplyTheme();
                    }
                });
            }
            else
            {
                impl->ApplyTheme();
            }
        }
    }
}

void OnSettingsDisplayChanged()
{
    if (s_settingsWindow)
    {
        auto impl = winrt::get_self<winrt::ClickBrightness::implementation::SettingsWindow>(s_settingsWindow);
        if (impl && !impl->IsClosing())
        {
            impl->OnDisplayChanged();
        }
    }
}
