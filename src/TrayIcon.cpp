#include "TrayIcon.h"
#include "Settings.h"
#include "MonitorManager.h"
#include "LocalizationManager.h"
#include "ThemeHelper.h"
#include "App.xaml.h"
#include "resource.h"
#include "DpiHelper.h"
#include "version.h"
#include <strsafe.h>
#include <memory>
#include <microsoft.ui.xaml.window.h>
#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.Windows.Storage.Pickers.h>
#include <dwmapi.h>
#include <thread>
#include <mutex>
#include <condition_variable>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

TrayIcon g_TrayIcon;

static winrt::Microsoft::UI::Xaml::Window s_trayMenuWindow{ nullptr };
static winrt::Microsoft::UI::Xaml::Controls::Grid s_trayMenuRoot{ nullptr };
static winrt::Microsoft::UI::Xaml::Controls::MenuFlyout s_trayMenuFlyout{ nullptr };
static HWND s_hTrayMenuWnd = NULL;
static std::atomic<bool> s_isMenuOpen{ false };
static std::atomic<ULONGLONG> s_lastMenuCloseTick{ 0 };
static HHOOK s_hTrayWheelHook = NULL;
static std::thread s_wheelHookThread;
static DWORD s_wheelHookThreadId = 0;
static std::mutex s_wheelHookCtrlMutex;
static std::condition_variable s_wheelHookReadyCv;
static bool s_wheelHookReady = false;
static bool s_wheelHookActive = false;

struct MainTrayKeyBinding {
    UINT token;
    std::wstring targetMonitorId;
    UINT key;
    UINT mods;
    int step;
    bool showOsd;
};

struct HookSlotInfo {
    UINT uId;
    bool selfEnabled;
    int step;
    bool hasCachedRect = false;
    RECT cachedRect = {};
    std::vector<MainTrayKeyBinding> mainTrayBindings;
};
static std::mutex s_hookSlotsMutex;
static std::vector<HookSlotInfo> s_hookSlots;
static std::vector<MainTrayKeyBinding> s_wheelBindings;
static HWND s_hookOwnerWnd = NULL;
static int s_wheelRemainder = 0;
static UINT s_wheelLastUid = 0;
static ULONGLONG s_wheelLastTick = 0;
static std::atomic<ULONGLONG> s_lastRectRefreshTick{ 0 };
static std::atomic<ULONGLONG> s_lastHookRectRefreshRequestTick{ 0 };

static constexpr UINT kWheelBindingTokenFlag = 0x80000000u;

static bool IsModDown(UINT modBit)
{
    if (modBit == MOD_CONTROL) return (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    if (modBit == MOD_ALT)     return (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    if (modBit == MOD_SHIFT)   return (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    if (modBit == MOD_WIN)     return ((GetAsyncKeyState(VK_LWIN) & 0x8000) != 0) ||
                                      ((GetAsyncKeyState(VK_RWIN) & 0x8000) != 0);
    return false;
}

static UINT GetCurrentModMask()
{
    UINT m = 0;
    if (IsModDown(MOD_CONTROL)) m |= MOD_CONTROL;
    if (IsModDown(MOD_ALT))     m |= MOD_ALT;
    if (IsModDown(MOD_SHIFT))   m |= MOD_SHIFT;
    if (IsModDown(MOD_WIN))     m |= MOD_WIN;
    return m;
}

static bool IsScrollKeyHeld(UINT vk, UINT mods)
{
    if (vk == 0) return false;
    UINT normVk = AppSettings::NormalizeScrollKeyVk(vk);
    if (AppSettings::IsModifierVk(normVk))
    {
        UINT expected = mods;
        if (normVk == VK_CONTROL) expected |= MOD_CONTROL;
        else if (normVk == VK_MENU) expected |= MOD_ALT;
        else if (normVk == VK_SHIFT) expected |= MOD_SHIFT;
        else if (normVk == VK_LWIN) expected |= MOD_WIN;
        return GetCurrentModMask() == expected;
    }
    if (GetCurrentModMask() != mods) return false;
    return (GetAsyncKeyState(static_cast<int>(normVk)) & 0x8000) != 0;
}

static void InitTrayMenu();

static LRESULT CALLBACK TrayWheelHookProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION && wParam == WM_MOUSEWHEEL)
    {
        PMSLLHOOKSTRUCT p = reinterpret_cast<PMSLLHOOKSTRUCT>(lParam);
        if (p)
        {
            // Fast pre-filter: only query Shell_NotifyIconGetRect when cursor is over taskbar or tray overflow
            HWND hPtWnd = WindowFromPoint(p->pt);
            HWND hRoot = hPtWnd ? GetAncestor(hPtWnd, GA_ROOT) : NULL;
            wchar_t cls[64] = { 0 };
            bool overTray = false;
            if (hRoot && GetClassNameW(hRoot, cls, ARRAYSIZE(cls)) > 0)
            {
                overTray = (_wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
                            _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
                            _wcsicmp(cls, L"NotifyIconOverflowWindow") == 0 ||
                            _wcsicmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0);
            }
            if (overTray)
            {
                HWND hOwner = NULL;
                std::vector<HookSlotInfo> slots;
                {
                    std::lock_guard<std::mutex> lock(s_hookSlotsMutex);
                    hOwner = s_hookOwnerWnd;
                    slots = s_hookSlots;
                }
                if (hOwner && !slots.empty())
                {
                    ULONGLONG refreshNow = GetTickCount64();
                    ULONGLONG lastRefresh = s_lastRectRefreshTick.load(std::memory_order_relaxed);
                    ULONGLONG lastReq = s_lastHookRectRefreshRequestTick.load(std::memory_order_relaxed);
                    if ((refreshNow - lastRefresh) >= 150 && (refreshNow - lastReq) >= 150)
                    {
                        s_lastHookRectRefreshRequestTick.store(refreshNow, std::memory_order_relaxed);
                        PostMessageW(hOwner, WM_APP_TRAY_REFRESH_RECTS, 0, 0);
                    }

                    short delta = static_cast<short>(HIWORD(p->mouseData));
                    if (delta != 0)
                    {
                        for (const auto& s : slots)
                        {
                            if (s.hasCachedRect && PtInRect(&s.cachedRect, p->pt))
                            {
                                UINT targetToken = 0;
                                int targetStep = 0;
                                bool matched = false;

                                // First check separate-monitor key bindings bound to the main tray icon
                                for (const auto& b : s.mainTrayBindings)
                                {
                                    if (b.key != 0 && IsScrollKeyHeld(b.key, b.mods))
                                    {
                                        targetToken = b.token;
                                        targetStep = b.step;
                                        matched = true;
                                        break;
                                    }
                                }

                                // Otherwise check this tray icon's own scroll rule
                                if (!matched && s.selfEnabled)
                                {
                                    targetToken = s.uId;
                                    targetStep = s.step;
                                    matched = true;
                                }

                                if (!matched)
                                {
                                    return CallNextHookEx(s_hTrayWheelHook, nCode, wParam, lParam);
                                }

                                ULONGLONG nowTick = GetTickCount64();
                                if (s_wheelLastUid != targetToken || (nowTick - s_wheelLastTick) > 800)
                                {
                                    s_wheelRemainder = 0;
                                }
                                s_wheelLastUid = targetToken;
                                s_wheelLastTick = nowTick;

                                int total = s_wheelRemainder + delta;
                                int notches = total / WHEEL_DELTA;
                                s_wheelRemainder = total % WHEEL_DELTA;
                                if (notches != 0)
                                {
                                    int step = notches * targetStep;
                                    PostMessageW(hOwner, WM_APP_TRAY_WHEEL, static_cast<WPARAM>(step), static_cast<LPARAM>(targetToken));
                                }
                                return 1;
                            }
                        }
                    }
                }
            }
        }
    }
    return CallNextHookEx(s_hTrayWheelHook, nCode, wParam, lParam);
}

static void StartWheelHookThread()
{
    std::thread staleThread;
    {
        std::unique_lock<std::mutex> lock(s_wheelHookCtrlMutex);
        if (s_wheelHookThread.joinable())
        {
            if (s_wheelHookActive) return;
            staleThread = std::move(s_wheelHookThread);
            s_wheelHookThreadId = 0;
        }
    }
    if (staleThread.joinable())
    {
        staleThread.join();
    }

    std::unique_lock<std::mutex> lock(s_wheelHookCtrlMutex);
    if (s_wheelHookThread.joinable()) return;

    s_wheelHookReady = false;
    s_wheelHookActive = false;
    s_wheelHookThreadId = 0;
    s_wheelHookThread = std::thread([]()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        MSG msg;
        PeekMessageW(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE);

        HHOOK hook = SetWindowsHookExW(WH_MOUSE_LL, TrayWheelHookProc, GetModuleHandleW(NULL), 0);
        {
            std::lock_guard<std::mutex> lk(s_wheelHookCtrlMutex);
            s_wheelHookThreadId = GetCurrentThreadId();
            s_hTrayWheelHook = hook;
            s_wheelHookActive = (hook != NULL);
            s_wheelHookReady = true;
        }
        s_wheelHookReadyCv.notify_all();

        if (hook)
        {
            while (GetMessageW(&msg, NULL, 0, 0) > 0)
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            UnhookWindowsHookEx(hook);
            std::lock_guard<std::mutex> lk(s_wheelHookCtrlMutex);
            if (s_hTrayWheelHook == hook)
            {
                s_hTrayWheelHook = NULL;
            }
            s_wheelHookActive = false;
        }
    });

    s_wheelHookReadyCv.wait(lock, []() { return s_wheelHookReady; });
}

static void StopWheelHookThread()
{
    std::thread toJoin;
    DWORD tid = 0;
    {
        std::lock_guard<std::mutex> lock(s_wheelHookCtrlMutex);
        if (s_wheelHookThread.joinable())
        {
            tid = s_wheelHookThreadId;
            toJoin = std::move(s_wheelHookThread);
            s_wheelHookThreadId = 0;
        }
    }
    if (toJoin.joinable())
    {
        if (tid != 0)
        {
            PostThreadMessageW(tid, WM_QUIT, 0, 0);
        }
        toJoin.join();
    }
}

TrayIcon::TrayIcon()
    : m_hOwnerWnd(NULL), m_uId(1), m_uCallbackMsg(0),
      m_hBaseSunIcon(NULL),
      m_lastBrightness(-1), m_created(false),
      m_lastTrayWasLight(false) {
    memset(m_iconCache, 0, sizeof(m_iconCache));
}

TrayIcon::~TrayIcon() {
    Destroy();
}

void TrayIcon::InitD2D() {
    if (!m_pD2DFactory) {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_pD2DFactory.GetAddressOf());
    }
    if (!m_pDWriteFactory) {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)m_pDWriteFactory.GetAddressOf());
    }
    if (!m_pRenderingParams && m_pDWriteFactory) {
        m_pDWriteFactory->CreateCustomRenderingParams(
            1.8f, // Gamma matching Windows 11 XAML/clock rendering
            0.5f, // Enhanced contrast matching Windows 11 default
            0.0f, // ClearType level
            DWRITE_PIXEL_GEOMETRY_FLAT,
            DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC,
            m_pRenderingParams.GetAddressOf()
        );
    }
    if (!m_pDCRenderTarget && m_pD2DFactory) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            0, 0,
            D2D1_RENDER_TARGET_USAGE_NONE,
            D2D1_FEATURE_LEVEL_DEFAULT
        );
        m_pD2DFactory->CreateDCRenderTarget(&props, m_pDCRenderTarget.GetAddressOf());
        if (m_pDCRenderTarget && m_pRenderingParams) {
            m_pDCRenderTarget->SetTextRenderingParams(m_pRenderingParams.Get());
        }
    }
    if (m_pDCRenderTarget && !m_pBrush) {
        m_pDCRenderTarget->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), m_pBrush.GetAddressOf());
    }
}

void TrayIcon::CleanupD2D() {
    m_pBrush.Reset();
    m_pRenderingParams.Reset();
    m_pDCRenderTarget.Reset();
    m_pDWriteFactory.Reset();
    m_pD2DFactory.Reset();
}

bool TrayIcon::IsTrayColorLight() {
    DWORD data = 0;
    DWORD dataSize = sizeof(data);
    LONG res = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"SystemUsesLightTheme",
        RRF_RT_REG_DWORD,
        NULL,
        &data,
        &dataSize
    );
    if (res == ERROR_SUCCESS) {
        return (data != 0);
    }
    return false;
}

void TrayIcon::InvalidateIconCache() {
    for (int i = 0; i <= 100; ++i) {
        if (m_iconCache[i]) {
            DestroyIcon(m_iconCache[i]);
            m_iconCache[i] = NULL;
        }
    }
    for (auto& slot : m_extraSlots) {
        for (int i = 0; i <= 100; ++i) {
            if (slot.iconCache[i]) {
                DestroyIcon(slot.iconCache[i]);
                slot.iconCache[i] = NULL;
            }
        }
    }
    for (auto& [key, hIcon] : m_customIconCache) {
        if (hIcon) {
            DestroyIcon(hIcon);
        }
    }
    m_customIconCache.clear();
    m_lastSentIcon = NULL;
    m_lastSentTip.clear();
    for (auto& slot : m_extraSlots) {
        slot.lastSentIcon = NULL;
        slot.lastSentTip.clear();
    }
}

HICON TrayIcon::LoadCustomIconForSpec(const std::wstring& spec, int iconSize) {
    if (iconSize <= 0) iconSize = 16;
    UINT resId = 0;
    if (spec.empty() || _wcsicmp(spec.c_str(), L"preset:sun") == 0) resId = IDI_SUN_DEFAULT;
    else if (_wcsicmp(spec.c_str(), L"preset:sun-dark") == 0) resId = IDI_SUN_DARK;
    else if (_wcsicmp(spec.c_str(), L"preset:sun-black") == 0) resId = IDI_SUN_BLACK;
    else if (_wcsicmp(spec.c_str(), L"preset:sun-white") == 0) resId = IDI_SUN_WHITE;
    else if (_wcsicmp(spec.c_str(), L"preset:sun-red") == 0) resId = IDI_SUN_RED;
    else if (_wcsicmp(spec.c_str(), L"preset:sun-orange") == 0) resId = IDI_SUN_ORANGE;
    else if (_wcsicmp(spec.c_str(), L"preset:sun-green") == 0) resId = IDI_SUN_GREEN;
    else if (_wcsicmp(spec.c_str(), L"preset:sun-teal") == 0) resId = IDI_SUN_TEAL;
    else if (_wcsicmp(spec.c_str(), L"preset:sun-blue") == 0) resId = IDI_SUN_BLUE;
    else if (_wcsicmp(spec.c_str(), L"preset:sun-purple") == 0) resId = IDI_SUN_PURPLE;
    else if (_wcsicmp(spec.c_str(), L"preset:sun-pink") == 0) resId = IDI_SUN_PINK;
    else if (_wcsicmp(spec.c_str(), L"preset:sun-gray") == 0) resId = IDI_SUN_GRAY;

    if (resId != 0) {
        return (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(resId), IMAGE_ICON, iconSize, iconSize, LR_DEFAULTCOLOR);
    }

    std::wstring filePath = spec;
    int iconIndex = 0;
    size_t commaPos = spec.rfind(L',');
    if (commaPos != std::wstring::npos && commaPos + 1 < spec.size()) {
        bool allDigits = true;
        size_t start = (spec[commaPos + 1] == L'-') ? commaPos + 2 : commaPos + 1;
        if (start >= spec.size()) allDigits = false;
        for (size_t i = start; i < spec.size(); ++i) {
            if (!iswdigit(spec[i])) { allDigits = false; break; }
        }
        if (allDigits) {
            filePath = spec.substr(0, commaPos);
            iconIndex = _wtoi(spec.c_str() + commaPos + 1);
        }
    }

    wchar_t expanded[MAX_PATH] = { 0 };
    ExpandEnvironmentStringsW(filePath.c_str(), expanded, MAX_PATH);
    std::wstring resolvedPath = expanded[0] ? expanded : filePath;

    HICON hIcon = NULL;
    UINT iconId = 0;
    if (PrivateExtractIconsW(resolvedPath.c_str(), iconIndex, iconSize, iconSize, &hIcon, &iconId, 1, LR_LOADFROMFILE) > 0 && hIcon) {
        return hIcon;
    }
    return (HICON)LoadImageW(NULL, resolvedPath.c_str(), IMAGE_ICON, iconSize, iconSize, LR_LOADFROMFILE | LR_DEFAULTCOLOR);
}

std::wstring TrayIcon::PickCustomIcon(HWND hWndParent, const std::wstring& currentSpec) {
    typedef int(WINAPI* PFN_PickIconDlg)(HWND, LPWSTR, UINT, int*);
    HMODULE hShell = LoadLibraryW(L"shell32.dll");
    if (!hShell) return L"";

    PFN_PickIconDlg pfnPickIconDlg = (PFN_PickIconDlg)GetProcAddress(hShell, "PickIconDlg");
    if (!pfnPickIconDlg) {
        pfnPickIconDlg = (PFN_PickIconDlg)GetProcAddress(hShell, (LPCSTR)62);
    }
    if (!pfnPickIconDlg) {
        FreeLibrary(hShell);
        return L"";
    }

    std::wstring initialFile;
    int iconIdx0 = 0;
    if (currentSpec.empty() || currentSpec.rfind(L"preset:", 0) == 0) {
        wchar_t sysDir[MAX_PATH] = { 0 };
        GetSystemDirectoryW(sysDir, MAX_PATH);
        initialFile = std::wstring(sysDir) + L"\\SHELL32.dll";
    } else {
        initialFile = currentSpec;
        size_t commaPos = currentSpec.rfind(L',');
        if (commaPos != std::wstring::npos && commaPos + 1 < currentSpec.size()) {
            std::wstring suffix = currentSpec.substr(commaPos + 1);
            bool allDigits = !suffix.empty();
            for (wchar_t ch : suffix) {
                if (!iswdigit(ch) && ch != L'-') { allDigits = false; break; }
            }
            if (allDigits) {
                initialFile = currentSpec.substr(0, commaPos);
                iconIdx0 = _wtoi(suffix.c_str());
            }
        }
        wchar_t expanded[MAX_PATH] = { 0 };
        ExpandEnvironmentStringsW(initialFile.c_str(), expanded, MAX_PATH);
        if (expanded[0]) initialFile = expanded;
    }

    wchar_t szBuffer[MAX_PATH] = { 0 };
    wcsncpy_s(szBuffer, MAX_PATH, initialFile.c_str(), _TRUNCATE);
    int res = pfnPickIconDlg(hWndParent, szBuffer, MAX_PATH, &iconIdx0);
    FreeLibrary(hShell);

    if (res == 1 && szBuffer[0]) {
        return std::wstring(szBuffer) + L"," + std::to_wstring(iconIdx0);
    }
    return L"";
}

winrt::Windows::Foundation::IAsyncOperation<winrt::hstring> TrayIcon::PickCustomIconFileAsync(HWND hWndParent, std::wstring currentSpec) {
    try {
        auto windowId = winrt::Microsoft::UI::GetWindowIdFromWindow(hWndParent);
        winrt::Microsoft::Windows::Storage::Pickers::FileOpenPicker picker(windowId);
        picker.ViewMode(winrt::Microsoft::Windows::Storage::Pickers::PickerViewMode::Thumbnail);
        picker.SuggestedStartLocation(winrt::Microsoft::Windows::Storage::Pickers::PickerLocationId::ComputerFolder);
        picker.FileTypeFilter().Append(L".ico");
        picker.FileTypeFilter().Append(L".dll");
        picker.FileTypeFilter().Append(L".exe");
        picker.FileTypeFilter().Append(L".icl");

        auto file = co_await picker.PickSingleFileAsync();
        if (!file) {
            co_return winrt::hstring{};
        }

        std::wstring path = file.Path().c_str();
        if (path.empty()) {
            co_return winrt::hstring{};
        }

        // For container binaries (.dll/.exe/.icl), let the user pick the icon index inside the file
        size_t dotPos = path.rfind(L'.');
        if (dotPos != std::wstring::npos) {
            std::wstring ext = path.substr(dotPos);
            if (_wcsicmp(ext.c_str(), L".dll") == 0 ||
                _wcsicmp(ext.c_str(), L".exe") == 0 ||
                _wcsicmp(ext.c_str(), L".icl") == 0) {
                if (!IsWindow(hWndParent)) {
                    co_return winrt::hstring{};
                }
                std::wstring chosen = PickCustomIcon(hWndParent, path + L",0");
                co_return winrt::hstring{ chosen };
            }
        }
        co_return winrt::hstring{ path };
    }
    catch (...) {
        // Fallback to shell32 PickIconDlg if Windows App SDK picker is unavailable
        if (!IsWindow(hWndParent)) {
            co_return winrt::hstring{};
        }
        co_return winrt::hstring{ PickCustomIcon(hWndParent, currentSpec) };
    }
}

HICON TrayIcon::GetOrLoadCustomIcon(const std::wstring& spec, int iconSize) {
    std::wstring cacheKey = spec + L"|" + std::to_wstring(iconSize);
    auto it = m_customIconCache.find(cacheKey);
    if (it != m_customIconCache.end() && it->second) {
        return it->second;
    }
    HICON hLoaded = LoadCustomIconForSpec(spec, iconSize);
    if (hLoaded) {
        m_customIconCache[cacheKey] = hLoaded;
    }
    return hLoaded;
}

void TrayIcon::ResetGraphicsResources() {
    InvalidateIconCache();
    if (m_hBaseSunIcon) {
        DestroyIcon(m_hBaseSunIcon);
        m_hBaseSunIcon = NULL;
    }
    HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", NULL);
    UINT dpi = hTaskbar ? GetDpiForWindow(hTaskbar) : GetDpiForSystem();
    int iconSize = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    if (iconSize <= 0) iconSize = 16;
    m_hBaseSunIcon = (HICON)LoadImageW(
        GetModuleHandleW(NULL),
        MAKEINTRESOURCEW(IDI_APP_ICON),
        IMAGE_ICON,
        iconSize,
        iconSize,
        LR_DEFAULTCOLOR
    );
    CleanupD2D();
    CloseTrayMenu();
}

void TrayIcon::OnThemeChanged() {
    InvalidateIconCache();
    m_lastTrayWasLight = IsTrayColorLight();
    if (m_created) {
        int b = (m_lastBrightness >= 0) ? m_lastBrightness : g_Settings.cachedBrightness;
        UpdateBrightness(b);
        SyncExtraTrayIcons(true);
        UpdateWheelHook();
    }
    if (s_trayMenuRoot && s_trayMenuFlyout) {
        bool isDark = ThemeHelper::IsOverlayInDarkMode(g_Settings.overlayTheme);
        auto theme = isDark ? winrt::Microsoft::UI::Xaml::ElementTheme::Dark : winrt::Microsoft::UI::Xaml::ElementTheme::Light;
        s_trayMenuRoot.RequestedTheme(theme);
        for (auto item : s_trayMenuFlyout.Items()) {
            if (auto fe = item.try_as<winrt::Microsoft::UI::Xaml::FrameworkElement>()) {
                fe.RequestedTheme(theme);
            }
        }
    }
}

void TrayIcon::OnLanguageChanged() {
    if (m_created) {
        int b = (m_lastBrightness >= 0) ? m_lastBrightness : g_Settings.cachedBrightness;
        UpdateBrightness(b);
        SyncExtraTrayIcons(true);
    }
    if (s_trayMenuFlyout) {
        auto items = s_trayMenuFlyout.Items();
        if (items.Size() >= 4) {
            if (auto optItem = items.GetAt(0).try_as<winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutItem>()) {
                optItem.Text(g_Loc.Get(L"Tray_Options", L"Options..."));
            }
            if (auto aboutItem = items.GetAt(2).try_as<winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutItem>()) {
                std::wstring tmpl = g_Loc.Get(L"Tray_About", L"ClickBrightness v%s");
                aboutItem.Text(LocalizationManager::Format(tmpl, { APP_VERSION_WSTR }));
            }
            if (auto exitItem = items.GetAt(3).try_as<winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutItem>()) {
                exitItem.Text(g_Loc.Get(L"Tray_Exit", L"Exit"));
            }
        }
    }
}

static std::wstring GetMainMonitorDisplayName() {
    const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
    if (!effMainId.empty()) {
        const auto cfg = g_Settings.FindMonitorConfig(effMainId);
        if (cfg && !cfg->customName.empty()) {
            return cfg->customName;
        }
        for (const auto& mon : g_MonitorManager.GetMonitors()) {
            if (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0) {
                std::wstring n = AppSettings::SanitizeMonitorName(mon.friendlyName, 20);
                if (!n.empty()) return n;
                break;
            }
        }
    }
    std::wstring fallback = g_Loc.Get(L"MainDisplay", L"Main");
    return fallback.empty() ? L"Main" : fallback;
}

static std::wstring GetMonitorDisplayName(const std::wstring& monitorId, const MonitorControlConfig& cfg) {
    if (!cfg.customName.empty()) {
        return cfg.customName;
    }
    for (const auto& mon : g_MonitorManager.GetMonitors()) {
        if (_wcsicmp(mon.id.c_str(), monitorId.c_str()) == 0) {
            std::wstring n = AppSettings::SanitizeMonitorName(mon.friendlyName, 20);
            if (!n.empty()) return n;
            break;
        }
    }
    return monitorId;
}

static std::wstring FormatTrayTip(const std::wstring& name, int brightness, const std::wstring& monitorId) {
    if (g_MonitorManager.IsRemoteSession()) {
        return L"ClickBrightness - " + g_Loc.Get(L"Status_Rdp_Title", L"Brightness Control Disabled");
    }
    if (!g_MonitorManager.IsDriverAvailable()) {
        return L"ClickBrightness";
    }
    bool singleMonitor = (g_MonitorManager.GetMonitors().size() <= 1);
    bool isOff = (!monitorId.empty() && g_MonitorManager.IsMonitorPoweredOff(monitorId));
    if (singleMonitor) {
        std::wstring fmt = g_Loc.Get(L"Tray_Tooltip", L"Brightness: %d%%");
        if (isOff && g_Settings.disableTurnedOffControl) {
            std::wstring offTag = L"(" + g_Loc.Get(L"Common_Off", L"Off") + L")";
            size_t pctPos = fmt.find(L"%d%%");
            if (pctPos != std::wstring::npos) {
                fmt.replace(pctPos, 4, offTag);
                return fmt;
            }
            return L"Brightness: " + offTag;
        }
        std::wstring res;
        size_t pctPos = fmt.find(L"%d%%");
        if (pctPos != std::wstring::npos) {
            fmt.replace(pctPos, 4, std::to_wstring(brightness) + L"%");
            res = fmt;
        } else {
            res = L"Brightness: " + std::to_wstring(brightness) + L"%";
        }
        if (isOff) {
            res += L" (" + g_Loc.Get(L"Common_Off", L"Off") + L")";
        }
        return res;
    }

    if (isOff) {
        if (g_Settings.disableTurnedOffControl) {
            return name + L": (" + g_Loc.Get(L"Common_Off", L"Off") + L")";
        }
        return name + L": " + std::to_wstring(brightness) + L"% (" + g_Loc.Get(L"Common_Off", L"Off") + L")";
    }
    return name + L": " + std::to_wstring(brightness) + L"%";
}

bool TrayIcon::Create(HWND hOwnerWnd, UINT uCallbackMsg, UINT uId) {
    m_hOwnerWnd = hOwnerWnd;
    m_uCallbackMsg = uCallbackMsg;
    m_uId = uId;
    m_lastTrayWasLight = IsTrayColorLight();

    // Load base sun icon from resources
    if (m_hBaseSunIcon) {
        DestroyIcon(m_hBaseSunIcon);
        m_hBaseSunIcon = NULL;
    }
    HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", NULL);
    UINT dpi = hTaskbar ? GetDpiForWindow(hTaskbar) : GetDpiForSystem();
    int iconSize = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    if (iconSize <= 0) iconSize = 16;
    m_hBaseSunIcon = (HICON)LoadImageW(
        GetModuleHandleW(NULL),
        MAKEINTRESOURCEW(IDI_APP_ICON),
        IMAGE_ICON,
        iconSize,
        iconSize,
        LR_DEFAULTCOLOR
    );

    NOTIFYICONDATAW nid = { sizeof(NOTIFYICONDATAW) };
    nid.hWnd = m_hOwnerWnd;
    nid.uID = m_uId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = m_uCallbackMsg;
    nid.hIcon = m_hBaseSunIcon ? m_hBaseSunIcon : LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    std::wstring mainName = GetMainMonitorDisplayName();
    int initB = m_lastBrightness >= 0 ? m_lastBrightness : g_Settings.cachedBrightness;
    std::wstring tip = FormatTrayTip(mainName, initB, g_MonitorManager.GetEffectiveMainMonitorId());
    StringCchCopyW(nid.szTip, ARRAYSIZE(nid.szTip), tip.c_str());

    m_created = (Shell_NotifyIconW(NIM_ADD, &nid) == TRUE);
    if (!m_created) {
        // Icon may already exist after an Explorer restart race; try updating it in place
        m_created = (Shell_NotifyIconW(NIM_MODIFY, &nid) == TRUE);
    }
    if (m_created) {
        m_lastSentIcon = nid.hIcon;
        m_lastSentTip = tip;
        // Request version 4 behavior
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
        InitTrayMenu();
        SyncExtraTrayIcons();
        UpdateWheelHook();
        return true;
    }
    return false;
}

void TrayIcon::Destroy() {
    StopWheelHookThread();
    {
        std::lock_guard<std::mutex> lock(s_hookSlotsMutex);
        s_hookOwnerWnd = NULL;
        s_hookSlots.clear();
    }
    for (auto& slot : m_extraSlots) {
        if (slot.created) {
            NOTIFYICONDATAW nid = { sizeof(NOTIFYICONDATAW) };
            nid.hWnd = m_hOwnerWnd;
            nid.uID = slot.uId;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            slot.created = false;
        }
        for (int i = 0; i <= 100; ++i) {
            if (slot.iconCache[i]) { DestroyIcon(slot.iconCache[i]); slot.iconCache[i] = NULL; }
        }
    }
    m_extraSlots.clear();
    if (m_created) {
        NOTIFYICONDATAW nid = { sizeof(NOTIFYICONDATAW) };
        nid.hWnd = m_hOwnerWnd;
        nid.uID = m_uId;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        m_created = false;
    }
    InvalidateIconCache();
    if (m_hBaseSunIcon) {
        DestroyIcon(m_hBaseSunIcon);
        m_hBaseSunIcon = NULL;
    }
    CleanupD2D();
    CloseTrayMenu();
}

void TrayIcon::UpdateWheelHook() {
    std::vector<HookSlotInfo> newSlots;
    std::vector<MainTrayKeyBinding> newBindings;
    static std::map<std::wstring, UINT> s_bindingTokens;
    static UINT s_nextBindingToken = 1;
    auto getStableToken = [&](const std::wstring& monId) -> UINT {
        std::wstring key = monId;
        std::transform(key.begin(), key.end(), key.begin(), ::towlower);
        auto it = s_bindingTokens.find(key);
        if (it != s_bindingTokens.end()) return it->second;
        UINT tok = kWheelBindingTokenFlag | (s_nextBindingToken++ & ~kWheelBindingTokenFlag);
        if (tok == kWheelBindingTokenFlag) {
            tok = kWheelBindingTokenFlag | (s_nextBindingToken++ & ~kWheelBindingTokenFlag);
        }
        s_bindingTokens[key] = tok;
        return tok;
    };
    if (m_created && m_hOwnerWnd && !g_MonitorManager.IsRemoteSession()) {
        // Collect main monitor's own key-scrolling binding (if enabled)
        const auto& mainCfg = g_Settings.GetEffectiveMonitorConfig(g_MonitorManager.GetEffectiveMainMonitorId());
        if (mainCfg.trayMainWheelEnabled && mainCfg.trayMainWheelKey != 0) {
            MainTrayKeyBinding b;
            b.token = getStableToken(L"");
            b.targetMonitorId = L"";
            b.key = mainCfg.trayMainWheelKey;
            b.mods = mainCfg.trayMainWheelMods;
            b.step = (std::clamp)(mainCfg.trayMainWheelStep, 1, 50);
            b.showOsd = mainCfg.trayMainWheelShowOsd;
            newBindings.push_back(std::move(b));
        }

        // Collect separate-mode monitor bindings targeting the main tray icon (only connected/active monitors)
        {
            const auto connectedMonitors = g_MonitorManager.GetMonitors();
            const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
            std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
            for (const auto& mon : connectedMonitors) {
                if (!effMainId.empty() && _wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0) continue;
                if (g_Settings.disableTurnedOffControl && mon.isPoweredOff) continue;
                auto it = g_Settings.monitorConfigs.find(mon.id);
                if (it == g_Settings.monitorConfigs.end()) {
                    for (auto cand = g_Settings.monitorConfigs.begin(); cand != g_Settings.monitorConfigs.end(); ++cand) {
                        if (_wcsicmp(cand->first.c_str(), mon.id.c_str()) == 0) {
                            it = cand;
                            break;
                        }
                    }
                }
                if (it == g_Settings.monitorConfigs.end()) continue;
                const auto& cfg = it->second;
                if (!cfg.enabled || cfg.controlMode != 1) continue;
                if (cfg.trayMainWheelEnabled && cfg.trayMainWheelKey != 0) {
                    MainTrayKeyBinding b;
                    b.token = getStableToken(mon.id);
                    b.targetMonitorId = mon.id;
                    b.key = cfg.trayMainWheelKey;
                    b.mods = cfg.trayMainWheelMods;
                    b.step = (std::clamp)(cfg.trayMainWheelStep, 1, 50);
                    b.showOsd = cfg.trayMainWheelShowOsd;
                    newBindings.push_back(std::move(b));
                }
            }
        }

        if (mainCfg.trayWheelEnabled || !newBindings.empty()) {
            HookSlotInfo mainSlot;
            mainSlot.uId = m_uId;
            mainSlot.selfEnabled = mainCfg.trayWheelEnabled;
            mainSlot.step = mainCfg.trayWheelStep;
            mainSlot.mainTrayBindings = newBindings;
            newSlots.push_back(std::move(mainSlot));
        }

        for (const auto& slot : m_extraSlots) {
            if (!slot.created) continue;
            const auto& cfg = g_Settings.GetEffectiveMonitorConfig(slot.monitorId);
            if (cfg.trayPercentageMode == 3) continue;
            if (cfg.trayWheelEnabled) {
                HookSlotInfo extraSlot;
                extraSlot.uId = slot.uId;
                extraSlot.selfEnabled = true;
                extraSlot.step = cfg.trayWheelStep;
                newSlots.push_back(std::move(extraSlot));
            }
        }
    }
    bool anyWheel = !newSlots.empty();
    if (m_created && m_hOwnerWnd) {
        for (auto& s : newSlots) {
            NOTIFYICONIDENTIFIER nid = { sizeof(NOTIFYICONIDENTIFIER) };
            nid.hWnd = m_hOwnerWnd;
            nid.uID = s.uId;
            RECT rcIcon = {};
            if (SUCCEEDED(Shell_NotifyIconGetRect(&nid, &rcIcon))) {
                s.cachedRect = rcIcon;
                s.hasCachedRect = true;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(s_hookSlotsMutex);
        s_hookOwnerWnd = m_created ? m_hOwnerWnd : NULL;
        s_hookSlots.swap(newSlots);
        s_wheelBindings.swap(newBindings);
        s_lastRectRefreshTick.store(GetTickCount64(), std::memory_order_relaxed);
    }

    if (anyWheel) {
        StartWheelHookThread();
    } else {
        StopWheelHookThread();
    }
}

void TrayIcon::RefreshWheelHookRects() {
    if (!m_created || !m_hOwnerWnd) return;
    std::vector<UINT> slotIds;
    {
        std::lock_guard<std::mutex> lock(s_hookSlotsMutex);
        if (s_hookSlots.empty()) return;
        slotIds.reserve(s_hookSlots.size());
        for (const auto& s : s_hookSlots) {
            slotIds.push_back(s.uId);
        }
    }
    struct RectResult {
        UINT uId;
        bool valid;
        RECT rect;
    };
    std::vector<RectResult> updated;
    updated.reserve(slotIds.size());
    for (UINT uId : slotIds) {
        NOTIFYICONIDENTIFIER nid = { sizeof(NOTIFYICONIDENTIFIER) };
        nid.hWnd = m_hOwnerWnd;
        nid.uID = uId;
        RECT rcIcon = {};
        bool ok = SUCCEEDED(Shell_NotifyIconGetRect(&nid, &rcIcon)) &&
                  (rcIcon.right > rcIcon.left) &&
                  (rcIcon.bottom > rcIcon.top);
        updated.push_back({ uId, ok, ok ? rcIcon : RECT{} });
    }
    {
        std::lock_guard<std::mutex> lock(s_hookSlotsMutex);
        for (auto& s : s_hookSlots) {
            for (const auto& u : updated) {
                if (s.uId == u.uId) {
                    s.hasCachedRect = u.valid;
                    s.cachedRect = u.valid ? u.rect : RECT{};
                    break;
                }
            }
        }
        s_lastRectRefreshTick.store(GetTickCount64(), std::memory_order_relaxed);
    }
}

bool TrayIcon::ResolveWheelTarget(UINT targetToken, std::wstring& outMonitorId, int& outShowOsdOverride) const {
    if (targetToken & kWheelBindingTokenFlag) {
        std::lock_guard<std::mutex> lock(s_hookSlotsMutex);
        for (const auto& b : s_wheelBindings) {
            if (b.token == targetToken) {
                outMonitorId = b.targetMonitorId;
                outShowOsdOverride = b.showOsd ? 1 : 0;
                return true;
            }
        }
        return false;
    }
    outMonitorId = GetTargetMonitorByTrayId(targetToken);
    outShowOsdOverride = -1;
    return true;
}

// Render brightness number onto native-resolution icon using DirectWrite for Start Menu sharpness
HICON TrayIcon::CreateBrightnessIconForConfig(int brightness, const MonitorControlConfig& cfg) {
    InitD2D();
    if (!m_pDCRenderTarget || !m_pDWriteFactory) return NULL;

    HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", NULL);
    UINT dpi = hTaskbar ? GetDpiForWindow(hTaskbar) : GetDpiForSystem();
    int size = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    if (size <= 0) size = 16;

    wchar_t text[16];
    swprintf_s(text, L"%d", brightness);
    int textLen = (int)wcslen(text);

    // Create 32-bit DIB section
    BITMAPINFO bmi = { sizeof(BITMAPINFOHEADER) };
    bmi.bmiHeader.biWidth = size;
    bmi.bmiHeader.biHeight = -size; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* pBits = NULL;
    HDC hdcMem = CreateCompatibleDC(NULL);
    if (!hdcMem) return NULL;

    HBITMAP hBmp = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, &pBits, NULL, 0);
    if (!hBmp) {
        DeleteDC(hdcMem);
        return NULL;
    }
    HBITMAP hOldBmp = (HBITMAP)SelectObject(hdcMem, hBmp);

    RECT rc = { 0, 0, size, size };
    HRESULT bindHr = m_pDCRenderTarget->BindDC(hdcMem, &rc);
    if (FAILED(bindHr)) {
        SelectObject(hdcMem, hOldBmp);
        DeleteObject(hBmp);
        DeleteDC(hdcMem);
        return NULL;
    }

    std::wstring fontName = !cfg.trayFont.empty() ? cfg.trayFont : L"Segoe UI Variable Text";

    int w = (cfg.trayFontWeight >= 100 && cfg.trayFontWeight <= 900) ? cfg.trayFontWeight : 375;
    DWRITE_FONT_WEIGHT fontWeight = static_cast<DWRITE_FONT_WEIGHT>(w);

    // Font size calibrated for authentic Windows 11 taskbar typography:
    float scale = (cfg.trayFontSize >= 40 && cfg.trayFontSize <= 150)
        ? (cfg.trayFontSize / 100.0f) : 0.88f;
    float fontSize = size * scale;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> pFormat;
    HRESULT hr = m_pDWriteFactory->CreateTextFormat(
        fontName.c_str(),
        NULL,
        fontWeight,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        fontSize,
        L"en-US",
        pFormat.GetAddressOf()
    );

    if (FAILED(hr) || !pFormat) {
        m_pDWriteFactory->CreateTextFormat(
            L"Segoe UI Variable Text",
            NULL,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            fontSize,
            L"en-US",
            pFormat.GetAddressOf()
        );
    }

    if (pFormat) {
        Microsoft::WRL::ComPtr<IDWriteTextFormat3> pFormat3;
        if (SUCCEEDED(pFormat.As(&pFormat3)) && pFormat3) {
            DWRITE_FONT_AXIS_VALUE axisValue = {};
            axisValue.axisTag = DWRITE_FONT_AXIS_TAG_WEIGHT;
            axisValue.value = static_cast<float>(fontWeight);
            pFormat3->SetFontAxisValues(&axisValue, 1);
        }
        pFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        pFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        pFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    D2D1_COLOR_F textColor;
    if (cfg.trayPercentageMode == 1) {
        COLORREF col = (cfg.trayIconUseDualColors && !m_lastTrayWasLight)
            ? cfg.trayIconColorDark
            : cfg.trayIconColor;
        textColor = D2D1::ColorF(
            GetRValue(col) / 255.0f,
            GetGValue(col) / 255.0f,
            GetBValue(col) / 255.0f,
            1.0f
        );
    } else {
        bool isLight = m_lastTrayWasLight;
        textColor = isLight
            ? D2D1::ColorF(0.08f, 0.08f, 0.08f, 1.0f)   // Fluent dark charcoal text for light taskbar
            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);     // Crisp white text for dark taskbar
    }

    if (m_pBrush) {
        m_pBrush->SetColor(textColor);
    }

    m_pDCRenderTarget->BeginDraw();
    m_pDCRenderTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // Pure Grayscale antialiasing matching the Windows 11 Start Menu and system glyphs
    m_pDCRenderTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    if (pFormat && m_pBrush) {
        float yOffset = (float)cfg.trayYOffset * (size / 16.0f);
        if (textLen >= 3) {
            // Restore stretched condensed look for 100%: full height, horizontally condensed
            float scaleX = (cfg.trayFontSize100 >= 30 && cfg.trayFontSize100 <= 130)
                ? (cfg.trayFontSize100 / 100.0f) : 0.65f;
            float virtualWidth = (float)size / scaleX;
            m_pDCRenderTarget->SetTransform(D2D1::Matrix3x2F::Scale(scaleX, 1.0f, D2D1::Point2F(0.0f, 0.0f)));
            D2D1_RECT_F layoutRect = D2D1::RectF(0.0f, yOffset, virtualWidth, (float)size + yOffset);
            m_pDCRenderTarget->DrawText(text, textLen, pFormat.Get(), layoutRect, m_pBrush.Get());
            m_pDCRenderTarget->SetTransform(D2D1::Matrix3x2F::Identity());
        } else {
            D2D1_RECT_F layoutRect = D2D1::RectF(0.0f, yOffset, (float)size, (float)size + yOffset);
            m_pDCRenderTarget->DrawText(text, textLen, pFormat.Get(), layoutRect, m_pBrush.Get());
        }
    }

    hr = m_pDCRenderTarget->EndDraw();
    if (FAILED(hr)) {
        if (hr == D2DERR_RECREATE_TARGET) {
            m_pDCRenderTarget.Reset();
            m_pBrush.Reset();
        }
        SelectObject(hdcMem, hOldBmp);
        DeleteObject(hBmp);
        DeleteDC(hdcMem);
        return NULL;
    }

    SelectObject(hdcMem, hOldBmp);

    // Un-premultiply BGRA pixels: Direct2D DCRenderTarget outputs premultiplied alpha,
    // while the Windows 11 taskbar HICON pipeline treats 32bpp DIBs as straight alpha
    // (otherwise bright colors get double-premultiplied at edges, creating a dark outline).
    if (pBits) {
        BYTE* px = static_cast<BYTE*>(pBits);
        int totalPixels = size * size;
        for (int i = 0; i < totalPixels; ++i) {
            BYTE a = px[3];
            if (a > 0 && a < 255) {
                for (int c = 0; c < 3; ++c) {
                    int val = (px[c] * 255 + a / 2) / a;
                    px[c] = static_cast<BYTE>(val > 255 ? 255 : val);
                }
            }
            px += 4;
        }
    }

    int maskStride = ((size + 15) / 16) * 2;
    int maskBytes = maskStride * size;
    BYTE maskStack[512] = { 0 };
    BYTE* pMaskBits = maskStack;
    std::unique_ptr<BYTE[]> heapMask;
    if (maskBytes > (int)sizeof(maskStack)) {
        heapMask = std::make_unique<BYTE[]>(maskBytes);
        pMaskBits = heapMask.get();
        memset(pMaskBits, 0, maskBytes);
    }
    HBITMAP hMask = CreateBitmap(size, size, 1, 1, pMaskBits);

    ICONINFO ii = { 0 };
    ii.fIcon = TRUE;
    ii.hbmColor = hBmp;
    ii.hbmMask = hMask;
    HICON hIcon = CreateIconIndirect(&ii);

    if (hMask) DeleteObject(hMask);
    DeleteObject(hBmp);
    DeleteDC(hdcMem);

    return hIcon;
}

bool TrayIcon::UpdateBrightness(int brightness) {
    return UpdateBrightnessForTarget(L"", brightness);
}

bool TrayIcon::UpdateBrightnessForTarget(const std::wstring& targetMonitorId, int brightness) {
    if (!m_created) return false;

    int rawBrightness = brightness;
    brightness = (std::clamp)(brightness, 0, 100);

    const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
    bool isMainOrSync = targetMonitorId.empty() ||
                        _wcsicmp(targetMonitorId.c_str(), L"__SYNC__") == 0 ||
                        _wcsicmp(targetMonitorId.c_str(), effMainId.c_str()) == 0;

    if (isMainOrSync) {
        if (_wcsicmp(m_cachedMainMonitorId.c_str(), effMainId.c_str()) != 0) {
            for (int i = 0; i <= 100; ++i) {
                if (m_iconCache[i]) {
                    DestroyIcon(m_iconCache[i]);
                    m_iconCache[i] = NULL;
                }
            }
            m_lastSentIcon = NULL;
            m_lastSentTip.clear();
            m_hasLastSyncBase = false;
            m_cachedMainMonitorId = effMainId;
        }
        brightness = (std::clamp)(g_MonitorManager.GetEffectiveSyncedBrightness(effMainId, rawBrightness), 0, 100);
        bool driverUnavailable = !g_MonitorManager.IsDriverAvailable() || g_MonitorManager.IsRemoteSession();
        if (!driverUnavailable) {
            m_lastBrightness = brightness;
            m_lastSyncBaseBrightness = rawBrightness;
            m_hasLastSyncBase = true;
        }
        const auto& cfg = g_Settings.GetEffectiveMonitorConfig(effMainId);

        HICON hNewIcon = NULL;
        bool isOffBlocked = driverUnavailable || (g_Settings.disableTurnedOffControl && g_MonitorManager.IsMonitorPoweredOff(effMainId));
        bool isCustomMode = (cfg.trayPercentageMode == 4 && !isOffBlocked);
        bool hidePctIcon = (cfg.trayPercentageMode == 2) || isCustomMode || isOffBlocked;
        if (!hidePctIcon) {
            hNewIcon = m_iconCache[brightness];
            if (!hNewIcon) {
                hNewIcon = CreateBrightnessIconForConfig(brightness, cfg);
                m_iconCache[brightness] = hNewIcon;
            }
        } else if (isCustomMode) {
            HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", NULL);
            UINT dpi = hTaskbar ? GetDpiForWindow(hTaskbar) : GetDpiForSystem();
            int iconSize = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
            if (iconSize <= 0) iconSize = 16;
            bool isTaskbarDark = !IsTrayColorLight();
            const std::wstring& spec = (cfg.trayIconUseDualCustomIcons && isTaskbarDark) ? cfg.trayCustomIconDark : cfg.trayCustomIcon;
            hNewIcon = GetOrLoadCustomIcon(spec, iconSize);
        }
        if (!hNewIcon) {
            if (!m_hBaseSunIcon) {
                HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", NULL);
                UINT dpi = hTaskbar ? GetDpiForWindow(hTaskbar) : GetDpiForSystem();
                int iconSize = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
                if (iconSize <= 0) iconSize = 16;
                m_hBaseSunIcon = (HICON)LoadImageW(
                    GetModuleHandleW(NULL),
                    MAKEINTRESOURCEW(IDI_APP_ICON),
                    IMAGE_ICON,
                    iconSize,
                    iconSize,
                    LR_DEFAULTCOLOR
                );
            }
            hNewIcon = m_hBaseSunIcon ? m_hBaseSunIcon : LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
        }
        if (!hNewIcon) return false;

        std::wstring mainName = GetMainMonitorDisplayName();
        std::wstring tip = FormatTrayTip(mainName, brightness, effMainId);
        bool ok = true;
        if (m_lastSentIcon != hNewIcon || m_lastSentTip != tip) {
            NOTIFYICONDATAW nid = { sizeof(NOTIFYICONDATAW) };
            nid.hWnd = m_hOwnerWnd;
            nid.uID = m_uId;
            nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
            nid.uCallbackMessage = m_uCallbackMsg;
            nid.hIcon = hNewIcon;
            StringCchCopyW(nid.szTip, ARRAYSIZE(nid.szTip), tip.c_str());
            ok = (Shell_NotifyIconW(NIM_MODIFY, &nid) == TRUE);
            if (ok) {
                m_lastSentIcon = hNewIcon;
                m_lastSentTip = tip;
            }
        }

        // Also update any Sync-mode separate tray icons with their offsetted brightness
        for (auto& slot : m_extraSlots) {
            if (slot.created && slot.isSyncSlot &&
                _wcsicmp(slot.monitorId.c_str(), effMainId.c_str()) != 0) {
                int syncB = g_MonitorManager.GetEffectiveSyncedBrightness(slot.monitorId, rawBrightness);
                UpdateExtraSlotIcon(slot, syncB);
            }
        }
        return ok;
    }

    for (auto& slot : m_extraSlots) {
        if (_wcsicmp(slot.monitorId.c_str(), targetMonitorId.c_str()) == 0 && slot.created) {
            return UpdateExtraSlotIcon(slot, brightness);
        }
    }
    // If slot hasn't been created yet (e.g., schedule ran before initial SyncExtraTrayIcons),
    // only sync extra tray icons when this monitor should actually have one.
    const auto targetCfg = g_Settings.FindMonitorConfig(targetMonitorId);
    bool shouldHaveSlot = targetCfg && targetCfg->enabled &&
                          targetCfg->trayPercentageMode != 3 &&
                          !g_MonitorManager.IsRemoteSession() &&
                          !(g_Settings.disableTurnedOffControl && g_MonitorManager.IsMonitorPoweredOff(targetMonitorId));
    if (!shouldHaveSlot) {
        return false;
    }
    SyncExtraTrayIcons();
    for (auto& slot : m_extraSlots) {
        if (_wcsicmp(slot.monitorId.c_str(), targetMonitorId.c_str()) == 0 && slot.created) {
            return UpdateExtraSlotIcon(slot, brightness);
        }
    }
    return false;
}

bool TrayIcon::UpdateExtraSlotIcon(ExtraTraySlot& slot, int brightness) {
    if (!slot.created) return false;
    brightness = (std::clamp)(brightness, 0, 100);
    slot.lastBrightness = brightness;
    const auto& cfg = g_Settings.GetEffectiveMonitorConfig(slot.monitorId);
    HICON hNewIcon = NULL;
    bool isOffBlocked = (g_Settings.disableTurnedOffControl && g_MonitorManager.IsMonitorPoweredOff(slot.monitorId));
    bool isCustomMode = (cfg.trayPercentageMode == 4 && !isOffBlocked);
    bool hidePctIcon = (cfg.trayPercentageMode == 2) || isCustomMode || isOffBlocked;
    if (!hidePctIcon) {
        hNewIcon = slot.iconCache[brightness];
        if (!hNewIcon) {
            hNewIcon = CreateBrightnessIconForConfig(brightness, cfg);
            slot.iconCache[brightness] = hNewIcon;
        }
    } else if (isCustomMode) {
        HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", NULL);
        UINT dpi = hTaskbar ? GetDpiForWindow(hTaskbar) : GetDpiForSystem();
        int iconSize = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
        if (iconSize <= 0) iconSize = 16;
        bool isTaskbarDark = !IsTrayColorLight();
        const std::wstring& spec = (cfg.trayIconUseDualCustomIcons && isTaskbarDark) ? cfg.trayCustomIconDark : cfg.trayCustomIcon;
        hNewIcon = GetOrLoadCustomIcon(spec, iconSize);
    }
    if (!hNewIcon) {
        hNewIcon = m_hBaseSunIcon ? m_hBaseSunIcon : LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    }
    if (!hNewIcon) return false;

    std::wstring name = GetMonitorDisplayName(slot.monitorId, cfg);
    std::wstring tip = FormatTrayTip(name, brightness, slot.monitorId);
    if (slot.lastSentIcon == hNewIcon && slot.lastSentTip == tip) {
        return true;
    }

    NOTIFYICONDATAW nid = { sizeof(NOTIFYICONDATAW) };
    nid.hWnd = m_hOwnerWnd;
    nid.uID = slot.uId;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.hIcon = hNewIcon;
    StringCchCopyW(nid.szTip, ARRAYSIZE(nid.szTip), tip.c_str());
    bool ok = (Shell_NotifyIconW(NIM_MODIFY, &nid) == TRUE);
    if (ok) {
        slot.lastSentIcon = hNewIcon;
        slot.lastSentTip = tip;
    }
    return ok;
}

void TrayIcon::SyncExtraTrayIcons(bool forceRefresh) {
    if (!m_created || !m_hOwnerWnd) return;

    struct DesiredSlot {
        std::wstring id;
        bool isSyncSlot;
    };
    std::vector<DesiredSlot> desired;
    if (!g_MonitorManager.IsRemoteSession()) {
        const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
        for (const auto& mon : g_MonitorManager.GetMonitors()) {
            if (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0) continue;
            const auto cfg = g_Settings.FindMonitorConfig(mon.id);
            if (!cfg || !cfg->enabled) continue;
            if (g_Settings.disableTurnedOffControl && mon.isPoweredOff) continue;
            if (cfg->trayPercentageMode != 3) {
                desired.push_back({ mon.id, cfg->controlMode == 0 });
            }
        }
    }

    // Remove slots no longer needed
    for (auto it = m_extraSlots.begin(); it != m_extraSlots.end();) {
        bool keep = false;
        for (const auto& d : desired) {
            if (_wcsicmp(it->monitorId.c_str(), d.id.c_str()) == 0) {
                it->isSyncSlot = d.isSyncSlot;
                keep = true;
                break;
            }
        }
        if (!keep) {
            if (it->created) {
                NOTIFYICONDATAW nid = { sizeof(NOTIFYICONDATAW) };
                nid.hWnd = m_hOwnerWnd;
                nid.uID = it->uId;
                Shell_NotifyIconW(NIM_DELETE, &nid);
            }
            for (int i = 0; i <= 100; ++i) {
                if (it->iconCache[i]) { DestroyIcon(it->iconCache[i]); it->iconCache[i] = NULL; }
            }
            it = m_extraSlots.erase(it);
        } else {
            ++it;
        }
    }

    int mainB = m_hasLastSyncBase ? m_lastSyncBaseBrightness : ((m_lastBrightness >= 0) ? m_lastBrightness : g_Settings.cachedBrightness);

    // Add missing slots
    UINT nextId = 2;
    for (const auto& d : desired) {
        const std::wstring& id = d.id;
        bool exists = false;
        for (const auto& slot : m_extraSlots) {
            if (_wcsicmp(slot.monitorId.c_str(), id.c_str()) == 0) { exists = true; break; }
        }
        if (!exists) {
            while (true) {
                bool idUsed = false;
                for (const auto& slot : m_extraSlots) {
                    if (slot.uId == nextId) { idUsed = true; break; }
                }
                if (!idUsed) break;
                nextId++;
            }

            ExtraTraySlot slot;
            slot.uId = nextId++;
            slot.monitorId = id;
            slot.isSyncSlot = d.isSyncSlot;
            const auto& cfg = g_Settings.GetEffectiveMonitorConfig(id);
            int b = d.isSyncSlot
                ? g_MonitorManager.GetEffectiveSyncedBrightness(id, mainB)
                : g_MonitorManager.GetCachedMonitorBrightnessById(id);
            b = (std::clamp)(b, 0, 100);
            slot.lastBrightness = b;

            bool isOffBlocked = (g_Settings.disableTurnedOffControl && g_MonitorManager.IsMonitorPoweredOff(id));
            bool isCustomMode = (cfg.trayPercentageMode == 4 && !isOffBlocked);
            bool hidePctIcon = (cfg.trayPercentageMode == 2) || isCustomMode || isOffBlocked;
            HICON hIcon = NULL;
            bool ownsIcon = false;
            if (!hidePctIcon) {
                hIcon = CreateBrightnessIconForConfig(b, cfg);
                if (hIcon) {
                    slot.iconCache[b] = hIcon;
                    ownsIcon = true;
                }
            } else if (isCustomMode) {
                HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", NULL);
                UINT dpi = hTaskbar ? GetDpiForWindow(hTaskbar) : GetDpiForSystem();
                int iconSize = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
                if (iconSize <= 0) iconSize = 16;
                bool isTaskbarDark = !IsTrayColorLight();
                const std::wstring& spec = (cfg.trayIconUseDualCustomIcons && isTaskbarDark) ? cfg.trayCustomIconDark : cfg.trayCustomIcon;
                hIcon = GetOrLoadCustomIcon(spec, iconSize);
            }
            if (!hIcon) {
                hIcon = m_hBaseSunIcon ? m_hBaseSunIcon : LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
            }

            NOTIFYICONDATAW nid = { sizeof(NOTIFYICONDATAW) };
            nid.hWnd = m_hOwnerWnd;
            nid.uID = slot.uId;
            nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
            nid.uCallbackMessage = m_uCallbackMsg;
            nid.hIcon = hIcon ? hIcon : LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
            std::wstring name = GetMonitorDisplayName(id, cfg);
            std::wstring tip = FormatTrayTip(name, b, id);
            StringCchCopyW(nid.szTip, ARRAYSIZE(nid.szTip), tip.c_str());

            if (Shell_NotifyIconW(NIM_ADD, &nid) == TRUE) {
                nid.uVersion = NOTIFYICON_VERSION_4;
                Shell_NotifyIconW(NIM_SETVERSION, &nid);
                slot.created = true;
                slot.lastSentIcon = nid.hIcon;
                slot.lastSentTip = tip;
                m_extraSlots.push_back(slot);
            } else if (hIcon && ownsIcon) {
                DestroyIcon(hIcon);
            }
        }
    }

    // Refresh icons for all active extra slots only when brightness changed
    for (auto& slot : m_extraSlots) {
        if (slot.created) {
            int b = slot.lastBrightness;
            if (slot.isSyncSlot) {
                b = g_MonitorManager.GetEffectiveSyncedBrightness(slot.monitorId, mainB);
            } else {
                b = g_MonitorManager.GetCachedMonitorBrightnessById(slot.monitorId);
            }
            if (forceRefresh || b != slot.lastBrightness || slot.lastBrightness < 0) {
                UpdateBrightnessForTarget(slot.monitorId, b);
            }
        }
    }
    UpdateWheelHook();
}

std::wstring TrayIcon::GetTargetMonitorByTrayId(UINT uId) const {
    if (uId == m_uId || uId == 0) return L"";
    for (const auto& slot : m_extraSlots) {
        if (slot.uId == uId) {
            return slot.isSyncSlot ? L"" : slot.monitorId;
        }
    }
    return L"";
}

static void InitTrayMenu()
{
    if (s_trayMenuWindow) return;

    try
    {
        s_trayMenuWindow = winrt::Microsoft::UI::Xaml::Window();
        auto windowNative = s_trayMenuWindow.try_as<::IWindowNative>();
        if (windowNative)
        {
            windowNative->get_WindowHandle(&s_hTrayMenuWnd);
        }

        if (s_hTrayMenuWnd)
        {
            auto windowId = winrt::Microsoft::UI::GetWindowIdFromWindow(s_hTrayMenuWnd);
            auto appWnd = winrt::Microsoft::UI::Windowing::AppWindow::GetFromWindowId(windowId);
            if (appWnd)
            {
                auto p = appWnd.Presenter().try_as<winrt::Microsoft::UI::Windowing::OverlappedPresenter>();
                if (p)
                {
                    p.SetBorderAndTitleBar(false, false);
                    p.IsAlwaysOnTop(true);
                    p.IsResizable(false);
                    p.IsMinimizable(false);
                    p.IsMaximizable(false);
                }
            }

            // Strip window decorations to completely eliminate frame / circle artifacts
            LONG_PTR style = GetWindowLongPtrW(s_hTrayMenuWnd, GWL_STYLE);
            style &= ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER | WS_DLGFRAME);
            style |= WS_POPUP;
            SetWindowLongPtrW(s_hTrayMenuWnd, GWL_STYLE, style);

            LONG_PTR exStyle = GetWindowLongPtrW(s_hTrayMenuWnd, GWL_EXSTYLE);
            exStyle &= ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE | WS_EX_DLGMODALFRAME);
            exStyle |= WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_LAYERED;
            SetWindowLongPtrW(s_hTrayMenuWnd, GWL_EXSTYLE, exStyle);
            SetLayeredWindowAttributes(s_hTrayMenuWnd, 0, 0, LWA_ALPHA);

            BOOL forceDisableTransitions = TRUE;
            DwmSetWindowAttribute(s_hTrayMenuWnd, DWMWA_TRANSITIONS_FORCEDISABLED, &forceDisableTransitions, sizeof(forceDisableTransitions));

            HRGN hEmptyRgn = CreateRectRgn(0, 0, 0, 0);
            if (hEmptyRgn && !SetWindowRgn(s_hTrayMenuWnd, hEmptyRgn, TRUE)) {
                DeleteObject(hEmptyRgn);
            }
        }

        s_trayMenuRoot = winrt::Microsoft::UI::Xaml::Controls::Grid();
        s_trayMenuRoot.Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(winrt::Microsoft::UI::Colors::Transparent()));
        s_trayMenuRoot.Opacity(0.0);
        s_trayMenuWindow.Content(s_trayMenuRoot);

        s_trayMenuFlyout = winrt::Microsoft::UI::Xaml::Controls::MenuFlyout();

        // 1. Options...
        auto optionsItem = winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutItem();
        optionsItem.Text(g_Loc.Get(L"Tray_Options", L"Options..."));
        optionsItem.Height(32.0);
        optionsItem.Padding({ 11.0, 4.0, 11.0, 5.0 });
        auto iconSettings = winrt::Microsoft::UI::Xaml::Controls::FontIcon();
        iconSettings.Glyph(L"\xE713");
        optionsItem.Icon(iconSettings);
        optionsItem.Click([](auto&&, auto&&)
        {
            if (s_trayMenuFlyout)
            {
                s_trayMenuFlyout.Hide();
            }
            ShowSettingsWindow();
        });
        s_trayMenuFlyout.Items().Append(optionsItem);

        // Separator
        s_trayMenuFlyout.Items().Append(winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutSeparator());

        // 2. ClickBrightness version (About info)
        auto aboutItem = winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutItem();
        {
            std::wstring tmpl = g_Loc.Get(L"Tray_About", L"ClickBrightness v%s");
            aboutItem.Text(LocalizationManager::Format(tmpl, { APP_VERSION_WSTR }));
        }
        aboutItem.Height(32.0);
        aboutItem.Padding({ 11.0, 4.0, 11.0, 5.0 });
        auto iconInfo = winrt::Microsoft::UI::Xaml::Controls::FontIcon();
        iconInfo.Glyph(L"\xE946");
        aboutItem.Icon(iconInfo);
        aboutItem.IsEnabled(false);
        s_trayMenuFlyout.Items().Append(aboutItem);

        // 3. Exit
        auto exitItem = winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutItem();
        exitItem.Text(g_Loc.Get(L"Tray_Exit", L"Exit"));
        exitItem.Height(32.0);
        exitItem.Padding({ 11.0, 4.0, 11.0, 5.0 });
        auto iconExit = winrt::Microsoft::UI::Xaml::Controls::FontIcon();
        iconExit.Glyph(L"\xE7E8");
        exitItem.Icon(iconExit);
        exitItem.Click([](auto&&, auto&&)
        {
            if (s_trayMenuFlyout)
            {
                s_trayMenuFlyout.Hide();
            }
            HWND hMain = FindWindowW(L"ClickBrightness_MessageWndClass", L"ClickBrightness_HiddenMsgWindow");
            if (!hMain)
            {
                hMain = FindWindowW(L"ClickBrightness_MessageWndClass", NULL);
            }
            if (hMain)
            {
                PostMessageW(hMain, WM_COMMAND, MAKEWPARAM(IDM_TRAY_EXIT, 0), 0);
            }
            else
            {
                ExitApp();
            }
        });
        s_trayMenuFlyout.Items().Append(exitItem);

        bool isDark = ThemeHelper::IsOverlayInDarkMode(g_Settings.overlayTheme);
        auto theme = isDark ? winrt::Microsoft::UI::Xaml::ElementTheme::Dark : winrt::Microsoft::UI::Xaml::ElementTheme::Light;
        s_trayMenuRoot.RequestedTheme(theme);
        for (auto item : s_trayMenuFlyout.Items())
        {
            if (auto fe = item.try_as<winrt::Microsoft::UI::Xaml::FrameworkElement>())
            {
                fe.RequestedTheme(theme);
            }
        }

        if (g_Settings.transparencyEnabled)
        {
            s_trayMenuFlyout.MenuFlyoutPresenterStyle(nullptr);
        }
        else
        {
            winrt::Microsoft::UI::Xaml::Style presenterStyle(winrt::xaml_typename<winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutPresenter>());
            winrt::Windows::UI::Color solidBg = isDark
                ? winrt::Microsoft::UI::ColorHelper::FromArgb(255, 44, 44, 44)
                : winrt::Microsoft::UI::ColorHelper::FromArgb(255, 243, 243, 243);
            presenterStyle.Setters().Append(winrt::Microsoft::UI::Xaml::Setter(
                winrt::Microsoft::UI::Xaml::Controls::Control::BackgroundProperty(),
                winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(solidBg)
            ));
            s_trayMenuFlyout.MenuFlyoutPresenterStyle(presenterStyle);
        }

        s_trayMenuFlyout.Opened([](auto&&, auto&&)
        {
            s_isMenuOpen = true;
        });

        s_trayMenuFlyout.Closed([](auto&&, auto&&)
        {
            s_isMenuOpen = false;
            s_lastMenuCloseTick = GetTickCount64();
            if (s_hTrayMenuWnd)
            {
                ShowWindow(s_hTrayMenuWnd, SW_HIDE);
            }
        });

        // Position window offscreen first so pre-activation never flickers or steals focus
        if (s_hTrayMenuWnd)
        {
            SetWindowPos(s_hTrayMenuWnd, HWND_TOPMOST, -32000, -32000, 1, 1, SWP_NOACTIVATE | SWP_HIDEWINDOW);
        }

        HWND hPrevFocus = GetForegroundWindow();
        s_trayMenuWindow.Activate();
        if (s_hTrayMenuWnd)
        {
            ShowWindow(s_hTrayMenuWnd, SW_HIDE);
        }
        if (hPrevFocus && hPrevFocus != s_hTrayMenuWnd)
        {
            SetForegroundWindow(hPrevFocus);
        }
    }
    catch (...)
    {
        CloseTrayMenu();
    }
}

void TrayIcon::ShowContextMenu(UINT uId) {
    try
    {
        InitTrayMenu();
        if (!s_hTrayMenuWnd || !s_trayMenuFlyout || !s_trayMenuRoot) return;

        // 1. If menu is already open, right-clicking toggles it closed cleanly
        if (s_isMenuOpen.load() || s_trayMenuFlyout.IsOpen())
        {
            try
            {
                s_trayMenuFlyout.Hide();
            }
            catch (...) {}
            s_isMenuOpen = false;
            return;
        }

        // 2. Debounce: if the menu closed very recently, avoid re-opening during exit animation
        ULONGLONG now = GetTickCount64();
        if (now - s_lastMenuCloseTick.load() < 250)
        {
            return;
        }

        RECT rcIcon = { 0 };
        NOTIFYICONIDENTIFIER nii = { sizeof(NOTIFYICONIDENTIFIER) };
        nii.hWnd = m_hOwnerWnd;
        nii.uID = uId;
        HRESULT hr = Shell_NotifyIconGetRect(&nii, &rcIcon);

        int iconX = 0, iconY = 0, iconW = 32, iconH = 32;
        if (SUCCEEDED(hr) && (rcIcon.right > rcIcon.left) && (rcIcon.bottom > rcIcon.top))
        {
            iconX = rcIcon.left;
            iconY = rcIcon.top;
            iconW = rcIcon.right - rcIcon.left;
            iconH = rcIcon.bottom - rcIcon.top;
        }
        else
        {
            POINT pt = {};
            if (!GetCursorPos(&pt))
            {
                return;
            }
            iconX = pt.x - 16;
            iconY = pt.y - 16;
            iconW = 32;
            iconH = 32;
        }

        int iconCenterX = iconX + iconW / 2;

        s_trayMenuRoot.Width(1);
        s_trayMenuRoot.Height(1);

        bool isDark = ThemeHelper::IsOverlayInDarkMode(g_Settings.overlayTheme);
        auto theme = isDark ? winrt::Microsoft::UI::Xaml::ElementTheme::Dark : winrt::Microsoft::UI::Xaml::ElementTheme::Light;
        s_trayMenuRoot.RequestedTheme(theme);
        for (auto item : s_trayMenuFlyout.Items())
        {
            if (auto fe = item.try_as<winrt::Microsoft::UI::Xaml::FrameworkElement>())
            {
                fe.RequestedTheme(theme);
            }
        }

        if (g_Settings.transparencyEnabled)
        {
            s_trayMenuFlyout.MenuFlyoutPresenterStyle(nullptr);
        }
        else
        {
            winrt::Microsoft::UI::Xaml::Style presenterStyle(winrt::xaml_typename<winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutPresenter>());
            winrt::Windows::UI::Color solidBg = isDark
                ? winrt::Microsoft::UI::ColorHelper::FromArgb(255, 44, 44, 44)
                : winrt::Microsoft::UI::ColorHelper::FromArgb(255, 243, 243, 243);
            presenterStyle.Setters().Append(winrt::Microsoft::UI::Xaml::Setter(
                winrt::Microsoft::UI::Xaml::Controls::Control::BackgroundProperty(),
                winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(solidBg)
            ));
            s_trayMenuFlyout.MenuFlyoutPresenterStyle(presenterStyle);
        }

        // Detect taskbar docking edge (supporting Left, Right, Top, Bottom across multi-monitors)
        enum class TaskbarEdge { Bottom, Top, Left, Right };
        TaskbarEdge edge = TaskbarEdge::Bottom;

        auto displayArea = winrt::Microsoft::UI::Windowing::DisplayArea::GetFromPoint(
            { iconCenterX, iconY }, winrt::Microsoft::UI::Windowing::DisplayAreaFallback::Nearest);
        if (displayArea)
        {
            auto outer = displayArea.OuterBounds();
            auto work = displayArea.WorkArea();

            int diffLeft = work.X - outer.X;
            int diffRight = (outer.X + outer.Width) - (work.X + work.Width);
            int diffTop = work.Y - outer.Y;
            int diffBottom = (outer.Y + outer.Height) - (work.Y + work.Height);

            int maxDiff = diffBottom;
            if (diffTop > maxDiff) { maxDiff = diffTop; edge = TaskbarEdge::Top; }
            if (diffLeft > maxDiff) { maxDiff = diffLeft; edge = TaskbarEdge::Left; }
            if (diffRight > maxDiff) { maxDiff = diffRight; edge = TaskbarEdge::Right; }

            if (maxDiff <= 4)
            {
                int distLeft = abs(iconCenterX - outer.X);
                int distRight = abs((outer.X + outer.Width) - iconCenterX);
                int distTop = abs(iconY - outer.Y);
                int distBottom = abs((outer.Y + outer.Height) - iconY);

                int minDist = distBottom;
                edge = TaskbarEdge::Bottom;
                if (distTop < minDist) { minDist = distTop; edge = TaskbarEdge::Top; }
                if (distLeft < minDist) { minDist = distLeft; edge = TaskbarEdge::Left; }
                if (distRight < minDist) { minDist = distRight; edge = TaskbarEdge::Right; }
            }
        }

        // Position 1x1 anchor window just outside the tray icon boundary so it never covers the icon
        int anchorX = iconCenterX;
        int anchorY = iconY - 1;
        winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutPlacementMode placement =
            winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutPlacementMode::Top;

        switch (edge)
        {
        case TaskbarEdge::Left:
            anchorX = iconX + iconW + 1;
            anchorY = iconY + iconH / 2;
            placement = winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutPlacementMode::Right;
            break;
        case TaskbarEdge::Right:
            anchorX = iconX - 1;
            anchorY = iconY + iconH / 2;
            placement = winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutPlacementMode::Left;
            break;
        case TaskbarEdge::Top:
            anchorX = iconCenterX;
            anchorY = iconY + iconH + 1;
            placement = winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutPlacementMode::Bottom;
            break;
        case TaskbarEdge::Bottom:
        default:
            anchorX = iconCenterX;
            anchorY = iconY;
            placement = winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutPlacementMode::Top;
            break;
        }

        SetWindowPos(s_hTrayMenuWnd, HWND_TOPMOST, anchorX, anchorY, 1, 1, SWP_SHOWWINDOW | SWP_NOACTIVATE);

        SetForegroundWindow(s_hTrayMenuWnd);

        // Dynamically refresh tray menu items with current language
        auto menuItems = s_trayMenuFlyout.Items();
        if (menuItems.Size() >= 4)
        {
            if (auto optItem = menuItems.GetAt(0).try_as<winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutItem>())
            {
                optItem.Text(g_Loc.Get(L"Tray_Options", L"Options..."));
            }
            if (auto aboutItem = menuItems.GetAt(2).try_as<winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutItem>())
            {
                std::wstring tmpl = g_Loc.Get(L"Tray_About", L"ClickBrightness v%s");
                aboutItem.Text(LocalizationManager::Format(tmpl, { APP_VERSION_WSTR }));
            }
            if (auto exitItem = menuItems.GetAt(3).try_as<winrt::Microsoft::UI::Xaml::Controls::MenuFlyoutItem>())
            {
                exitItem.Text(g_Loc.Get(L"Tray_Exit", L"Exit"));
            }
        }

        winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutShowOptions options;
        options.Placement(placement);
        options.ShowMode(winrt::Microsoft::UI::Xaml::Controls::Primitives::FlyoutShowMode::Standard);
        s_trayMenuFlyout.ShowAt(s_trayMenuRoot, options);
        s_isMenuOpen = true;
    }
    catch (winrt::hresult_error const&)
    {
        s_isMenuOpen = false;
        if (s_hTrayMenuWnd)
        {
            ShowWindow(s_hTrayMenuWnd, SW_HIDE);
        }
    }
    catch (...)
    {
        s_isMenuOpen = false;
        if (s_hTrayMenuWnd)
        {
            ShowWindow(s_hTrayMenuWnd, SW_HIDE);
        }
    }
}

void CloseTrayMenu()
{
    try
    {
        s_isMenuOpen = false;
        if (s_trayMenuFlyout)
        {
            s_trayMenuFlyout.Hide();
            s_trayMenuFlyout = nullptr;
        }
        if (s_trayMenuRoot)
        {
            s_trayMenuRoot = nullptr;
        }
        if (s_trayMenuWindow)
        {
            s_trayMenuWindow.Close();
            s_trayMenuWindow = nullptr;
        }
        s_hTrayMenuWnd = NULL;
    }
    catch (...)
    {
    }
}

void TrayIcon::ShowBalloonNotification(const std::wstring& title, const std::wstring& message)
{
    if (!m_created || !m_hOwnerWnd) return;

    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = m_hOwnerWnd;
    nid.uID = m_uId;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_NONE;
    StringCchCopyW(nid.szInfoTitle, ARRAYSIZE(nid.szInfoTitle), title.c_str());
    StringCchCopyW(nid.szInfo, ARRAYSIZE(nid.szInfo), message.c_str());
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}
