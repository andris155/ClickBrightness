#pragma once

#define IDI_APP_ICON                    101
#define IDI_SUN_DEFAULT                 102
#define IDI_SUN_DARK                    103
#define IDI_SUN_BLACK                   104
#define IDI_SUN_WHITE                   105
#define IDI_SUN_RED                     106
#define IDI_SUN_ORANGE                  107
#define IDI_SUN_GREEN                   109
#define IDI_SUN_TEAL                    110
#define IDI_SUN_BLUE                    111
#define IDI_SUN_PURPLE                  112
#define IDI_SUN_PINK                    113
#define IDI_SUN_GRAY                    114

// Tray context menu items
#define IDM_TRAY_OPTIONS                1001
#define IDM_TRAY_EXIT                   1003

// Hotkey IDs
#define ID_HOTKEY_UP                    2001
#define ID_HOTKEY_DOWN                  2002

// IPC Event Names
#define EVENT_NAME_SHOW_SETTINGS        L"ClickBrightness_Event_ShowSettings"
#define EVENT_NAME_EXIT                 L"ClickBrightness_Event_Exit"
#define EVENT_NAME_BRIGHTNESS_UP        L"ClickBrightness_Event_Up"
#define EVENT_NAME_BRIGHTNESS_DOWN      L"ClickBrightness_Event_Down"

// Custom Windows Messages
#define WM_APP_TRAYMSG                  (WM_APP + 1)
#define WM_APP_BRIGHTNESS_UPDATED       (WM_APP + 2)
#define WM_APP_TRAY_WHEEL               (WM_APP + 3)
#define WM_APP_POWER_STATE_UPDATED      (WM_APP + 4)
#define WM_APP_EFFECTIVE_POWER_MODE     (WM_APP + 5)
#define WM_APP_SIM_MESSAGE              (WM_APP + 6)
#define WM_APP_IPC_BRIGHTNESS_UP        (WM_APP + 7)
#define WM_APP_IPC_BRIGHTNESS_DOWN      (WM_APP + 8)
#define WM_APP_TRAY_REFRESH_RECTS       (WM_APP + 9)
