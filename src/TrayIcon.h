#pragma once

#include <windows.h>
#include <shellapi.h>
#include <winrt/Windows.Foundation.h>

#include <d2d1.h>
#include <dwrite_3.h>
#include <wrl/client.h>
#include <string>
#include <vector>
#include <map>

struct MonitorControlConfig;

struct ExtraTraySlot {
    UINT uId = 0;
    std::wstring monitorId;
    HICON iconCache[101] = { nullptr };
    int lastBrightness = -1;
    HICON lastSentIcon = NULL;
    std::wstring lastSentTip;
    bool created = false;
    bool isSyncSlot = false;
};

class TrayIcon {
public:
    TrayIcon();
    ~TrayIcon();

    bool Create(HWND hOwnerWnd, UINT uCallbackMsg, UINT uId);
    void Destroy();

    bool UpdateBrightness(int brightness);
    bool UpdateBrightnessForTarget(const std::wstring& targetMonitorId, int brightness);
    void ShowBalloonNotification(const std::wstring& title, const std::wstring& message);
    void SyncExtraTrayIcons(bool forceRefresh = false);
    std::wstring GetTargetMonitorByTrayId(UINT uId) const;
    bool ResolveWheelTarget(UINT targetToken, std::wstring& outMonitorId, int& outShowOsdOverride) const;
    const std::vector<ExtraTraySlot>& GetExtraSlots() const { return m_extraSlots; }
    void ShowContextMenu(UINT uId = 1);

    HICON CreateBrightnessIconForConfig(int brightness, const MonitorControlConfig& cfg);
    void InvalidateIconCache();
    void OnThemeChanged();
    void OnLanguageChanged();
    void ResetGraphicsResources();
    void UpdateWheelHook();
    void RefreshWheelHookRects();

    HWND GetOwnerWnd() const { return m_hOwnerWnd; }
    UINT GetId() const { return m_uId; }

    static bool IsTrayColorLight();
    static HICON LoadCustomIconForSpec(const std::wstring& spec, int iconSize);
    static std::wstring PickCustomIcon(HWND hWndParent, const std::wstring& currentSpec);
    static winrt::Windows::Foundation::IAsyncOperation<winrt::hstring> PickCustomIconFileAsync(HWND hWndParent, std::wstring currentSpec);

private:
    void InitD2D();
    void CleanupD2D();
    HICON GetOrLoadCustomIcon(const std::wstring& spec, int iconSize);
    bool UpdateExtraSlotIcon(ExtraTraySlot& slot, int brightness);

    HWND m_hOwnerWnd;
    UINT m_uId;
    UINT m_uCallbackMsg;
    HICON m_hBaseSunIcon;
    HICON m_iconCache[101];
    std::map<std::wstring, HICON> m_customIconCache;
    std::vector<ExtraTraySlot> m_extraSlots;
    int m_lastBrightness;
    int m_lastSyncBaseBrightness{ 0 };
    bool m_hasLastSyncBase{ false };
    HICON m_lastSentIcon{ NULL };
    std::wstring m_lastSentTip;
    std::wstring m_cachedMainMonitorId;
    bool m_created;
    bool m_lastTrayWasLight;

    Microsoft::WRL::ComPtr<ID2D1Factory> m_pD2DFactory;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_pDWriteFactory;
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> m_pRenderingParams;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> m_pDCRenderTarget;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_pBrush;
};

extern TrayIcon g_TrayIcon;
void CloseTrayMenu();
