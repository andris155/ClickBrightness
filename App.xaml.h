#pragma once

#include "App.xaml.g.h"

namespace winrt::ClickBrightness::implementation
{
    struct App : AppT<App>
    {
        App();

        void OnLaunched(Microsoft::UI::Xaml::LaunchActivatedEventArgs const&);
    };
}

void InitSettingsWindow(bool show);
void ShowSettingsWindow();
void ShowSettingsAboutPage();
void CloseSettingsWindow();
void OnSettingsThemeChanged();
void OnSettingsDisplayChanged();
void SyncPowerStatePollTimer();
void ExitApp();
