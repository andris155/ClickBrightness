#pragma once

#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Composition.SystemBackdrops.h>

class AlwaysActiveAcrylicBackdrop
{
public:
    ~AlwaysActiveAcrylicBackdrop() { Detach(); }
    bool IsAttached() const noexcept { return static_cast<bool>(m_controller); }

    template <typename TWindow>
    bool Attach(TWindow* window, bool isDark)
    {
        if (!window) return false;
        if (m_controller)
        {
            SetTheme(isDark);
            return true;
        }

        using namespace winrt::Microsoft::UI::Composition::SystemBackdrops;
        if (!DesktopAcrylicController::IsSupported())
        {
            return false;
        }

        try
        {
            m_controller = DesktopAcrylicController();
            if (!m_config)
            {
                m_config = SystemBackdropConfiguration();
            }

            // Force IsInputActive(true) permanently so unfocused transient windows never revert to opaque
            m_config.IsInputActive(true);
            m_config.Theme(isDark ? SystemBackdropTheme::Dark : SystemBackdropTheme::Light);

            auto target = window->template try_as<winrt::Microsoft::UI::Composition::ICompositionSupportsSystemBackdrop>();
            if (target)
            {
                m_controller.AddSystemBackdropTarget(target);
                m_controller.SetSystemBackdropConfiguration(m_config);
                return true;
            }
            Detach();
        }
        catch (...)
        {
            Detach();
        }
        return false;
    }

    void SetTheme(bool isDark)
    {
        if (m_config)
        {
            try
            {
                using winrt::Microsoft::UI::Composition::SystemBackdrops::SystemBackdropTheme;
                m_config.IsInputActive(true);
                m_config.Theme(isDark ? SystemBackdropTheme::Dark : SystemBackdropTheme::Light);
            }
            catch (...)
            {
            }
        }
    }

    void Detach()
    {
        if (m_controller)
        {
            try
            {
                m_controller.RemoveAllSystemBackdropTargets();
                m_controller.Close();
            }
            catch (...)
            {
            }
            m_controller = nullptr;
        }
        m_config = nullptr;
    }

private:
    winrt::Microsoft::UI::Composition::SystemBackdrops::DesktopAcrylicController m_controller{ nullptr };
    winrt::Microsoft::UI::Composition::SystemBackdrops::SystemBackdropConfiguration m_config{ nullptr };
};
