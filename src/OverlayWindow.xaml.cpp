#include "pch.h"
#include "OverlayWindow.xaml.h"
#if __has_include("OverlayWindow.g.cpp")
#include "OverlayWindow.g.cpp"
#endif

#include "MonitorManager.h"
#include "TrayIcon.h"
#include "FlyoutWindow.h"
#include "Settings.h"
#include "ScheduleManager.h"
#include "LocalizationManager.h"
#include "DpiHelper.h"
#include "ThemeHelper.h"
#include "resource.h"

#include <microsoft.ui.xaml.window.h>
#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Microsoft.UI.Composition.SystemBackdrops.h>
#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <dwmapi.h>
#include <commctrl.h>
#include <algorithm>
#include <cmath>

namespace winrt::ClickBrightness::implementation
{
    static bool AreSameTarget(const std::wstring& a, const std::wstring& b)
    {
        const std::wstring effMainId = g_MonitorManager.GetEffectiveMainMonitorId();
        auto isSync = [&effMainId](const std::wstring& id) {
            return id.empty() || _wcsicmp(id.c_str(), L"__SYNC__") == 0 ||
                   (!effMainId.empty() && _wcsicmp(id.c_str(), effMainId.c_str()) == 0);
        };
        return (isSync(a) && isSync(b)) || _wcsicmp(a.c_str(), b.c_str()) == 0;
    }

    void OverlayWindow::InitSunIconVisual(SunIconVisual& visual, const winrt::Microsoft::UI::Xaml::Controls::Grid& host, double sizeDip, const winrt::Microsoft::UI::Xaml::Media::Brush& brush)
    {
        host.UseLayoutRounding(false);
        host.Children().Clear();

        constexpr double kDesignSize = 16.0;
        winrt::Microsoft::UI::Xaml::Controls::Grid iconGrid;
        iconGrid.Width(kDesignSize);
        iconGrid.Height(kDesignSize);
        iconGrid.UseLayoutRounding(false);
        iconGrid.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Center);
        iconGrid.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

        // Center sun ring (exact Segoe Fluent Icons E706: 8x8 outer diameter, 1.0px stroke)
        winrt::Microsoft::UI::Xaml::Shapes::Ellipse core;
        core.Width(8.0);
        core.Height(8.0);
        core.StrokeThickness(1.0);
        core.Stroke(brush);
        core.UseLayoutRounding(false);
        core.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Center);
        core.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
        iconGrid.Children().Append(core);

        visual.core = core;

        // Rotating container for all 8 rays (Windows 11 brightness OSD style)
        winrt::Microsoft::UI::Xaml::Controls::Grid raysContainer;
        raysContainer.Width(kDesignSize);
        raysContainer.Height(kDesignSize);
        raysContainer.UseLayoutRounding(false);
        raysContainer.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Center);
        raysContainer.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
        raysContainer.RenderTransformOrigin({ 0.5f, 0.5f });

        winrt::Microsoft::UI::Xaml::Media::RotateTransform raysRot;
        raysRot.Angle(0.0);
        raysContainer.RenderTransform(raysRot);

        visual.raysContainer = raysContainer;
        visual.raysRotation = raysRot;

        // 8 evenly spaced rays around the ring
        for (int i = 0; i < 8; ++i)
        {
            winrt::Microsoft::UI::Xaml::Controls::Grid raySlot;
            raySlot.Width(kDesignSize);
            raySlot.Height(kDesignSize);
            raySlot.UseLayoutRounding(false);
            raySlot.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Center);
            raySlot.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
            raySlot.RenderTransformOrigin({ 0.5f, 0.5f });

            winrt::Microsoft::UI::Xaml::Media::RotateTransform rot;
            rot.Angle(i * 45.0);
            raySlot.RenderTransform(rot);

            // Exact Segoe Fluent Icons E706 ray: 1.0x2.0 capsule with 0.5px rounded caps
            winrt::Microsoft::UI::Xaml::Shapes::Rectangle ray;
            ray.Width(1.0);
            ray.Height(2.0);
            ray.RadiusX(0.5);
            ray.RadiusY(0.5);
            ray.Fill(brush);
            ray.UseLayoutRounding(false);
            ray.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Center);
            ray.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
            ray.RenderTransformOrigin({ 0.5f, 0.5f });

            winrt::Microsoft::UI::Xaml::Media::TransformGroup tg;
            winrt::Microsoft::UI::Xaml::Media::ScaleTransform sc;
            sc.ScaleX(1.0);
            sc.ScaleY(1.0);
            winrt::Microsoft::UI::Xaml::Media::TranslateTransform tr;
            tr.Y(-7.0);
            tg.Children().Append(sc);
            tg.Children().Append(tr);
            ray.RenderTransform(tg);

            raySlot.Children().Append(ray);
            raysContainer.Children().Append(raySlot);

            visual.rays[i] = ray;
            visual.rayScales[i] = sc;
            visual.rayTranslates[i] = tr;
        }

        iconGrid.Children().Append(raysContainer);

        if (std::fabs(sizeDip - kDesignSize) > 0.01)
        {
            winrt::Microsoft::UI::Xaml::Controls::Viewbox vb;
            vb.Width(sizeDip);
            vb.Height(sizeDip);
            vb.Stretch(winrt::Microsoft::UI::Xaml::Media::Stretch::Uniform);
            vb.Child(iconGrid);
            host.Children().Append(vb);
        }
        else
        {
            host.Children().Append(iconGrid);
        }

        visual.root = host;
        visual.initialized = true;
        ApplySunIconVisual(visual);
    }

    void OverlayWindow::SetSunIconForeground(SunIconVisual& visual, const winrt::Microsoft::UI::Xaml::Media::Brush& brush)
    {
        if (!visual.initialized) return;
        if (visual.core) visual.core.Stroke(brush);
        for (int i = 0; i < 8; ++i)
        {
            if (visual.rays[i]) visual.rays[i].Fill(brush);
        }
    }

    void OverlayWindow::ApplySunIconVisual(SunIconVisual& visual)
    {
        if (!visual.initialized) return;
        double p = (std::clamp)(visual.currentProgress, 0.0, 1.0);

        // Smooth clockwise rotation across 0% -> 100% (90° lands upright at 0%, 50%, 100%)
        if (visual.raysRotation)
        {
            visual.raysRotation.Angle(90.0 * p);
        }

        // Morph rays from 1.0x1.0 dots at r=5.5 (0%) to exact E706 1.0x2.0 rays at r=7.0 (100%)
        double scaleY = 0.5 + 0.5 * p;
        double translateY = -(5.5 + 1.5 * p);

        for (int i = 0; i < 8; ++i)
        {
            if (visual.rayScales[i])
            {
                visual.rayScales[i].ScaleY(scaleY);
            }
            if (visual.rayTranslates[i])
            {
                visual.rayTranslates[i].Y(translateY);
            }
        }
    }

    void OverlayWindow::SetSunIconBrightness(SunIconVisual& visual, int brightness, bool animate)
    {
        double target = (std::clamp)(brightness / 100.0, 0.0, 1.0);

        if (!animate || !g_Settings.osdShowAnimation)
        {
            visual.startProgress = target;
            visual.targetProgress = target;
            visual.currentProgress = target;
            visual.animElapsedSec = 0.0;
            visual.isAnimating = false;
            ApplySunIconVisual(visual);
            return;
        }

        if (std::fabs(target - visual.targetProgress) < 0.0005 && visual.isAnimating)
        {
            return;
        }

        if (std::fabs(target - visual.currentProgress) <= 0.0005)
        {
            visual.startProgress = target;
            visual.targetProgress = target;
            visual.currentProgress = target;
            visual.animElapsedSec = 0.0;
            visual.isAnimating = false;
            ApplySunIconVisual(visual);
            return;
        }

        visual.startProgress = visual.currentProgress;
        visual.targetProgress = target;
        visual.animElapsedSec = 0.0;
        visual.animDurationSec = 0.167; // WinUI 3 / Fluent Design FastOutSlowIn duration
        visual.isAnimating = true;
        ApplySunIconVisual(visual);

        if (!m_iconAnimating)
        {
            QueryPerformanceCounter(&m_lastIconAnimQpc);
            m_iconAnimating = true;
        }
        EnsureRenderingHook();
    }

    bool OverlayWindow::StepSunIconAnimation(SunIconVisual& visual, double dtSec)
    {
        if (!visual.initialized || !visual.isAnimating) return false;

        visual.animElapsedSec += dtSec;
        double t = (visual.animDurationSec > 0.0) ? (visual.animElapsedSec / visual.animDurationSec) : 1.0;
        if (t >= 1.0)
        {
            visual.currentProgress = visual.targetProgress;
            visual.isAnimating = false;
            ApplySunIconVisual(visual);
            return false;
        }
        if (t < 0.0) t = 0.0;

        // Fluent Design cubic-out deceleration curve (0, 0, 0, 1 feel)
        double inv = 1.0 - t;
        double eased = 1.0 - (inv * inv * inv);
        visual.currentProgress = visual.startProgress + (visual.targetProgress - visual.startProgress) * eased;
        ApplySunIconVisual(visual);
        return true;
    }

    void OverlayWindow::UpdateSingleIndicatorBar(double progress)
    {
        double trackW = TrackGrid().ActualWidth();
        if (trackW <= 0) trackW = 110.0; // standard width in DIPs matching Windows 11 volume changer

        double p = (std::clamp)(progress, 0.0, 1.0);
        if (p <= 0.001)
        {
            IndicatorBorder().Width(0.0);
        }
        else
        {
            double fillW = p * trackW;
            if (fillW < 4.0) fillW = 4.0; // min width matching 2px corner radius
            if (fillW > trackW) fillW = trackW;
            IndicatorBorder().Width(fillW);
        }
    }

    void OverlayWindow::EnsureRenderingHook()
    {
        if (m_renderingToken.value == 0)
        {
            m_renderingToken = winrt::Microsoft::UI::Xaml::Media::CompositionTarget::Rendering(
                [weak = get_weak()](auto&&, auto&&)
                {
                    if (auto self = weak.get()) self->OnRenderingTick();
                });
        }
    }

    void OverlayWindow::ReleaseRenderingHookIfIdle()
    {
        if (m_animState == AnimState::None && !m_iconAnimating && m_renderingToken.value != 0)
        {
            try
            {
                winrt::Microsoft::UI::Xaml::Media::CompositionTarget::Rendering(m_renderingToken);
            }
            catch (...) {}
            m_renderingToken = {};
        }
    }

    void OverlayWindow::OnRenderingTick()
    {
        if (m_animState != AnimState::None)
        {
            UpdateAnimation();
        }

        if (m_iconAnimating)
        {
            static LARGE_INTEGER s_freq = []() {
                LARGE_INTEGER f{};
                QueryPerformanceFrequency(&f);
                return f;
            }();

            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            double dtSec = (double)(now.QuadPart - m_lastIconAnimQpc.QuadPart) / (double)s_freq.QuadPart;
            m_lastIconAnimQpc = now;
            if (dtSec < 0.0) dtSec = 0.0;
            if (dtSec > 0.05) dtSec = 0.05;

            bool singleWasAnimating = m_singleSunIcon.isAnimating;
            bool stillMoving = StepSunIconAnimation(m_singleSunIcon, dtSec);
            if (singleWasAnimating)
            {
                UpdateSingleIndicatorBar(m_singleSunIcon.currentProgress);
            }
            for (auto& pair : m_multiSunIcons)
            {
                if (StepSunIconAnimation(pair.second, dtSec))
                {
                    stillMoving = true;
                }
            }

            if (!stillMoving)
            {
                m_iconAnimating = false;
            }
        }

        ReleaseRenderingHookIfIdle();
    }

    OverlayWindow::OverlayWindow()
    {
        InitializeComponent();
        bool isDark = ThemeHelper::IsOverlayInDarkMode(g_Settings.overlayTheme);
        RootGrid().RequestedTheme(isDark ? winrt::Microsoft::UI::Xaml::ElementTheme::Dark : winrt::Microsoft::UI::Xaml::ElementTheme::Light);
        SetupWindow();
        SetupBackdrop();

        // Pre-warm layout and DirectX composition offscreen at startup
        // Pre-scaled to primary monitor DPI to prevent first-hit WM_DPICHANGED / swapchain resize
        if (m_hwnd)
        {
            auto primary = Microsoft::UI::Windowing::DisplayArea::Primary();
            UINT dpi = DpiHelper::GetDpiForDisplayArea(primary);
            if (dpi == 0) dpi = GetDpiForSystem();
            if (dpi == 0) dpi = 96;

            int width = DpiHelper::Scale(194, dpi);
            int height = DpiHelper::Scale(47, dpi);
            m_lastW = width;
            m_lastH = height;

            BOOL cloak = TRUE;
            DwmSetWindowAttribute(m_hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
            HWND hPrevForeground = GetForegroundWindow();
            SetWindowPos(m_hwnd, NULL, 0, 0, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            this->Activate();
            RootGrid().UpdateLayout();
            if (hPrevForeground && hPrevForeground != m_hwnd)
            {
                SetForegroundWindow(hPrevForeground);
            }
        }
    }

    OverlayWindow::~OverlayWindow()
    {
        DestroyWindow();
    }

    void OverlayWindow::SetupWindow()
    {
        auto windowNative = this->try_as<::IWindowNative>();
        if (windowNative)
        {
            windowNative->get_WindowHandle(&m_hwnd);
        }

        if (m_hwnd)
        {
            auto windowId = winrt::Microsoft::UI::GetWindowIdFromWindow(m_hwnd);
            m_appWindow = winrt::Microsoft::UI::Windowing::AppWindow::GetFromWindowId(windowId);

            if (m_appWindow)
            {
                auto presenter = m_appWindow.Presenter().try_as<winrt::Microsoft::UI::Windowing::OverlappedPresenter>();
                if (presenter)
                {
                    presenter.SetBorderAndTitleBar(false, false);
                    presenter.IsAlwaysOnTop(true);
                    presenter.IsResizable(false);
                    presenter.IsMinimizable(false);
                    presenter.IsMaximizable(false);
                }
            }

            // 1. Strip standard window frame styles (caption, thickframe, borders) to remove white border lines
            LONG_PTR style = GetWindowLongPtrW(m_hwnd, GWL_STYLE);
            style &= ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER | WS_DLGFRAME);
            style |= WS_POPUP;
            SetWindowLongPtrW(m_hwnd, GWL_STYLE, style);

            // 2. Window styles: toolwindow, topmost, noactivate, no edges
            LONG_PTR exStyle = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
            exStyle &= ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE | WS_EX_DLGMODALFRAME | WS_EX_LAYERED);
            exStyle |= WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
            SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, exStyle);

            // 3. Window corners: round window frame
            DWM_WINDOW_CORNER_PREFERENCE cornerPref = DWMWCP_ROUND;
            DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));

            // 4. Immersive dark mode attribute
            bool isDark = ThemeHelper::IsOverlayInDarkMode(g_Settings.overlayTheme);
            BOOL darkMode = isDark ? TRUE : FALSE;
            DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkMode, sizeof(darkMode));

            // 5. Border: native FlyoutWindow DWM border (DWMWA_COLOR_DEFAULT)
            COLORREF borderColor = DWMWA_COLOR_DEFAULT;
            DwmSetWindowAttribute(m_hwnd, DWMWA_BORDER_COLOR, &borderColor, sizeof(borderColor));

            // 6. Disable DWM system backdrop so DesktopAcrylicController owns transparency
            int backdropType = DWMSBT_NONE;
            DwmSetWindowAttribute(m_hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdropType, sizeof(backdropType));

            // 7. Instant snappy display (no DWM open/close animation lag)
            BOOL forceDisableTransitions = TRUE;
            DwmSetWindowAttribute(m_hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &forceDisableTransitions, sizeof(forceDisableTransitions));

            // 8. Keep shadow effect under overlay
            int ncPolicy = 0; // DWMNCRP_USEWINDOWSTYLE
            DwmSetWindowAttribute(m_hwnd, DWMWA_NCRENDERING_POLICY, &ncPolicy, sizeof(ncPolicy));

            SetWindowPos(m_hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOACTIVATE);

            // Subclass window for click-through and timers
            SetWindowSubclass(m_hwnd, SubclassProc, 2, reinterpret_cast<DWORD_PTR>(this));
        }

        // Keep indicator size in sync with track size
        TrackGrid().SizeChanged([weak = get_weak()](auto&&, auto&&)
        {
            if (auto self = weak.get())
            {
                self->UpdateContent(self->m_displayedBrightness);
            }
        });

        m_displayedBrightness = g_Settings.cachedBrightness;
        m_pendingBrightness = m_displayedBrightness;

        bool isDark = ThemeHelper::IsOverlayInDarkMode(g_Settings.overlayTheme);
        winrt::Windows::UI::Color initFg = isDark
            ? winrt::Microsoft::UI::Colors::White()
            : winrt::Microsoft::UI::ColorHelper::FromArgb(255, 28, 28, 28);
        auto initFgBrush = winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(initFg);
        InitSunIconVisual(m_singleSunIcon, SunIcon(), 16.0, initFgBrush);
        SetSunIconBrightness(m_singleSunIcon, m_displayedBrightness, false);

        UpdateContent(m_displayedBrightness);
    }

    void OverlayWindow::SetupBackdrop()
    {
        if (!g_Settings.transparencyEnabled)
        {
            DetachBackdrop();
            UpdateTheme();
            return;
        }

        if (m_acrylicBackdrop.IsAttached())
        {
            return;
        }

        bool isDark = ThemeHelper::IsOverlayInDarkMode(g_Settings.overlayTheme);
        m_acrylicBackdrop.Attach(this, isDark);

        UpdateTheme();
    }

    void OverlayWindow::DetachBackdrop()
    {
        m_acrylicBackdrop.Detach();
    }

    void OverlayWindow::UpdateTheme()
    {
        bool isDark = ThemeHelper::IsOverlayInDarkMode(g_Settings.overlayTheme);
        int curTrans = g_Settings.transparencyEnabled ? 1 : 0;
        const auto mainCfg = g_Settings.GetEffectiveMonitorConfig(g_MonitorManager.GetEffectiveMainMonitorId());
        COLORREF accCol = mainCfg.overlayUseWindowsAccent
            ? ThemeHelper::GetAccentColors().GetForTheme(!isDark)
            : ((mainCfg.overlayUseDualColors && isDark) ? mainCfg.overlayAccentColorDark : mainCfg.overlayAccentColor);

        if (m_lastTheme == (isDark ? 1 : 0) && m_lastTransparency == curTrans && m_lastAccentCol == accCol)
        {
            return;
        }
        bool themeChanged = (m_lastTheme != (isDark ? 1 : 0));
        bool transChanged = (m_lastTransparency != curTrans);
        m_lastTheme = (isDark ? 1 : 0);
        m_lastTransparency = curTrans;
        m_lastAccentCol = accCol;

        if (themeChanged || transChanged)
        {
            RootGrid().RequestedTheme(isDark ? winrt::Microsoft::UI::Xaml::ElementTheme::Dark : winrt::Microsoft::UI::Xaml::ElementTheme::Light);

            if (g_Settings.transparencyEnabled)
            {
                if (!m_acrylicBackdrop.IsAttached())
                {
                    SetupBackdrop();
                }
                if (m_acrylicBackdrop.IsAttached())
                {
                    RootGrid().Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(winrt::Microsoft::UI::Colors::Transparent()));
                }
                else
                {
                    winrt::Windows::UI::Color solidBg = isDark
                        ? winrt::Microsoft::UI::ColorHelper::FromArgb(255, 44, 44, 44)
                        : winrt::Microsoft::UI::ColorHelper::FromArgb(255, 243, 243, 243);
                    RootGrid().Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(solidBg));
                }
            }
            else
            {
                DetachBackdrop();
                winrt::Windows::UI::Color solidBg = isDark
                    ? winrt::Microsoft::UI::ColorHelper::FromArgb(255, 44, 44, 44)
                    : winrt::Microsoft::UI::ColorHelper::FromArgb(255, 243, 243, 243);
                RootGrid().Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(solidBg));
            }

            // Tell DWM whether to render dark or light transient acrylic (matches Windows volume flyout)
            if (m_hwnd)
            {
                BOOL darkMode = isDark ? TRUE : FALSE;
                DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkMode, sizeof(darkMode));
            }

            // Layout matching FlyoutWindow (no inner XAML border, native DWM border handles frame)
            PillBorder().Margin(winrt::Microsoft::UI::Xaml::Thickness{ 0, 0, 0, 0 });
            PillBorder().Padding(winrt::Microsoft::UI::Xaml::Thickness{ 0, 0, 0, 0 });
            PillBorder().BorderThickness(winrt::Microsoft::UI::Xaml::Thickness{ 0, 0, 0, 0 });
            PillBorder().BorderBrush(nullptr);
            PillBorder().CornerRadius(winrt::Microsoft::UI::Xaml::CornerRadius{ 8, 8, 8, 8 });

            m_acrylicBackdrop.SetTheme(isDark);

            winrt::Windows::UI::Color fgColor = isDark
                ? winrt::Microsoft::UI::Colors::White()
                : winrt::Microsoft::UI::ColorHelper::FromArgb(255, 28, 28, 28);

            auto fgBrush = winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(fgColor);
            SetSunIconForeground(m_singleSunIcon, fgBrush);
            StaticSunIcon().Foreground(fgBrush);
            for (auto& pair : m_multiSunIcons)
            {
                SetSunIconForeground(pair.second, fgBrush);
            }
            PercentText().Foreground(fgBrush);

            winrt::Windows::UI::Color trackBg = isDark
                ? winrt::Microsoft::UI::ColorHelper::FromArgb(135, 255, 255, 255)
                : winrt::Microsoft::UI::ColorHelper::FromArgb(120, 0, 0, 0);

            TrackGrid().Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(trackBg));
        }

        winrt::Windows::UI::Color accColor = winrt::Microsoft::UI::ColorHelper::FromArgb(
            255, GetRValue(accCol), GetGValue(accCol), GetBValue(accCol)
        );
        IndicatorBorder().Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(accColor));
    }

    void OverlayWindow::ResetGraphics()
    {
        DetachBackdrop();
        SetupBackdrop();
        UpdateTheme();
        if (!m_isVisible)
        {
            RefreshOnDisplayChange();
        }
    }

    void OverlayWindow::RefreshOnDisplayChange()
    {
        if (!m_hwnd) return;
        if (!m_isVisible)
        {
            auto primary = Microsoft::UI::Windowing::DisplayArea::Primary();
            HMONITOR hMon = primary ? winrt::Microsoft::UI::GetMonitorFromDisplayId(primary.DisplayId()) : NULL;
            UINT dpi = GetCurrentDpi(hMon);
            int width = DpiHelper::Scale(m_osdWidthDip, dpi);
            int height = DpiHelper::Scale(m_osdHeightDip, dpi);
            if (m_lastW != width || m_lastH != height)
            {
                m_lastW = width;
                m_lastH = height;
                SetWindowPos(m_hwnd, NULL, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                RootGrid().UpdateLayout();
            }
        }
        else
        {
            PositionWindow();
        }
    }

    void OverlayWindow::UpdateContent(int brightness)
    {
        PercentText().Text(std::to_wstring(brightness));
        if (g_Settings.osdAnimateIcon)
        {
            SunIcon().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
            StaticSunIcon().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            SetSunIconBrightness(m_singleSunIcon, brightness, true);
            UpdateSingleIndicatorBar(m_singleSunIcon.currentProgress);
        }
        else
        {
            SunIcon().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            StaticSunIcon().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
            SetSunIconBrightness(m_singleSunIcon, brightness, false);
            UpdateSingleIndicatorBar(brightness / 100.0);
        }
    }

    void OverlayWindow::UpdateMultiContent(const std::wstring& targetMonitorId, int brightness)
    {
        auto entries = g_MonitorManager.GetChangedMonitorsForTarget(targetMonitorId, brightness);
        if (entries.empty())
        {
            m_multiSunIcons.clear();
            SingleRowGrid().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
            MultiRowsPanel().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            m_osdWidthDip = 194;
            m_osdHeightDip = 47;
            PercentText().Opacity(1.0);
            UpdateContent(brightness);
            return;
        }
        UpdateMultiContentEntries(entries);
    }

    void OverlayWindow::UpdateMultiContentEntries(const std::vector<BrightnessChangeEntry>& entries)
    {
        if (entries.empty())
        {
            m_multiSunIcons.clear();
            SingleRowGrid().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
            MultiRowsPanel().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            m_osdWidthDip = 194;
            m_osdHeightDip = 47;
            PercentText().Opacity(1.0);
            UpdateContent(m_displayedBrightness);
            return;
        }

        // Count enabled monitors total
        int enabledTotal = 0;
        for (const auto& mon : g_MonitorManager.GetMonitors())
        {
            if (g_Settings.IsMonitorSelected(mon.id)) enabledTotal++;
        }

        bool isDark = ThemeHelper::IsOverlayInDarkMode(g_Settings.overlayTheme);
        if (entries.size() == 1 && enabledTotal <= 1)
        {
            m_multiSunIcons.clear();
            SingleRowGrid().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
            MultiRowsPanel().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            m_osdWidthDip = 194;
            m_osdHeightDip = 47;

            COLORREF accCol = entries[0].useWindowsAccent
                ? ThemeHelper::GetAccentColors().GetForTheme(!isDark)
                : entries[0].accentColor;
            m_lastAccentCol = accCol;
            IndicatorBorder().Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(
                winrt::Microsoft::UI::ColorHelper::FromArgb(255, GetRValue(accCol), GetGValue(accCol), GetBValue(accCol))));
            PercentText().Opacity(entries[0].isPoweredOff ? 0.55 : 1.0);
            UpdateContent(entries[0].brightness);
            return;
        }

        SingleRowGrid().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        MultiRowsPanel().Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
        MultiRowsPanel().Children().Clear();

        // Snapshot previous visual states so rebuilding multi-rows animates smoothly
        std::unordered_map<std::wstring, SunIconVisual> prevIcons;
        for (auto& p : m_multiSunIcons)
        {
            prevIcons[p.first] = std::move(p.second);
        }
        m_multiSunIcons.clear();

        winrt::Windows::UI::Color fgColor = isDark
            ? winrt::Microsoft::UI::Colors::White()
            : winrt::Microsoft::UI::ColorHelper::FromArgb(255, 28, 28, 28);
        winrt::Windows::UI::Color secColor = isDark
            ? winrt::Microsoft::UI::ColorHelper::FromArgb(200, 220, 220, 220)
            : winrt::Microsoft::UI::ColorHelper::FromArgb(200, 60, 60, 60);
        winrt::Windows::UI::Color trackBg = isDark
            ? winrt::Microsoft::UI::ColorHelper::FromArgb(135, 255, 255, 255)
            : winrt::Microsoft::UI::ColorHelper::FromArgb(120, 0, 0, 0);

        auto fgBrush = winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(fgColor);
        auto secBrush = winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(secColor);
        auto trackBrush = winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(trackBg);

        for (const auto& entry : entries)
        {
            winrt::Microsoft::UI::Xaml::Controls::StackPanel rowPanel;
            rowPanel.Spacing(4);

            // Top row: Monitor Name + Brightness %
            winrt::Microsoft::UI::Xaml::Controls::Grid topGrid;
            winrt::Microsoft::UI::Xaml::Controls::TextBlock nameText;
            nameText.Text(entry.displayName);
            nameText.FontSize(11.5);
            nameText.Foreground(secBrush);
            nameText.TextTrimming(winrt::Microsoft::UI::Xaml::TextTrimming::CharacterEllipsis);
            nameText.MaxWidth(entry.isPoweredOff ? 125 : 155);
            nameText.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Left);
            nameText.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

            winrt::Microsoft::UI::Xaml::Controls::TextBlock pctText;
            if (entry.isPoweredOff)
            {
                pctText.Text(std::to_wstring(entry.brightness) + L"% (" + g_Loc.Get(L"Common_Off", L"Off") + L")");
                pctText.Opacity(0.55);
            }
            else
            {
                pctText.Text(std::to_wstring(entry.brightness) + L"%");
                pctText.Opacity(1.0);
            }
            pctText.FontSize(12);
            pctText.Foreground(fgBrush);
            pctText.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Right);
            pctText.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

            topGrid.Children().Append(nameText);
            topGrid.Children().Append(pctText);
            rowPanel.Children().Append(topGrid);

            // Bottom row: SunIcon (animated or original static E706) + Bar
            winrt::Microsoft::UI::Xaml::Controls::Grid barGrid;
            if (g_Settings.osdAnimateIcon)
            {
                winrt::Microsoft::UI::Xaml::Controls::Grid iconHost;
                iconHost.Width(14);
                iconHost.Height(14);
                iconHost.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Left);
                iconHost.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

                SunIconVisual sunVis;
                auto prevIt = prevIcons.find(entry.monitorId);
                if (prevIt != prevIcons.end())
                {
                    sunVis.currentProgress = prevIt->second.currentProgress;
                }
                else
                {
                    auto bIt = m_lastMonitorBrightness.find(entry.monitorId);
                    int prevB = (bIt != m_lastMonitorBrightness.end()) ? bIt->second : entry.brightness;
                    sunVis.currentProgress = (std::clamp)(prevB / 100.0, 0.0, 1.0);
                }
                InitSunIconVisual(sunVis, iconHost, 14.0, fgBrush);
                SetSunIconBrightness(sunVis, entry.brightness, true);
                m_multiSunIcons.emplace_back(entry.monitorId, std::move(sunVis));
                barGrid.Children().Append(iconHost);
            }
            else
            {
                winrt::Microsoft::UI::Xaml::Controls::FontIcon icon;
                icon.Glyph(L"\uE706");
                icon.FontSize(13);
                icon.Width(14);
                icon.Height(14);
                icon.Foreground(fgBrush);
                icon.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Left);
                icon.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
                barGrid.Children().Append(icon);
            }
            m_lastMonitorBrightness[entry.monitorId] = entry.brightness;

            constexpr double trackW = 172.0;
            winrt::Microsoft::UI::Xaml::Controls::Grid track;
            track.Width(trackW);
            track.Height(4);
            track.CornerRadius({ 2, 2, 2, 2 });
            track.Background(trackBrush);
            track.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Right);
            track.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);

            winrt::Microsoft::UI::Xaml::Controls::Border indicator;
            indicator.Height(4);
            indicator.CornerRadius({ 2, 2, 2, 2 });
            indicator.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Left);
            COLORREF accCol = entry.useWindowsAccent
                ? ThemeHelper::GetAccentColors().GetForTheme(!isDark)
                : entry.accentColor;
            indicator.Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(
                winrt::Microsoft::UI::ColorHelper::FromArgb(255, GetRValue(accCol), GetGValue(accCol), GetBValue(accCol))));
            if (entry.brightness <= 0)
            {
                indicator.Width(0.0);
            }
            else
            {
                double fillW = (entry.brightness / 100.0) * trackW;
                if (fillW < 4.0) fillW = 4.0;
                if (fillW > trackW) fillW = trackW;
                indicator.Width(fillW);
            }
            track.Children().Append(indicator);

            barGrid.Children().Append(track);
            rowPanel.Children().Append(barGrid);

            MultiRowsPanel().Children().Append(rowPanel);
        }

        int n = static_cast<int>(entries.size());
        m_osdWidthDip = 220;
        m_osdHeightDip = n * 35 + (n - 1) * 6 + 16;
    }

    void OverlayWindow::PositionWindow()
    {
        if (!m_hwnd || !m_appWindow) return;

        auto primary = Microsoft::UI::Windowing::DisplayArea::Primary();
        if (!primary) return;
        auto workArea = primary.WorkArea();
        HMONITOR hMon = winrt::Microsoft::UI::GetMonitorFromDisplayId(primary.DisplayId());

        UINT dpi = GetCurrentDpi(hMon);
        int width = DpiHelper::Scale(m_osdWidthDip, dpi);
        int height = DpiHelper::Scale(m_osdHeightDip, dpi);
        int marginBottom = DpiHelper::Scale(16, dpi);
        int extraBottomOffset = g_Settings.osdAboveWindowsOsd ? DpiHelper::Scale(47 + 8, dpi) : 0;
        m_slideOffset = height + marginBottom + extraBottomOffset;

        int targetX = workArea.X + (workArea.Width - width) / 2;
        int targetY = workArea.Y + workArea.Height - height - marginBottom - extraBottomOffset;

        // Place right behind the primary taskbar in topmost Z-order so it emerges from under it
        HWND hInsertAfter = HWND_TOPMOST;
        HWND hTray = FindWindowW(L"Shell_TrayWnd", NULL);
        if (hTray && (GetWindowLongPtrW(hTray, GWL_EXSTYLE) & WS_EX_TOPMOST))
        {
            auto trayArea = Microsoft::UI::Windowing::DisplayArea::GetFromWindowId(
                winrt::Microsoft::UI::GetWindowIdFromWindow(hTray),
                Microsoft::UI::Windowing::DisplayAreaFallback::Primary);
            if (trayArea && trayArea.DisplayId().Value == primary.DisplayId().Value)
            {
                hInsertAfter = hTray;
            }
        }

        bool sizeChanged = (m_lastW != width || m_lastH != height);
        bool posChanged = (m_lastX != targetX || m_lastY != targetY || sizeChanged);
        m_lastX = targetX;
        m_lastY = targetY;
        m_lastW = width;
        m_lastH = height;

        UINT swpFlags = SWP_NOACTIVATE;
        if (!sizeChanged)
        {
            swpFlags |= SWP_NOSIZE;
        }

        if (!m_isVisible)
        {
            SetupBackdrop();
            BOOL cloak = TRUE;
            DwmSetWindowAttribute(m_hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
            m_currentY = g_Settings.osdShowAnimation ? (targetY + m_slideOffset) : targetY;
            SetWindowPos(m_hwnd, hInsertAfter, targetX, m_currentY, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOCOPYBITS);
            if (sizeChanged)
            {
                RootGrid().UpdateLayout();
            }
            ScheduleUncloakTimer();
            m_isVisible = true;
            m_animState = AnimState::None; // StartShowAnimation() initializes slide params and sets Showing
        }
        else if (m_animState == AnimState::Hiding)
        {
            if (posChanged)
            {
                SetWindowPos(m_hwnd, hInsertAfter, targetX, m_currentY, width, height, swpFlags);
            }
            ScheduleUncloakTimer();
            m_animState = AnimState::None; // StartShowAnimation() initializes slide params and sets Showing
            ReleaseRenderingHookIfIdle();
        }
        else if (m_animState == AnimState::Showing)
        {
            if (posChanged)
            {
                m_animEndY = targetY;
                SetWindowPos(m_hwnd, hInsertAfter, targetX, m_currentY, width, height, swpFlags);
            }
        }
        else if (posChanged)
        {
            m_currentY = targetY;
            SetWindowPos(m_hwnd, hInsertAfter, targetX, targetY, width, height, swpFlags);
        }
    }

    void OverlayWindow::TriggerBrightnessDelta(int delta, bool showOsd)
    {
        TriggerBrightnessDeltaForTarget(L"", delta, showOsd);
    }

    void OverlayWindow::TriggerBrightnessDeltaForTarget(const std::wstring& targetMonitorId, int delta, bool showOsd)
    {
        g_FlyoutWindow.ApplyPendingBrightness();
        if (m_hasPendingChange && !AreSameTarget(m_pendingTargetMonitorId, targetMonitorId))
        {
            ApplyPendingBrightness();
        }
        m_pendingTargetMonitorId = targetMonitorId;
        int minB = 0, maxB = 100;
        g_MonitorManager.GetTargetBounds(targetMonitorId, minB, maxB);
        int cur = m_hasPendingChange ? m_pendingBrightness : g_MonitorManager.GetTargetControlBrightness(targetMonitorId);
        int target = (std::clamp)(cur + delta, minB, maxB);
        m_displayedBrightness = target;
        m_pendingBrightness = target;
        m_hasPendingChange = true;
        ScheduleManager::CancelGradualTransition(targetMonitorId);

        bool dndSuppressed = (g_Settings.osdSuppressOnDnd && ThemeHelper::IsDoNotDisturbActive());
        if (showOsd && !dndSuppressed)
        {
            UpdateMultiContent(targetMonitorId, target);
            PositionWindow();

            // Reset hide timer with deadline timestamp tracking to prevent timer race conditions
            int timeout = g_Settings.overlayTimeoutMs;
            if (timeout < 200) timeout = 500;

            ULONGLONG now = GetTickCount64();
            m_hideAfterTick = now + timeout;
            ScheduleHideTimer(timeout);
        }

        // Hardware delay logic
        bool bypassDelay = g_MonitorManager.ShouldBypassDelayLimits(targetMonitorId);
        if (!g_Settings.hotkeyDelayEnabled || bypassDelay)
        {
            ApplyPendingBrightness();
        }
        else
        {
            int delay = g_Settings.hotkeyDelayMs;
            if (delay < 50) delay = 1000;
            ScheduleDebounceTimer(delay);
        }

        g_TrayIcon.UpdateBrightnessForTarget(targetMonitorId, target);
        g_FlyoutWindow.SetBrightnessForTarget(targetMonitorId, target, false);
    }

    void OverlayWindow::TriggerTrayWheelForTarget(const std::wstring& targetMonitorId, int delta, int showOsdOverride)
    {
        g_FlyoutWindow.ApplyPendingBrightness();
        if (m_hasPendingChange && !AreSameTarget(m_pendingTargetMonitorId, targetMonitorId))
        {
            ApplyPendingBrightness();
        }
        m_pendingTargetMonitorId = targetMonitorId;
        int minB = 0, maxB = 100;
        g_MonitorManager.GetTargetBounds(targetMonitorId, minB, maxB);
        int cur = m_hasPendingChange ? m_pendingBrightness : g_MonitorManager.GetTargetControlBrightness(targetMonitorId);
        int target = (std::clamp)(cur + delta, minB, maxB);
        m_displayedBrightness = target;
        m_pendingBrightness = target;
        m_hasPendingChange = true;
        ScheduleManager::CancelGradualTransition(targetMonitorId);

        const auto& effCfg = targetMonitorId.empty()
            ? g_Settings.GetEffectiveMonitorConfig(g_MonitorManager.GetEffectiveMainMonitorId())
            : g_Settings.GetEffectiveMonitorConfig(targetMonitorId);

        bool dndSuppressed = (g_Settings.osdSuppressOnDnd && ThemeHelper::IsDoNotDisturbActive());
        bool showOsd = (showOsdOverride >= 0) ? (showOsdOverride != 0) : effCfg.trayWheelShowOsd;
        if (showOsd && !dndSuppressed)
        {
            UpdateMultiContent(targetMonitorId, target);
            PositionWindow();

            int timeout = g_Settings.overlayTimeoutMs;
            if (timeout < 200) timeout = 500;

            ULONGLONG now = GetTickCount64();
            m_hideAfterTick = now + timeout;
            ScheduleHideTimer(timeout);
        }

        // Hardware delay logic using Tray Wheel settings
        bool bypassDelay = g_MonitorManager.ShouldBypassDelayLimits(targetMonitorId);
        if (!g_Settings.trayWheelDelayEnabled || bypassDelay)
        {
            ApplyPendingBrightness();
        }
        else
        {
            int delay = g_Settings.trayWheelDelayMs;
            if (delay < 50) delay = 500;
            ScheduleDebounceTimer(delay);
        }

        g_TrayIcon.UpdateBrightnessForTarget(targetMonitorId, target);
        g_FlyoutWindow.SetBrightnessForTarget(targetMonitorId, target, false);
    }

    void OverlayWindow::TriggerBrightnessSet(int target, bool showOsd)
    {
        TriggerBrightnessSetForTarget(L"", target, showOsd);
    }

    void OverlayWindow::TriggerBrightnessSetForTarget(const std::wstring& targetMonitorId, int target, bool showOsd)
    {
        g_FlyoutWindow.ApplyPendingBrightness();
        if (m_hasPendingChange && !AreSameTarget(m_pendingTargetMonitorId, targetMonitorId))
        {
            ApplyPendingBrightness();
        }
        m_pendingTargetMonitorId = targetMonitorId;
        int minB = 0, maxB = 100;
        g_MonitorManager.GetTargetBounds(targetMonitorId, minB, maxB);
        target = (std::clamp)(target, minB, maxB);
        int cur = g_MonitorManager.GetTargetControlBrightness(targetMonitorId);
        bool changed = (cur != target);

        m_displayedBrightness = target;
        m_pendingBrightness = target;
        m_hasPendingChange = changed;
        if (changed)
        {
            ScheduleManager::CancelGradualTransition(targetMonitorId);
        }

        bool dndSuppressed = (g_Settings.osdSuppressOnDnd && ThemeHelper::IsDoNotDisturbActive());
        if (showOsd && !dndSuppressed)
        {
            UpdateMultiContent(targetMonitorId, target);
            PositionWindow();

            int timeout = g_Settings.overlayTimeoutMs;
            if (timeout < 200) timeout = 500;

            ULONGLONG now = GetTickCount64();
            m_hideAfterTick = now + timeout;
            ScheduleHideTimer(timeout);
        }

        // Only send DDC/CI hardware commands if brightness actually changes
        if (changed)
        {
            ApplyPendingBrightness();
        }
        else if (m_debounceTimer)
        {
            m_debounceTimer.Stop();
        }

        g_TrayIcon.UpdateBrightnessForTarget(targetMonitorId, target);
        g_FlyoutWindow.SetBrightnessForTarget(targetMonitorId, target, false);
    }

    void OverlayWindow::ShowBatchOsd(const std::vector<std::pair<std::wstring, int>>& targets)
    {
        if (targets.empty()) { return; }
        bool dndSuppressed = (g_Settings.osdSuppressOnDnd && ThemeHelper::IsDoNotDisturbActive());
        if (dndSuppressed) { return; }

        std::vector<BrightnessChangeEntry> combined;
        for (const auto& tgt : targets)
        {
            auto part = g_MonitorManager.GetChangedMonitorsForTarget(tgt.first, tgt.second);
            for (auto& entry : part)
            {
                bool found = false;
                for (auto& existing : combined)
                {
                    if (_wcsicmp(existing.monitorId.c_str(), entry.monitorId.c_str()) == 0)
                    {
                        existing = std::move(entry);
                        found = true;
                        break;
                    }
                }
                if (!found)
                {
                    combined.push_back(std::move(entry));
                }
            }
        }
        if (combined.empty()) { return; }

        m_displayedBrightness = combined[0].brightness;
        UpdateMultiContentEntries(combined);
        PositionWindow();

        int timeout = g_Settings.overlayTimeoutMs;
        if (timeout < 200) timeout = 500;
        m_hideAfterTick = GetTickCount64() + timeout;
        ScheduleHideTimer(timeout);
    }

    void OverlayWindow::ApplyPendingBrightness()
    {
        if (m_hasPendingChange)
        {
            m_hasPendingChange = false;
            if (m_debounceTimer)
            {
                m_debounceTimer.Stop();
            }
            g_MonitorManager.SetMonitorBrightnessTarget(m_pendingTargetMonitorId, m_pendingBrightness);
            g_FlyoutWindow.SetBrightnessForTarget(m_pendingTargetMonitorId, m_pendingBrightness, false);
            ScheduleSettingsSave();
        }
    }

    void OverlayWindow::CancelPendingChangeForTarget(const std::wstring& targetMonitorId)
    {
        if (!m_hasPendingChange) return;
        if (AreSameTarget(m_pendingTargetMonitorId, targetMonitorId))
        {
            m_hasPendingChange = false;
            if (m_debounceTimer)
            {
                m_debounceTimer.Stop();
            }
        }
    }

    void OverlayWindow::StopAnimation()
    {
        m_iconAnimating = false;
        if (m_renderingToken.value != 0)
        {
            try
            {
                winrt::Microsoft::UI::Xaml::Media::CompositionTarget::Rendering(m_renderingToken);
            }
            catch (...) {}
            m_renderingToken = {};
        }
    }

    void OverlayWindow::StartShowAnimation()
    {
        if (!m_hwnd) return;
        if (!g_Settings.osdShowAnimation)
        {
            StopAnimation();
            m_animState = AnimState::None;
            if (m_currentY != m_lastY)
            {
                m_currentY = m_lastY;
                SetWindowPos(m_hwnd, NULL, m_lastX, m_currentY, 0, 0,
                    SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_NOCOPYBITS | SWP_DEFERERASE);
            }
            return;
        }
        m_animState = AnimState::Showing;
        m_animStartY = m_currentY;
        m_animEndY = m_lastY;
        m_animDurationMs = 180.0;
        QueryPerformanceCounter(&m_animStartQpc);
        EnsureRenderingHook();
    }

    void OverlayWindow::StartHideAnimation()
    {
        if (!m_hwnd || !m_isVisible) return;
        if (!g_Settings.osdShowAnimation)
        {
            FinishHide();
            return;
        }
        if (m_animState == AnimState::Hiding) return;
        m_animState = AnimState::Hiding;
        m_animStartY = m_currentY;
        m_animEndY = m_lastY + m_slideOffset;
        m_animDurationMs = 150.0;
        QueryPerformanceCounter(&m_animStartQpc);
        EnsureRenderingHook();
    }

    void OverlayWindow::UpdateAnimation()
    {
        if (!m_hwnd || m_animState == AnimState::None)
        {
            return;
        }

        static LARGE_INTEGER s_freq = []() {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            return f;
        }();

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        double elapsedMs = (double)(now.QuadPart - m_animStartQpc.QuadPart) * 1000.0 / (double)s_freq.QuadPart;
        double t = (m_animDurationMs > 0.0) ? (elapsedMs / m_animDurationMs) : 1.0;
        if (t < 0.0) t = 0.0;
        if (t >= 1.0) t = 1.0;

        double eased = (m_animState == AnimState::Showing)
            ? (1.0 - std::pow(1.0 - t, 3.0))
            : (t * t);

        int newY = m_animStartY + static_cast<int>(std::round((m_animEndY - m_animStartY) * eased));
        if (newY != m_currentY)
        {
            m_currentY = newY;
            if (m_appWindow)
            {
                m_appWindow.Move({ m_lastX, m_currentY });
            }
            else
            {
                SetWindowPos(m_hwnd, NULL, m_lastX, m_currentY, 0, 0,
                    SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_NOCOPYBITS | SWP_DEFERERASE);
            }
        }

        if (t >= 1.0)
        {
            if (m_animState == AnimState::Hiding)
            {
                FinishHide();
            }
            else
            {
                m_animState = AnimState::None;
                ReleaseRenderingHookIfIdle();
            }
        }
    }

    UINT OverlayWindow::GetCurrentDpi(HMONITOR hMon)
    {
        if (hMon)
        {
            UINT monDpi = DpiHelper::GetDpiForMonitor(hMon);
            if (monDpi != 0) return monDpi;
        }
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

    void OverlayWindow::EnsureTimersInitialized()
    {
        auto dq = this->DispatcherQueue();
        if (!dq) return;

        if (!m_hideTimer)
        {
            m_hideTimer = dq.CreateTimer();
            m_hideTimer.IsRepeating(false);
            m_hideTimerToken = m_hideTimer.Tick([weak = get_weak()](auto&&, auto&&)
            {
                auto self = weak.get();
                if (!self) return;
                ULONGLONG now = GetTickCount64();
                if (now < self->m_hideAfterTick)
                {
                    int remaining = static_cast<int>(self->m_hideAfterTick - now);
                    if (remaining < 30) remaining = 30;
                    if (self->m_hideTimer)
                    {
                        self->m_hideTimer.Interval(std::chrono::milliseconds(remaining));
                        self->m_hideTimer.Start();
                    }
                    return;
                }
                self->HideWindow();
            });
        }
        if (!m_uncloakTimer)
        {
            m_uncloakTimer = dq.CreateTimer();
            m_uncloakTimer.IsRepeating(false);
            m_uncloakTimer.Interval(std::chrono::milliseconds(16));
            m_uncloakTimerToken = m_uncloakTimer.Tick([weak = get_weak()](auto&&, auto&&)
            {
                auto self = weak.get();
                if (!self) return;
                if (self->m_hwnd && self->m_isVisible)
                {
                    BOOL cloak = FALSE;
                    DwmSetWindowAttribute(self->m_hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
                    self->StartShowAnimation();
                }
            });
        }
        if (!m_debounceTimer)
        {
            m_debounceTimer = dq.CreateTimer();
            m_debounceTimer.IsRepeating(false);
            m_debounceTimerToken = m_debounceTimer.Tick([weak = get_weak()](auto&&, auto&&)
            {
                if (auto self = weak.get()) self->ApplyPendingBrightness();
            });
        }
        if (!m_saveTimer)
        {
            m_saveTimer = dq.CreateTimer();
            m_saveTimer.IsRepeating(false);
            m_saveTimer.Interval(std::chrono::milliseconds(500));
            m_saveTimerToken = m_saveTimer.Tick([weak = get_weak()](auto&&, auto&&)
            {
                if (auto self = weak.get()) self->FlushPendingSave();
            });
        }
    }

    void OverlayWindow::ScheduleHideTimer(int timeoutMs)
    {
        EnsureTimersInitialized();
        if (m_hideTimer)
        {
            m_hideTimer.Stop();
            m_hideTimer.Interval(std::chrono::milliseconds(timeoutMs));
            m_hideTimer.Start();
        }
    }

    void OverlayWindow::ScheduleUncloakTimer()
    {
        EnsureTimersInitialized();
        if (m_uncloakTimer)
        {
            m_uncloakTimer.Stop();
            m_uncloakTimer.Interval(std::chrono::milliseconds(16));
            m_uncloakTimer.Start();
        }
    }

    void OverlayWindow::ScheduleDebounceTimer(int delayMs)
    {
        EnsureTimersInitialized();
        if (m_debounceTimer)
        {
            m_debounceTimer.Stop();
            m_debounceTimer.Interval(std::chrono::milliseconds(delayMs));
            m_debounceTimer.Start();
        }
    }

    void OverlayWindow::ScheduleSettingsSave()
    {
        m_hasPendingSave = true;
        EnsureTimersInitialized();
        if (m_saveTimer)
        {
            m_saveTimer.Stop();
            m_saveTimer.Interval(std::chrono::milliseconds(500));
            m_saveTimer.Start();
        }
        else
        {
            FlushPendingSave();
        }
    }

    void OverlayWindow::FlushPendingSave()
    {
        if (m_saveTimer) m_saveTimer.Stop();
        if (m_hasPendingSave)
        {
            m_hasPendingSave = false;
            g_Settings.Save();
        }
    }

    void OverlayWindow::FinishHide()
    {
        StopAnimation();
        if (m_uncloakTimer) m_uncloakTimer.Stop();
        m_animState = AnimState::None;
        m_isVisible = false;
        m_hideAfterTick = 0;
        m_lastX = -999999;
        m_lastY = -999999;
        if (m_hwnd)
        {
            BOOL cloak = TRUE;
            DwmSetWindowAttribute(m_hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
        }
    }

    void OverlayWindow::HideWindow()
    {
        if (m_hideTimer) m_hideTimer.Stop();
        if (m_uncloakTimer) m_uncloakTimer.Stop();

        if (m_isVisible)
        {
            StartHideAnimation();
        }
    }

    void OverlayWindow::DestroyWindow()
    {
        StopAnimation();
        ApplyPendingBrightness();
        FlushPendingSave();
        if (m_hideTimer)
        {
            m_hideTimer.Stop();
            if (m_hideTimerToken.value != 0)
            {
                m_hideTimer.Tick(m_hideTimerToken);
                m_hideTimerToken = {};
            }
            m_hideTimer = nullptr;
        }
        if (m_uncloakTimer)
        {
            m_uncloakTimer.Stop();
            if (m_uncloakTimerToken.value != 0)
            {
                m_uncloakTimer.Tick(m_uncloakTimerToken);
                m_uncloakTimerToken = {};
            }
            m_uncloakTimer = nullptr;
        }
        if (m_debounceTimer)
        {
            m_debounceTimer.Stop();
            if (m_debounceTimerToken.value != 0)
            {
                m_debounceTimer.Tick(m_debounceTimerToken);
                m_debounceTimerToken = {};
            }
            m_debounceTimer = nullptr;
        }
        if (m_saveTimer)
        {
            m_saveTimer.Stop();
            if (m_saveTimerToken.value != 0)
            {
                m_saveTimer.Tick(m_saveTimerToken);
                m_saveTimerToken = {};
            }
            m_saveTimer = nullptr;
        }
        HWND h = m_hwnd;
        m_hwnd = NULL;
        if (m_appWindow)
        {
            try { m_appWindow.Hide(); } catch (...) {}
        }
        else if (h)
        {
            ::ShowWindow(h, SW_HIDE);
        }
        if (h)
        {
            RemoveWindowSubclass(h, SubclassProc, 2);
        }
        DetachBackdrop();
        m_appWindow = nullptr;
        m_isVisible = false;
        m_hideAfterTick = 0;
        try
        {
            this->Close();
        }
        catch (...) {}
    }

    LRESULT CALLBACK OverlayWindow::SubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
    {
        auto pThis = reinterpret_cast<OverlayWindow*>(dwRefData);
        if (!pThis) return DefSubclassProc(hWnd, uMsg, wParam, lParam);

        if (uMsg == WM_ERASEBKGND)
        {
            return 1; // Prevent GDI white background flash before DWM/DirectComposition
        }

        if (uMsg == WM_NCHITTEST)
        {
            return HTTRANSPARENT; // Click-through overlay
        }

        if (uMsg == WM_DPICHANGED)
        {
            LRESULT res = DefSubclassProc(hWnd, uMsg, wParam, lParam);
            UINT dpi = HIWORD(wParam);
            if (!pThis->m_isVisible)
            {
                auto primary = Microsoft::UI::Windowing::DisplayArea::Primary();
                UINT primaryDpi = DpiHelper::GetDpiForDisplayArea(primary);
                if (primaryDpi != 0) dpi = primaryDpi;
                if (dpi == 0) dpi = 96;
                int width = DpiHelper::Scale(pThis->m_osdWidthDip, dpi);
                int height = DpiHelper::Scale(pThis->m_osdHeightDip, dpi);
                pThis->m_lastW = width;
                pThis->m_lastH = height;
                pThis->m_lastX = -999999;
                pThis->m_lastY = -999999;
                pThis->m_slideOffset = DpiHelper::Scale(42, dpi);
                SetWindowPos(hWnd, NULL, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                pThis->RootGrid().UpdateLayout();
            }
            else
            {
                if (dpi == 0) dpi = GetDpiForWindow(hWnd);
                if (dpi == 0) dpi = 96;
                pThis->m_slideOffset = DpiHelper::Scale(42, dpi);
                int oldEndY = pThis->m_animEndY;
                int oldY = pThis->m_lastY;
                pThis->PositionWindow();
                if (pThis->m_animState == AnimState::Showing)
                {
                    pThis->m_animEndY = pThis->m_lastY;
                    pThis->m_currentY += (pThis->m_lastY - oldY);
                }
                else if (pThis->m_animState == AnimState::Hiding)
                {
                    pThis->m_animEndY = pThis->m_lastY + pThis->m_slideOffset;
                    pThis->m_currentY += (pThis->m_animEndY - oldEndY);
                }
            }
            return res;
        }

        if (uMsg == WM_NCDESTROY)
        {
            RemoveWindowSubclass(hWnd, SubclassProc, uIdSubclass);
        }

        return DefSubclassProc(hWnd, uMsg, wParam, lParam);
    }
}
