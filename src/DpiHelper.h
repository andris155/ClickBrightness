#pragma once

#include <windows.h>
#include <shellscalingapi.h>

#pragma comment(lib, "shcore.lib")

class DpiHelper {
public:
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
        return MulDiv(value, dpi, 96);
    }
};
