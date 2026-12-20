#pragma once

#include <windows.h>
#include <shellscalingapi.h>
#include <cmath>
#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.h>

#pragma comment(lib, "shcore.lib")

class DpiHelper {
public:
    static UINT GetDpiForXamlRoot(winrt::Microsoft::UI::Xaml::XamlRoot const& xamlRoot) {
        if (xamlRoot) {
            double scale = xamlRoot.RasterizationScale();
            if (scale > 0.0) {
                return static_cast<UINT>(std::lround(scale * 96.0));
            }
        }
        return 0;
    }

    static UINT GetDpiForDisplayArea(winrt::Microsoft::UI::Windowing::DisplayArea const& displayArea) {
        if (displayArea) {
            HMONITOR hMon = winrt::Microsoft::UI::GetMonitorFromDisplayId(displayArea.DisplayId());
            return GetDpiForMonitor(hMon);
        }
        return 0;
    }

    static UINT GetDpiForMonitor(HMONITOR hMon) {
        if (hMon) {
            UINT dpiX = 0, dpiY = 0;
            if (SUCCEEDED(::GetDpiForMonitor(hMon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiY > 0) {
                return dpiY;
            }
        }
        return 0;
    }

    static int Scale(int value, UINT dpi) {
        if (dpi == 0) dpi = 96;
        return MulDiv(value, dpi, 96);
    }
};
