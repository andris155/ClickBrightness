#include "pch.h"
#include "OverlayWindow.h"
#include "OverlayWindow.xaml.h"

OverlayWindow g_OverlayWindow;

static winrt::ClickBrightness::OverlayWindow s_overlayWindow{ nullptr };

static winrt::ClickBrightness::implementation::OverlayWindow* GetImpl()
{
    if (!s_overlayWindow)
    {
        try
        {
            s_overlayWindow = winrt::make<winrt::ClickBrightness::implementation::OverlayWindow>();
        }
        catch (...)
        {
        }
    }
    if (s_overlayWindow)
    {
        return winrt::get_self<winrt::ClickBrightness::implementation::OverlayWindow>(s_overlayWindow);
    }
    return nullptr;
}

OverlayWindow::~OverlayWindow()
{
    Destroy();
}

bool OverlayWindow::Create()
{
    return (GetImpl() != nullptr);
}

void OverlayWindow::TriggerBrightnessDelta(int delta, bool showOsd)
{
    TriggerBrightnessDeltaForTarget(L"", delta, showOsd);
}

void OverlayWindow::TriggerBrightnessSet(int target, bool showOsd)
{
    TriggerBrightnessSetForTarget(L"", target, showOsd);
}

void OverlayWindow::TriggerBrightnessDeltaForTarget(const std::wstring& targetMonitorId, int delta, bool showOsd)
{
    auto p = GetImpl();
    if (p)
    {
        p->TriggerBrightnessDeltaForTarget(targetMonitorId, delta, showOsd);
    }
}

void OverlayWindow::TriggerTrayWheelForTarget(const std::wstring& targetMonitorId, int delta, int showOsdOverride)
{
    auto p = GetImpl();
    if (p)
    {
        p->TriggerTrayWheelForTarget(targetMonitorId, delta, showOsdOverride);
    }
}

void OverlayWindow::TriggerBrightnessSetForTarget(const std::wstring& targetMonitorId, int target, bool showOsd)
{
    auto p = GetImpl();
    if (p)
    {
        p->TriggerBrightnessSetForTarget(targetMonitorId, target, showOsd);
    }
}

void OverlayWindow::ShowBatchOsd(const std::vector<std::pair<std::wstring, int>>& targets)
{
    if (targets.empty()) return;
    auto p = GetImpl();
    if (p)
    {
        p->ShowBatchOsd(targets);
    }
}

void OverlayWindow::ApplyPendingBrightness()
{
    if (s_overlayWindow)
    {
        auto p = winrt::get_self<winrt::ClickBrightness::implementation::OverlayWindow>(s_overlayWindow);
        if (p) p->ApplyPendingBrightness();
    }
}

void OverlayWindow::CancelPendingChangeForTarget(const std::wstring& targetMonitorId)
{
    if (s_overlayWindow)
    {
        auto p = winrt::get_self<winrt::ClickBrightness::implementation::OverlayWindow>(s_overlayWindow);
        if (p) p->CancelPendingChangeForTarget(targetMonitorId);
    }
}

bool OverlayWindow::HasPendingChange() const
{
    if (s_overlayWindow)
    {
        auto p = winrt::get_self<winrt::ClickBrightness::implementation::OverlayWindow>(s_overlayWindow);
        if (p) return p->HasPendingChange();
    }
    return false;
}

void OverlayWindow::OnThemeChanged()
{
    if (s_overlayWindow)
    {
        auto p = winrt::get_self<winrt::ClickBrightness::implementation::OverlayWindow>(s_overlayWindow);
        if (p) p->UpdateTheme();
    }
}

void OverlayWindow::Hide()
{
    if (s_overlayWindow)
    {
        auto p = winrt::get_self<winrt::ClickBrightness::implementation::OverlayWindow>(s_overlayWindow);
        if (p) p->HideWindow();
    }
}

void OverlayWindow::Destroy()
{
    if (s_overlayWindow)
    {
        auto p = winrt::get_self<winrt::ClickBrightness::implementation::OverlayWindow>(s_overlayWindow);
        if (p) p->DestroyWindow();
        s_overlayWindow = nullptr;
    }
}

void OverlayWindow::ResetGraphicsResources()
{
    // Create the replacement window BEFORE closing the old one so the WinUI 3 window count
    // never drops to 0 (which can trigger FrameworkApplication::StartDesktop / ShutdownQueue).
    auto oldWindow = s_overlayWindow;
    s_overlayWindow = nullptr;
    Create();
    if (oldWindow)
    {
        auto p = winrt::get_self<winrt::ClickBrightness::implementation::OverlayWindow>(oldWindow);
        if (p) p->DestroyWindow();
        oldWindow = nullptr;
    }
}

void OverlayWindow::RefreshOnDisplayChange()
{
    if (s_overlayWindow)
    {
        auto p = winrt::get_self<winrt::ClickBrightness::implementation::OverlayWindow>(s_overlayWindow);
        if (p) p->RefreshOnDisplayChange();
    }
}
