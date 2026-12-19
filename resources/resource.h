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
#define IDM_TRAY_ABOUT                  1002
#define IDM_TRAY_EXIT                   1003

// Hotkey IDs
#define ID_HOTKEY_UP                    2001
#define ID_HOTKEY_DOWN                  2002
#define ID_HOTKEY_PRESET1               2003
#define ID_HOTKEY_PRESET2               2004
#define ID_HOTKEY_PRESET_TOGGLE         2005

// IPC Event Names
#define EVENT_NAME_SHOW_SETTINGS        L"ClickBrightness_Event_ShowSettings"
#define EVENT_NAME_EXIT                 L"ClickBrightness_Event_Exit"
#define EVENT_NAME_BRIGHTNESS_UP        L"ClickBrightness_Event_Up"
#define EVENT_NAME_BRIGHTNESS_DOWN      L"ClickBrightness_Event_Down"

// Timers
#define IDT_HOTKEY_DEBOUNCE             3001
#define IDT_OVERLAY_HIDE                3002
#define IDT_MONITOR_RETRY               3003
#define IDT_GPU_RESET_COOLDOWN          3004
#define IDT_OVERLAY_UNCLOAK             3005
#define IDT_PRESET_TOGGLE_RELEASE       3006
#define IDT_OVERLAY_ANIM                3007
#define IDT_POWER_STATE_POLL            3008
#define IDT_SCHEDULE_TICK               3009
#define IDT_SCHEDULE_EXACT              3010
#define IDT_WAKE_RESYNC                 3011
#define IDT_POWER_STATUS_RESYNC         3012
#define IDT_POWER_RULE_DELAY            3013

// Custom Windows Messages
#define WM_APP_TRAYMSG                  (WM_APP + 1)
#define WM_APP_BRIGHTNESS_UPDATED       (WM_APP + 2)
#define WM_APP_TRAY_WHEEL               (WM_APP + 3)
#define WM_APP_POWER_STATE_UPDATED      (WM_APP + 4)
#define WM_APP_EFFECTIVE_POWER_MODE     (WM_APP + 5)
#define WM_APP_SIM_MESSAGE              (WM_APP + 6)
