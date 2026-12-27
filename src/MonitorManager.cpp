#include "MonitorManager.h"
#include "LocalizationManager.h"
#include "Settings.h"
#include "ScheduleManager.h"
#include "ThemeHelper.h"
#include "resource.h"
#include <lowlevelmonitorconfigurationapi.h>
#include <map>
#include <set>
#include <wbemidl.h>
#include <wrl/client.h>
#include <powrprof.h>
#include <filesystem>
#include <winrt/Windows.Devices.Display.h>

#pragma comment(lib, "dxva2.lib")
#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "powrprof.lib")

MonitorManager g_MonitorManager;

struct DisplayConfigTargetInfo {
    std::wstring deviceInstanceId;
    std::wstring deviceName;
    std::wstring friendlyName;
    std::wstring modelId;
    std::wstring connectionName;
    bool isInternal = false;
    bool isVirtualOrMiracast = false;
    bool isHdr = false;
    LUID adapterId = {};
    UINT32 targetId = 0;
};

struct CbDisplayConfigGetAdvancedColorInfo {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;
    UINT32 colorEncoding;
    UINT32 bitsPerColorChannel;
};

struct CbDisplayConfigGetAdvancedColorInfo2 {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;
    UINT32 colorEncoding;
    UINT32 bitsPerColorChannel;
    UINT32 activeColorMode;
};

struct CbDisplayConfigSdrWhiteLevel {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 SDRWhiteLevel;
};

struct CbDisplayConfigSetSdrWhiteLevel {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 SDRWhiteLevel;
    BYTE flag;
};

static constexpr DISPLAYCONFIG_DEVICE_INFO_TYPE kCbInfoGetAdvancedColorInfo = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(9);
static constexpr DISPLAYCONFIG_DEVICE_INFO_TYPE kCbInfoGetSdrWhiteLevel = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(11);
static constexpr DISPLAYCONFIG_DEVICE_INFO_TYPE kCbInfoGetAdvancedColorInfo2 = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(15);
static constexpr DISPLAYCONFIG_DEVICE_INFO_TYPE kCbInfoSetSdrWhiteLevel = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(0xFFFFFFEE);
static constexpr UINT32 kCbColorModeHdr = 2;
static constexpr float kHdrMinWhiteLevelNits = 80.0f;
static constexpr float kHdrMaxWhiteLevelNits = 480.0f;

static bool IsDisplayConfigTargetHdr(LUID adapterId, UINT32 targetId) {
    CbDisplayConfigGetAdvancedColorInfo2 info2 = {};
    info2.header.type = kCbInfoGetAdvancedColorInfo2;
    info2.header.size = sizeof(info2);
    info2.header.adapterId = adapterId;
    info2.header.id = targetId;
    if (DisplayConfigGetDeviceInfo(&info2.header) == ERROR_SUCCESS) {
        return info2.activeColorMode == kCbColorModeHdr;
    }

    CbDisplayConfigGetAdvancedColorInfo info = {};
    info.header.type = kCbInfoGetAdvancedColorInfo;
    info.header.size = sizeof(info);
    info.header.adapterId = adapterId;
    info.header.id = targetId;
    if (DisplayConfigGetDeviceInfo(&info.header) == ERROR_SUCCESS) {
        bool advancedColorEnabled = (info.value & 0x2) != 0;
        bool wideColorEnforced = (info.value & 0x4) != 0;
        return advancedColorEnabled && !wideColorEnforced;
    }
    return false;
}

static bool GetHdrSdrWhiteLevelPercent(LUID adapterId, UINT32 targetId, DWORD& outPercent) {
    CbDisplayConfigSdrWhiteLevel whiteLevel = {};
    whiteLevel.header.type = kCbInfoGetSdrWhiteLevel;
    whiteLevel.header.size = sizeof(whiteLevel);
    whiteLevel.header.adapterId = adapterId;
    whiteLevel.header.id = targetId;
    if (DisplayConfigGetDeviceInfo(&whiteLevel.header) != ERROR_SUCCESS) {
        return false;
    }
    float nits = static_cast<float>(whiteLevel.SDRWhiteLevel) / 1000.0f * 80.0f;
    float pct = (nits - kHdrMinWhiteLevelNits) / (kHdrMaxWhiteLevelNits - kHdrMinWhiteLevelNits) * 100.0f;
    outPercent = static_cast<DWORD>((std::clamp)(std::lround(pct), 0L, 100L));
    return true;
}

static bool SetHdrSdrWhiteLevelPercent(LUID adapterId, UINT32 targetId, DWORD percent) {
    float clampedPct = static_cast<float>((std::clamp)(percent, 0UL, 100UL));
    float nits = (clampedPct / 100.0f) * (kHdrMaxWhiteLevelNits - kHdrMinWhiteLevelNits) + kHdrMinWhiteLevelNits;
    CbDisplayConfigSetSdrWhiteLevel whiteLevel = {};
    whiteLevel.header.type = kCbInfoSetSdrWhiteLevel;
    whiteLevel.header.size = sizeof(whiteLevel);
    whiteLevel.header.adapterId = adapterId;
    whiteLevel.header.id = targetId;
    whiteLevel.SDRWhiteLevel = static_cast<UINT32>(std::lround(nits / 80.0f * 1000.0f));
    whiteLevel.flag = 1;
    return DisplayConfigSetDeviceInfo(&whiteLevel.header) == ERROR_SUCCESS;
}

static std::wstring QueryDisplayMonitorFriendlyName(const std::wstring& monitorDevicePath) {
    if (monitorDevicePath.empty()) return L"";
    APTTYPE aptType = APTTYPE_CURRENT;
    APTTYPEQUALIFIER aptQualifier = APTTYPEQUALIFIER_NONE;
    if (SUCCEEDED(CoGetApartmentType(&aptType, &aptQualifier)) &&
        (aptType == APTTYPE_STA || aptType == APTTYPE_MAINSTA)) {
        // Calling .get() on an async WinRT op from an STA/UI thread can throw or deadlock.
        return L"";
    }
    try {
        auto dispMon = winrt::Windows::Devices::Display::DisplayMonitor::FromInterfaceIdAsync(monitorDevicePath).get();
        if (dispMon) {
            winrt::hstring name = dispMon.DisplayName();
            if (!name.empty()) {
                return std::wstring(name.c_str());
            }
        }
    } catch (...) {
    }
    return L"";
}

struct ActiveDisplayDeviceInfo {
    std::wstring adapterName;
    std::wstring deviceName;
    std::wstring deviceInstanceId;
    std::wstring modelId;
};

struct DisplayConfigSummary {
    std::map<std::wstring, std::vector<std::wstring>> friendlyNames;
    std::map<std::wstring, std::vector<std::wstring>> modelIds;
    std::map<std::wstring, std::vector<std::wstring>> connectionNames;
    std::vector<DisplayConfigTargetInfo> targets;
    std::wstring internalFriendlyName;
    std::wstring internalDeviceName;
};

static std::wstring ExtractDeviceInstanceIdFromPath(const wchar_t* devicePath) {
    if (!devicePath || !*devicePath) return L"";
    std::wstring path = devicePath;
    if (path.rfind(L"\\\\?\\", 0) == 0) {
        path = path.substr(4);
    }
    size_t lastHash = path.rfind(L'#');
    if (lastHash != std::wstring::npos && lastHash + 1 < path.size() && path[lastHash + 1] == L'{') {
        path = path.substr(0, lastHash);
    }
    for (wchar_t& c : path) {
        if (c == L'#') c = L'\\';
    }
    return path;
}

static std::wstring ExtractModelIdFromDevicePath(const std::wstring& path) {
    // format: \\?\DISPLAY#AUS24CC#5&7650b30&1&UID4354#{guid}
    size_t firstHash = path.find(L'#');
    if (firstHash != std::wstring::npos) {
        size_t secondHash = path.find(L'#', firstHash + 1);
        if (secondHash != std::wstring::npos && secondHash > firstHash + 1) {
            std::wstring model = path.substr(firstHash + 1, secondHash - firstHash - 1);
            if (!model.empty()) {
                return model;
            }
        }
    }
    return L"";
}

static std::vector<ActiveDisplayDeviceInfo> EnumActiveDisplayDevicesOrdered() {
    std::vector<ActiveDisplayDeviceInfo> result;
    DISPLAY_DEVICEW adapterDev = { sizeof(adapterDev) };
    for (DWORD adapterIdx = 0; EnumDisplayDevicesW(NULL, adapterIdx, &adapterDev, 0); ++adapterIdx) {
        DISPLAY_DEVICEW displayDev = { sizeof(displayDev) };
        for (DWORD displayIdx = 0;
             EnumDisplayDevicesW(adapterDev.DeviceName, displayIdx, &displayDev, EDD_GET_DEVICE_INTERFACE_NAME);
             ++displayIdx) {
            if (!(displayDev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ||
                (displayDev.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER)) {
                continue;
            }
            std::wstring devId = displayDev.DeviceID;
            ActiveDisplayDeviceInfo info;
            info.adapterName = adapterDev.DeviceName;
            info.deviceName = displayDev.DeviceName;
            info.deviceInstanceId = ExtractDeviceInstanceIdFromPath(displayDev.DeviceID);
            info.modelId = ExtractModelIdFromDevicePath(devId);
            result.push_back(std::move(info));
        }
    }
    return result;
}

static std::wstring GetOutputTechnologyLabel(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech) {
    switch (tech) {
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HD15:                 return L"VGA";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DVI:                  return L"DVI";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI:                 return L"HDMI";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL: return L"DisplayPort";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED:
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL:
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS:
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED:         return L"Internal";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_USB_TUNNEL: return L"USB-C";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EXTERNAL:         return L"UDI";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_MIRACAST:             return L"Miracast";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED:
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_VIRTUAL:     return L"Virtual";
    default:                                                   return L"";
    }
}

static std::wstring ExtractMonitorModelId(const DISPLAYCONFIG_TARGET_DEVICE_NAME& targetName) {
    // monitorDevicePath format: \\?\DISPLAY#AUS24CC#5&7650b30&1&UID4354#{guid}
    std::wstring path = targetName.monitorDevicePath;
    size_t firstHash = path.find(L'#');
    if (firstHash != std::wstring::npos) {
        size_t secondHash = path.find(L'#', firstHash + 1);
        if (secondHash != std::wstring::npos && secondHash > firstHash + 1) {
            std::wstring model = path.substr(firstHash + 1, secondHash - firstHash - 1);
            if (!model.empty()) {
                return model;
            }
        }
    }
    if (targetName.edidManufactureId != 0 || targetName.edidProductCodeId != 0) {
        wchar_t buf[32];
        swprintf_s(buf, L"EDID_%04X_%04X", targetName.edidManufactureId, targetName.edidProductCodeId);
        return buf;
    }
    return L"";
}

static bool IsInternalOutputTechnology(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech) {
    return tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL ||
           tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED ||
           tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED ||
           tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS;
}

static bool IsVirtualOrMiracastOutputTechnology(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech) {
    return tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_MIRACAST ||
           tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED ||
           tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_VIRTUAL;
}

static std::wstring ExtractMonitorInstanceSegment(const std::wstring& deviceInstanceId) {
    // format: DISPLAY\AUS24CC\5&7650b30&1&UID4354
    if (deviceInstanceId.empty()) return L"";
    size_t firstSlash = deviceInstanceId.find(L'\\');
    if (firstSlash == std::wstring::npos) return L"";
    size_t secondSlash = deviceInstanceId.find(L'\\', firstSlash + 1);
    if (secondSlash == std::wstring::npos || secondSlash + 1 >= deviceInstanceId.size()) return L"";
    std::wstring inst = deviceInstanceId.substr(secondSlash + 1);
    for (wchar_t& c : inst) {
        if (c == L'\\' || c == L'/' || c == L';' || c == L'#' || c == L'[' || c == L']' || iswspace(c)) {
            c = L'_';
        }
    }
    return inst;
}

static DisplayConfigSummary QueryDisplayConfigInfo() {
    DisplayConfigSummary summary;

    UINT32 pathCount = 0;
    UINT32 modeCount = 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    bool queried = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || pathCount == 0) {
            return summary;
        }
        paths.resize(pathCount);
        modes.resize(modeCount);
        LONG res = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (res == ERROR_SUCCESS) {
            queried = true;
            break;
        }
        if (res != ERROR_INSUFFICIENT_BUFFER) {
            return summary;
        }
    }
    if (!queried) {
        return summary;
    }

    bool qdcComplete = true;
    for (size_t i = 0; i < pathCount; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName = {};
        sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sourceName.header.size = sizeof(sourceName);
        sourceName.header.adapterId = paths[i].sourceInfo.adapterId;
        sourceName.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS || !sourceName.viewGdiDeviceName[0]) {
            // Partial target list can shift per-display indexes and bind a handle to the wrong monitor
            qdcComplete = false;
            continue;
        }
        DISPLAYCONFIG_TARGET_DEVICE_NAME targetName = {};
        targetName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        targetName.header.size = sizeof(targetName);
        targetName.header.adapterId = paths[i].targetInfo.adapterId;
        targetName.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&targetName.header) != ERROR_SUCCESS || !targetName.monitorDevicePath[0]) {
            qdcComplete = false;
            continue;
        }
        std::wstring friendly = targetName.monitorFriendlyDeviceName;
        if (friendly.empty()) {
            friendly = QueryDisplayMonitorFriendlyName(targetName.monitorDevicePath);
        }
        std::wstring modelId = ExtractMonitorModelId(targetName);
        std::wstring connName = GetOutputTechnologyLabel(paths[i].targetInfo.outputTechnology);
        summary.friendlyNames[sourceName.viewGdiDeviceName].push_back(friendly);
        summary.modelIds[sourceName.viewGdiDeviceName].push_back(modelId);
        summary.connectionNames[sourceName.viewGdiDeviceName].push_back(connName);
        std::wstring devInstId = ExtractDeviceInstanceIdFromPath(targetName.monitorDevicePath);
        bool isInternal = IsInternalOutputTechnology(paths[i].targetInfo.outputTechnology);
        bool isVirtualOrMiracast = IsVirtualOrMiracastOutputTechnology(paths[i].targetInfo.outputTechnology);
        bool isHdr = IsDisplayConfigTargetHdr(paths[i].targetInfo.adapterId, paths[i].targetInfo.id);
        if (!devInstId.empty()) {
            summary.targets.push_back({ devInstId, sourceName.viewGdiDeviceName, friendly, modelId, connName, isInternal, isVirtualOrMiracast, isHdr, paths[i].targetInfo.adapterId, paths[i].targetInfo.id });
        }
        if (isInternal && summary.internalDeviceName.empty()) {
            summary.internalDeviceName = sourceName.viewGdiDeviceName;
            summary.internalFriendlyName = !friendly.empty() ? friendly : L"Internal Display";
        }
    }
    if (!qdcComplete) {
        summary.friendlyNames.clear();
        summary.modelIds.clear();
        summary.connectionNames.clear();
        summary.targets.clear();
    }
    return summary;
}

struct ScopedBstr {
    BSTR bstr = nullptr;
    ScopedBstr(const wchar_t* s) : bstr(s ? SysAllocString(s) : nullptr) {}
    ~ScopedBstr() { if (bstr) SysFreeString(bstr); }
    operator BSTR() const { return bstr; }
};

struct ScopedComInit {
    bool shouldUninit = false;
    ScopedComInit() {
        HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            shouldUninit = true;
        }
    }
    ~ScopedComInit() {
        if (shouldUninit) {
            CoUninitialize();
        }
    }
};

static bool ConnectWmiServices(Microsoft::WRL::ComPtr<IWbemServices>& pSvc) {
    if (pSvc) return true;

    Microsoft::WRL::ComPtr<IWbemLocator> pLoc;
    HRESULT hr = CoCreateInstance(CLSID_WbemLocator, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pLoc));
    if (FAILED(hr) || !pLoc) return false;

    ScopedBstr ns(L"ROOT\\WMI");
    hr = pLoc->ConnectServer(ns, NULL, NULL, NULL, 0, NULL, NULL, &pSvc);
    if (FAILED(hr) || !pSvc) {
        pSvc.Reset();
        return false;
    }

    hr = CoSetProxyBlanket(
        pSvc.Get(),
        RPC_C_AUTHN_WINNT,
        RPC_C_AUTHZ_NONE,
        NULL,
        RPC_C_AUTHN_LEVEL_CALL,
        RPC_C_IMP_LEVEL_IMPERSONATE,
        NULL,
        EOAC_NONE
    );
    if (FAILED(hr)) {
        pSvc.Reset();
        return false;
    }
    return true;
}

static std::wstring EscapeWmiPathString(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 8);
    for (wchar_t c : s) {
        if (c == L'\\' || c == L'"') {
            out.push_back(L'\\');
        }
        out.push_back(c);
    }
    return out;
}

static bool ReadWmiBrightnessVariant(IWbemClassObject* pObj, const wchar_t* propName, DWORD& outVal) {
    VARIANT vtProp;
    VariantInit(&vtProp);
    HRESULT hr = pObj->Get(propName, 0, &vtProp, 0, 0);
    bool ok = false;
    if (SUCCEEDED(hr)) {
        if (vtProp.vt == VT_UI1) { outVal = vtProp.bVal; ok = true; }
        else if (vtProp.vt == VT_I4) { outVal = static_cast<DWORD>(vtProp.lVal); ok = true; }
        else if (vtProp.vt == VT_UI4) { outVal = vtProp.ulVal; ok = true; }
        else if (vtProp.vt == VT_I2) { outVal = static_cast<DWORD>(vtProp.iVal); ok = true; }
        else if (vtProp.vt == VT_UI2) { outVal = vtProp.uiVal; ok = true; }
    }
    VariantClear(&vtProp);
    return ok;
}

static std::vector<BYTE> ReadWmiBrightnessLevels(IWbemClassObject* pObj) {
    std::vector<BYTE> levels;
    VARIANT vtLevels;
    VariantInit(&vtLevels);
    if (SUCCEEDED(pObj->Get(L"Level", 0, &vtLevels, 0, 0)) && (vtLevels.vt == (VT_ARRAY | VT_UI1)) && vtLevels.parray) {
        SAFEARRAY* psa = vtLevels.parray;
        LONG lBound = 0, uBound = -1;
        if (SUCCEEDED(SafeArrayGetLBound(psa, 1, &lBound)) && SUCCEEDED(SafeArrayGetUBound(psa, 1, &uBound)) && uBound >= lBound) {
            BYTE* pData = nullptr;
            if (SUCCEEDED(SafeArrayAccessData(psa, reinterpret_cast<void**>(&pData))) && pData) {
                LONG count = uBound - lBound + 1;
                levels.assign(pData, pData + count);
                SafeArrayUnaccessData(psa);
            }
        }
    }
    VariantClear(&vtLevels);
    return levels;
}

static DWORD SnapToWmiLevels(DWORD targetVal, const std::vector<BYTE>& levels) {
    if (levels.empty()) return (std::min)(targetVal, 100UL);
    BYTE best = levels[0];
    int bestDiff = std::abs(static_cast<int>(best) - static_cast<int>(targetVal));
    for (BYTE lvl : levels) {
        int diff = std::abs(static_cast<int>(lvl) - static_cast<int>(targetVal));
        if (diff < bestDiff) {
            bestDiff = diff;
            best = lvl;
        }
    }
    return best;
}

static bool IsDevicePrimary(const std::wstring& deviceName) {
    if (deviceName.empty()) return false;
    DISPLAY_DEVICEW dd = { sizeof(dd) };
    for (DWORD idx = 0; EnumDisplayDevicesW(NULL, idx, &dd, 0); ++idx) {
        if (_wcsicmp(dd.DeviceName, deviceName.c_str()) == 0) {
            return (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
        }
    }
    return false;
}

static bool IsWmiInstanceMatchingDeviceId(const std::wstring& instName, const std::wstring& deviceInstanceId) {
    if (deviceInstanceId.empty() || instName.size() < deviceInstanceId.size()) {
        return false;
    }
    if (_wcsnicmp(instName.c_str(), deviceInstanceId.c_str(), deviceInstanceId.size()) != 0) {
        return false;
    }
    return instName.size() == deviceInstanceId.size() || instName[deviceInstanceId.size()] == L'_';
}

static void EnumInternalMonitorsWmi(
    std::vector<PhysicalMonitorInfo>& monitors,
    const DisplayConfigSummary& dispCfg,
    const std::vector<ActiveDisplayDeviceInfo>& activeDevices) {
    ScopedComInit com;
    Microsoft::WRL::ComPtr<IWbemServices> pSvc;
    if (!ConnectWmiServices(pSvc)) return;

    ScopedBstr wql(L"WQL");
    ScopedBstr query(L"SELECT InstanceName, CurrentBrightness, Level FROM WmiMonitorBrightness");
    Microsoft::WRL::ComPtr<IEnumWbemClassObject> pEnum;
    HRESULT hr = pSvc->ExecQuery(wql, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, NULL, &pEnum);
    if (FAILED(hr) || !pEnum) return;

    bool fallbackIsPrimary = !dispCfg.internalDeviceName.empty()
        ? IsDevicePrimary(dispCfg.internalDeviceName)
        : monitors.empty();

    static constexpr LONG kWmiNextTimeoutMs = 2000;
    int internalIndex = 0;
    Microsoft::WRL::ComPtr<IWbemClassObject> pObj;
    ULONG uReturn = 0;
    while (pEnum->Next(kWmiNextTimeoutMs, 1, &pObj, &uReturn) == WBEM_S_NO_ERROR && uReturn > 0) {
        // Do not gate on WmiMonitorBrightness.Active — drivers report it unreliably after resume/lid events.
        // Stale instances are filtered against QueryDisplayConfig active targets below.
        {
            VARIANT vtInst;
            VariantInit(&vtInst);
            std::wstring instName;
            if (SUCCEEDED(pObj->Get(L"InstanceName", 0, &vtInst, 0, 0)) && vtInst.vt == VT_BSTR && vtInst.bstrVal) {
                instName = vtInst.bstrVal;
            }
            VariantClear(&vtInst);

            DWORD curB = 50;
            if (!instName.empty() && ReadWmiBrightnessVariant(pObj.Get(), L"CurrentBrightness", curB)) {
                if (curB > 100) curB = 100;
                std::wstring matchedDevName = dispCfg.internalDeviceName;
                std::wstring matchedFriendly = !dispCfg.internalFriendlyName.empty() ? dispCfg.internalFriendlyName : L"Internal Display";
                bool matchedPrimary = fallbackIsPrimary;

                bool matchedTarget = false;
                bool matchedIsHdr = false;
                LUID matchedAdapterId = {};
                UINT32 matchedTargetId = 0;
                for (const auto& t : dispCfg.targets) {
                    if (IsWmiInstanceMatchingDeviceId(instName, t.deviceInstanceId)) {
                        matchedDevName = t.deviceName;
                        if (!t.friendlyName.empty()) matchedFriendly = t.friendlyName;
                        matchedPrimary = IsDevicePrimary(t.deviceName);
                        matchedIsHdr = t.isHdr;
                        matchedAdapterId = t.adapterId;
                        matchedTargetId = t.targetId;
                        matchedTarget = true;
                        break;
                    }
                }
                if (!dispCfg.targets.empty() && !matchedTarget) {
                    pObj.Reset();
                    continue; // Skip stale/disconnected WMI instance not in active QueryDisplayConfig paths
                }
                // Fallback when QueryDisplayConfig was incomplete/empty: resolve GDI device name via
                // EnumDisplayDevicesW so excludedWmiDevices still blocks duplicate DDC/CI probing.
                if (!matchedTarget) {
                    for (const auto& dev : activeDevices) {
                        if (IsWmiInstanceMatchingDeviceId(instName, dev.deviceInstanceId)) {
                            matchedDevName = !dev.adapterName.empty() ? dev.adapterName : dev.deviceName;
                            matchedPrimary = IsDevicePrimary(matchedDevName);
                            break;
                        }
                    }
                }

                std::vector<BYTE> levels = ReadWmiBrightnessLevels(pObj.Get());
                if (levels.empty()) {
                    pObj.Reset();
                    continue; // Skip WMI instances with no reported brightness levels (matches Monitorian)
                }

                PhysicalMonitorInfo info;
                info.hPhysical = NULL;
                info.hasPhysicalHandle = false;
                info.isInternal = true;
                info.wmiInstanceName = instName;
                info.wmiBrightnessLevels = std::move(levels);
                info.description = L"Internal Display (WMI)";
                info.friendlyName = matchedFriendly;
                info.deviceName = matchedDevName;
                info.id = L"INTERNAL#" + std::to_wstring(internalIndex++);
                info.minBrightness = 0;
                info.maxBrightness = 100;
                info.currentBrightness = curB;
                info.isPrimary = matchedPrimary;
                if (matchedIsHdr) {
                    info.displayIsHdr = true;
                    DWORD hdrPct = 0;
                    if (GetHdrSdrWhiteLevelPercent(matchedAdapterId, matchedTargetId, hdrPct)) {
                        info.isHdr = true;
                        info.hdrAdapterId = matchedAdapterId;
                        info.hdrTargetId = matchedTargetId;
                        info.currentBrightness = hdrPct;
                        info.description = L"Internal Display (HDR)";
                    }
                }
                monitors.push_back(info);
            }
        }
        pObj.Reset();
    }
}

static bool GetInternalBrightnessWmi(const std::wstring& instanceName, DWORD& outBrightness) {
    ScopedComInit com;
    Microsoft::WRL::ComPtr<IWbemServices> pSvc;
    if (!ConnectWmiServices(pSvc)) return false;

    ScopedBstr wql(L"WQL");
    ScopedBstr query(L"SELECT InstanceName, CurrentBrightness, Active FROM WmiMonitorBrightness");
    Microsoft::WRL::ComPtr<IEnumWbemClassObject> pEnum;
    if (FAILED(pSvc->ExecQuery(wql, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, NULL, &pEnum)) || !pEnum) {
        return false;
    }

    static constexpr LONG kWmiNextTimeoutMs = 2000;
    Microsoft::WRL::ComPtr<IWbemClassObject> pObj;
    ULONG uReturn = 0;
    while (pEnum->Next(kWmiNextTimeoutMs, 1, &pObj, &uReturn) == WBEM_S_NO_ERROR && uReturn > 0) {
        VARIANT vtInst;
        VariantInit(&vtInst);
        bool match = false;
        if (SUCCEEDED(pObj->Get(L"InstanceName", 0, &vtInst, 0, 0)) && vtInst.vt == VT_BSTR && vtInst.bstrVal) {
            match = (instanceName.empty() || _wcsicmp(vtInst.bstrVal, instanceName.c_str()) == 0);
        }
        VariantClear(&vtInst);

        if (match && ReadWmiBrightnessVariant(pObj.Get(), L"CurrentBrightness", outBrightness)) {
            if (outBrightness > 100) outBrightness = 100;
            return true;
        }
        pObj.Reset();
    }
    return false;
}

static bool SetInternalBrightnessWmi(IWbemServices* pSvc, const std::wstring& instanceName, DWORD brightness) {
    if (!pSvc || instanceName.empty()) return false;
    if (brightness > 100) brightness = 100;

    ScopedBstr className(L"WmiMonitorBrightnessMethods");
    ScopedBstr methodName(L"WmiSetBrightness");

    Microsoft::WRL::ComPtr<IWbemClassObject> pClass;
    if (FAILED(pSvc->GetObject(className, 0, NULL, &pClass, NULL)) || !pClass) return false;

    Microsoft::WRL::ComPtr<IWbemClassObject> pInParamsDef;
    if (FAILED(pClass->GetMethod(methodName, 0, &pInParamsDef, NULL)) || !pInParamsDef) return false;

    Microsoft::WRL::ComPtr<IWbemClassObject> pInInst;
    if (FAILED(pInParamsDef->SpawnInstance(0, &pInInst)) || !pInInst) return false;

    VARIANT vtTimeout;
    VariantInit(&vtTimeout);
    vtTimeout.vt = VT_UI4;
    vtTimeout.ulVal = 0;
    pInInst->Put(L"Timeout", 0, &vtTimeout, 0);
    VariantClear(&vtTimeout);

    VARIANT vtBrightness;
    VariantInit(&vtBrightness);
    vtBrightness.vt = VT_UI1;
    vtBrightness.bVal = static_cast<BYTE>(brightness);
    pInInst->Put(L"Brightness", 0, &vtBrightness, 0);
    VariantClear(&vtBrightness);

    std::wstring objPath = L"WmiMonitorBrightnessMethods.InstanceName=\"" + EscapeWmiPathString(instanceName) + L"\"";
    ScopedBstr bstrPath(objPath.c_str());

    Microsoft::WRL::ComPtr<IWbemClassObject> pOutParams;
    HRESULT hr = pSvc->ExecMethod(bstrPath, methodName, 0, NULL, pInInst.Get(), &pOutParams, NULL);
    if (FAILED(hr)) return false;

    if (pOutParams) {
        VARIANT vtRet;
        VariantInit(&vtRet);
        if (SUCCEEDED(pOutParams->Get(L"ReturnValue", 0, &vtRet, 0, 0))) {
            bool ok = true;
            if (vtRet.vt == VT_I4) ok = (vtRet.lVal == 0);
            else if (vtRet.vt == VT_UI4) ok = (vtRet.ulVal == 0);
            else if (vtRet.vt == VT_I2) ok = (vtRet.iVal == 0);
            else if (vtRet.vt == VT_UI2) ok = (vtRet.uiVal == 0);
            else if (vtRet.vt == VT_UI1) ok = (vtRet.bVal == 0);
            VariantClear(&vtRet);
            return ok;
        }
        VariantClear(&vtRet);
    }
    return true;
}

static bool GetActiveSchemeBrightness(DWORD& outBrightness) {
    SYSTEM_POWER_STATUS sps = {};
    if (!GetSystemPowerStatus(&sps) || (sps.ACLineStatus != 0 && sps.ACLineStatus != 1)) {
        return false;
    }
    GUID* pActiveScheme = nullptr;
    bool ok = false;
    if (PowerGetActiveScheme(NULL, &pActiveScheme) == ERROR_SUCCESS && pActiveScheme) {
        bool onAc = (sps.ACLineStatus == 1);
        DWORD val = 0;
        DWORD res = onAc
            ? PowerReadACValueIndex(NULL, pActiveScheme, &GUID_VIDEO_SUBGROUP, &GUID_DEVICE_POWER_POLICY_VIDEO_BRIGHTNESS, &val)
            : PowerReadDCValueIndex(NULL, pActiveScheme, &GUID_VIDEO_SUBGROUP, &GUID_DEVICE_POWER_POLICY_VIDEO_BRIGHTNESS, &val);
        if (res == ERROR_SUCCESS && val <= 100) {
            outBrightness = val;
            ok = true;
        }
        LocalFree(pActiveScheme);
    }
    return ok;
}

static bool SyncActivePowerSchemeBrightness(DWORD brightness) {
    SYSTEM_POWER_STATUS sps = {};
    if (!GetSystemPowerStatus(&sps) || (sps.ACLineStatus != 0 && sps.ACLineStatus != 1)) {
        return false; // Avoid overwriting DC brightness when AC/DC status is unknown (255)
    }
    bool ok = false;
    GUID* pActiveScheme = nullptr;
    if (PowerGetActiveScheme(NULL, &pActiveScheme) == ERROR_SUCCESS && pActiveScheme) {
        bool onAc = (sps.ACLineStatus == 1);
        DWORD clamped = (std::min)(brightness, 100UL);
        DWORD res = onAc
            ? PowerWriteACValueIndex(NULL, pActiveScheme, &GUID_VIDEO_SUBGROUP, &GUID_DEVICE_POWER_POLICY_VIDEO_BRIGHTNESS, clamped)
            : PowerWriteDCValueIndex(NULL, pActiveScheme, &GUID_VIDEO_SUBGROUP, &GUID_DEVICE_POWER_POLICY_VIDEO_BRIGHTNESS, clamped);
        if (res == ERROR_SUCCESS) {
            ok = (PowerSetActiveScheme(NULL, pActiveScheme) == ERROR_SUCCESS);
        }
        LocalFree(pActiveScheme);
    }
    return ok;
}

struct EnumContext {
    std::vector<PHYSICAL_MONITOR>* rawMonitors;
    std::vector<PhysicalMonitorInfo>* monitors;
    std::map<std::wstring, std::vector<std::wstring>> friendlyNames;
    std::map<std::wstring, std::vector<std::wstring>> modelIds;
    std::map<std::wstring, std::vector<std::wstring>> connectionNames;
    std::vector<DisplayConfigTargetInfo> qdcTargets;
    std::vector<ActiveDisplayDeviceInfo> activeDevices;
    std::set<std::wstring> claimedTargetKeys;
    std::vector<std::wstring> excludedWmiDevices;
    std::map<std::wstring, int> modelCounts;
    int unresponsiveCount = 0;
};

static bool IsTransientDdcCiError(DWORD err) {
    return err == 0xC0262582UL // ERROR_GRAPHICS_I2C_ERROR_TRANSMITTING_DATA
        || err == 0xC0262583UL // ERROR_GRAPHICS_I2C_ERROR_RECEIVING_DATA
        || err == 0xC0262585UL // ERROR_GRAPHICS_DDCCI_INVALID_DATA
        || err == 0xC0262587UL // ERROR_GRAPHICS_DDCCI_MONITOR_RETURNED_INVALID_TIMING_STATUS_BYTE
        || err == 0xC0262588UL // ERROR_GRAPHICS_MCA_INTERNAL_ERROR
        || err == 0xC0262589UL // ERROR_GRAPHICS_DDCCI_INVALID_MESSAGE_COMMAND
        || err == 0xC026258AUL // ERROR_GRAPHICS_DDCCI_INVALID_MESSAGE_LENGTH
        || err == 0xC026258BUL // ERROR_GRAPHICS_DDCCI_INVALID_MESSAGE_CHECKSUM
        || err == 0xC02625D8UL // ERROR_GRAPHICS_DDCCI_CURRENT_CURRENT_VALUE_GREATER_THAN_MAXIMUM_VALUE
        || err == ERROR_TIMEOUT; // 1460
}

static bool IsMonitorHandleGoneError(DWORD err) {
    return err == 0xC026258CUL // ERROR_GRAPHICS_INVALID_PHYSICAL_MONITOR_HANDLE
        || err == 0xC026258DUL; // ERROR_GRAPHICS_MONITOR_NO_LONGER_EXISTS
}

static std::wstring GetDiscoveryLockPath() {
    std::filesystem::path iniDir = std::filesystem::path(AppSettings::GetIniFilePath()).parent_path();
    if (iniDir.empty()) return L"discovery.lock";
    return (iniDir / L"discovery.lock").wstring();
}

struct DiscoveryLockGuard {
    std::wstring path;
    bool active = false;
    explicit DiscoveryLockGuard(const std::wstring& p) : path(p) {
        if (path.empty()) return;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            const char msg[] = "ddc_discovery";
            DWORD written = 0;
            WriteFile(h, msg, sizeof(msg) - 1, &written, NULL);
            FlushFileBuffers(h);
            CloseHandle(h);
            active = true;
        }
    }
    ~DiscoveryLockGuard() {
        if (active) {
            DeleteFileW(path.c_str());
        }
    }
};

static bool IsValidBrightnessReading(DWORD minB, DWORD curB, DWORD maxB) {
    return (minB < maxB) && (minB <= curB) && (curB <= maxB);
}

static bool GetMonitorBrightnessWithRetry(HANDLE hPhysical, DWORD* minB, DWORD* curB, DWORD* maxB, bool useLowLevelVcp10 = false) {
    auto tryRead = [&](bool& apiOk) -> bool {
        if (useLowLevelVcp10) {
            *minB = 0;
            apiOk = (GetVCPFeatureAndVCPFeatureReply(hPhysical, 0x10, NULL, curB, maxB) != FALSE);
        } else {
            apiOk = (GetMonitorBrightness(hPhysical, minB, curB, maxB) != FALSE);
        }
        return apiOk && IsValidBrightnessReading(*minB, *curB, *maxB);
    };
    bool apiOk = false;
    if (tryRead(apiOk)) return true;
    if (!apiOk) {
        DWORD err = GetLastError();
        if (!IsTransientDdcCiError(err)) {
            return false;
        }
    }
    Sleep(50);
    return tryRead(apiOk);
}

static bool SetPhysicalBrightnessRaw(HANDLE hPhysical, DWORD val, bool useLowLevelVcp10) {
    return useLowLevelVcp10
        ? (SetVCPFeature(hPhysical, 0x10, val) != FALSE)
        : (SetMonitorBrightness(hPhysical, val) != FALSE);
}

static bool SetMonitorBrightnessWithRetry(HANDLE hPhysical, DWORD val, bool useLowLevelVcp10 = false) {
    if (SetPhysicalBrightnessRaw(hPhysical, val, useLowLevelVcp10)) return true;
    if (IsTransientDdcCiError(GetLastError())) {
        Sleep(50);
        return SetPhysicalBrightnessRaw(hPhysical, val, useLowLevelVcp10);
    }
    return false;
}

static bool IsExternalMonitorPoweredOffVcp(HANDLE hPhysical) {
    DWORD currentPower = 0;
    if (GetVCPFeatureAndVCPFeatureReply(hPhysical, 0xD6, NULL, &currentPower, NULL)) {
        // VCP 0xD6 Power Mode: 0x01 = On, 0x02 = Standby, 0x03 = Suspend, 0x04 = Off, 0x05 = Power off
        return (currentPower >= 2 && currentPower <= 5);
    }
    return false;
}

static BOOL CALLBACK MonitorEnumCallback(HMONITOR hMonitor, HDC hdcMonitor, LPRECT lprcMonitor, LPARAM dwData) {
    UNREFERENCED_PARAMETER(hdcMonitor);
    UNREFERENCED_PARAMETER(lprcMonitor);

    EnumContext* ctx = reinterpret_cast<EnumContext*>(dwData);
    if (!ctx) return TRUE;

    MONITORINFOEXW mi = { sizeof(MONITORINFOEXW) };
    bool isPrimary = false;
    std::wstring devName;
    if (GetMonitorInfoW(hMonitor, reinterpret_cast<LPMONITORINFO>(&mi))) {
        isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        devName = mi.szDevice;
    }

    if (!devName.empty()) {
        for (const auto& ex : ctx->excludedWmiDevices) {
            if (_wcsicmp(devName.c_str(), ex.c_str()) == 0) {
                auto mit = ctx->modelIds.find(devName);
                if (mit == ctx->modelIds.end() || mit->second.size() <= 1) {
                    return TRUE; // Already claimed by WMI internal panel
                }
            }
        }
    }

    DWORD numMonitors = 0;
    if (GetNumberOfPhysicalMonitorsFromHMONITOR(hMonitor, &numMonitors) && numMonitors > 0) {
        std::vector<PHYSICAL_MONITOR> phys(numMonitors);
        if (GetPhysicalMonitorsFromHMONITOR(hMonitor, numMonitors, phys.data())) {
            for (DWORD i = 0; i < numMonitors; ++i) {
                ctx->rawMonitors->push_back(phys[i]);

                std::wstring cleanDev = devName;
                size_t slashPos = cleanDev.find_last_of(L"\\/");
                if (slashPos != std::wstring::npos) {
                    cleanDev = cleanDev.substr(slashPos + 1);
                }
                std::wstring legacyId = cleanDev + L"#" + std::to_wstring(i);
                std::wstring physDesc = phys[i].szPhysicalMonitorDescription;
                std::wstring modelId;
                std::wstring matchedDevInstanceId;
                std::wstring dispFriendly;
                std::wstring connLabel;
                bool targetIsInternal = false;
                bool targetIsVirtualOrMiracast = false;
                bool targetIsHdr = false;
                LUID targetAdapterId = {};
                UINT32 targetId = 0;
                bool matchedTarget = false;

                // 1) Unambiguous physical description match against QueryDisplayConfig targets
                if (!physDesc.empty()) {
                    size_t physDescCount = 0;
                    for (DWORD j = 0; j < numMonitors; ++j) {
                        if (_wcsicmp(phys[j].szPhysicalMonitorDescription, physDesc.c_str()) == 0) {
                            physDescCount++;
                        }
                    }
                    if (physDescCount == 1) {
                        const DisplayConfigTargetInfo* descTarget = nullptr;
                        size_t descTargetCount = 0;
                        for (const auto& t : ctx->qdcTargets) {
                            if (_wcsicmp(t.deviceName.c_str(), devName.c_str()) == 0 &&
                                _wcsicmp(t.friendlyName.c_str(), physDesc.c_str()) == 0) {
                                descTarget = &t;
                                descTargetCount++;
                            }
                        }
                        if (descTargetCount == 1 &&
                            ctx->claimedTargetKeys.find(descTarget->deviceInstanceId) == ctx->claimedTargetKeys.end()) {
                            modelId = descTarget->modelId;
                            matchedDevInstanceId = descTarget->deviceInstanceId;
                            dispFriendly = descTarget->friendlyName;
                            connLabel = descTarget->connectionName;
                            targetIsInternal = descTarget->isInternal;
                            targetIsVirtualOrMiracast = descTarget->isVirtualOrMiracast;
                            targetIsHdr = descTarget->isHdr;
                            targetAdapterId = descTarget->adapterId;
                            targetId = descTarget->targetId;
                            ctx->claimedTargetKeys.insert(descTarget->deviceInstanceId);
                            matchedTarget = true;
                        }
                    }
                }

                // 2) Fallback: match by DISPLAY_DEVICE enumeration order (handles duplicate/cloned outputs reliably)
                if (!matchedTarget) {
                    size_t foundCount = 0;
                    for (const auto& dev : ctx->activeDevices) {
                        if (_wcsicmp(dev.adapterName.c_str(), devName.c_str()) == 0) {
                            if (foundCount == i) {
                                if (!dev.deviceInstanceId.empty() &&
                                    ctx->claimedTargetKeys.find(dev.deviceInstanceId) == ctx->claimedTargetKeys.end()) {
                                    modelId = dev.modelId;
                                    matchedDevInstanceId = dev.deviceInstanceId;
                                    ctx->claimedTargetKeys.insert(dev.deviceInstanceId);
                                    matchedTarget = true;
                                    for (const auto& t : ctx->qdcTargets) {
                                        if (_wcsicmp(t.deviceInstanceId.c_str(), dev.deviceInstanceId.c_str()) == 0) {
                                            dispFriendly = t.friendlyName;
                                            connLabel = t.connectionName;
                                            targetIsInternal = t.isInternal;
                                            targetIsVirtualOrMiracast = t.isVirtualOrMiracast;
                                            targetIsHdr = t.isHdr;
                                            targetAdapterId = t.adapterId;
                                            targetId = t.targetId;
                                            if (modelId.empty()) modelId = t.modelId;
                                            break;
                                        }
                                    }
                                }
                                break;
                            }
                            foundCount++;
                        }
                    }
                }

                // 3) Last fallback: QueryDisplayConfig index order for this GDI display
                if (!matchedTarget) {
                    size_t foundCount = 0;
                    for (const auto& t : ctx->qdcTargets) {
                        if (_wcsicmp(t.deviceName.c_str(), devName.c_str()) == 0) {
                            if (foundCount == i) {
                                if (ctx->claimedTargetKeys.find(t.deviceInstanceId) == ctx->claimedTargetKeys.end()) {
                                    modelId = t.modelId;
                                    matchedDevInstanceId = t.deviceInstanceId;
                                    dispFriendly = t.friendlyName;
                                    connLabel = t.connectionName;
                                    targetIsInternal = t.isInternal;
                                    targetIsVirtualOrMiracast = t.isVirtualOrMiracast;
                                    targetIsHdr = t.isHdr;
                                    targetAdapterId = t.adapterId;
                                    targetId = t.targetId;
                                    ctx->claimedTargetKeys.insert(t.deviceInstanceId);
                                    matchedTarget = true;
                                }
                                break;
                            }
                            foundCount++;
                        }
                    }
                }

                if (targetIsInternal && !devName.empty()) {
                    bool isClaimedInternal = false;
                    for (const auto& ex : ctx->excludedWmiDevices) {
                        if (_wcsicmp(devName.c_str(), ex.c_str()) == 0) {
                            isClaimedInternal = true;
                            break;
                        }
                    }
                    if (isClaimedInternal) {
                        continue; // Already claimed by WMI internal panel in cloned display setup
                    }
                }

                std::wstring instSeg = ExtractMonitorInstanceSegment(matchedDevInstanceId);
                std::wstring modelIndexId = !modelId.empty()
                    ? (modelId + L"#" + std::to_wstring(ctx->modelCounts[modelId]))
                    : L"";
                std::wstring candidateId = !modelId.empty()
                    ? (!instSeg.empty() ? (modelId + L"#" + instSeg) : modelIndexId)
                    : legacyId;
                bool isDdcBlocked = false;
                bool forceVcp10 = false;
                bool preferDdcOverHdr = false;
                {
                    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                    auto cfg = g_Settings.FindMonitorConfig(candidateId);
                    if (!cfg && !modelIndexId.empty() && _wcsicmp(modelIndexId.c_str(), candidateId.c_str()) != 0) {
                        cfg = g_Settings.FindMonitorConfig(modelIndexId);
                    }
                    if (!cfg && _wcsicmp(legacyId.c_str(), candidateId.c_str()) != 0) {
                        cfg = g_Settings.FindMonitorConfig(legacyId);
                    }
                    isDdcBlocked = (!modelId.empty() && g_Settings.IsDdcModelBlocked(modelId)) ||
                                   (cfg && cfg->blockDdcCi);
                    forceVcp10 = (cfg && cfg->forceLowLevelVcp10);
                    preferDdcOverHdr = (cfg && cfg->preferDdcOverHdr);
                }
                bool useLowLevel = forceVcp10;

                if ((targetIsVirtualOrMiracast || targetIsInternal) && !targetIsHdr) {
                    // Virtual/indirect/Miracast and embedded internal panels should not be probed via DDC/CI
                    // (e.g. dGPU-only laptops can expose physical handles for the internal panel)
                    continue;
                }

                DWORD minB = 0, curB = 0, maxB = 100;
                bool readOk = false;
                bool hdrActive = false;
                if (isDdcBlocked) {
                    // Never probe blocked displays so unresponsive I2C/AUX links cannot stall the system
                    readOk = true;
                } else if (targetIsHdr && !preferDdcOverHdr) {
                    // HDR SDR white level control (matches Monitorian scan order: HDR -> WMI -> DDC/CI).
                    // Do not fall back to DDC/CI on active HDR displays if SDR white level query fails,
                    // as raw DDC/CI brightness writes can misbehave or black out some HDR/OLED panels.
                    if (!GetHdrSdrWhiteLevelPercent(targetAdapterId, targetId, curB)) {
                        ctx->unresponsiveCount++;
                        continue;
                    }
                    hdrActive = true;
                    readOk = true;
                } else if (targetIsVirtualOrMiracast || targetIsInternal) {
                    continue;
                } else if (forceVcp10) {
                    readOk = GetMonitorBrightnessWithRetry(phys[i].hPhysicalMonitor, &minB, &curB, &maxB, true);
                } else {
                    readOk = GetMonitorBrightnessWithRetry(phys[i].hPhysicalMonitor, &minB, &curB, &maxB, false);
                    if (!readOk) {
                        readOk = GetMonitorBrightnessWithRetry(phys[i].hPhysicalMonitor, &minB, &curB, &maxB, true);
                        if (readOk) useLowLevel = true;
                    }
                }
                if (!readOk && targetIsHdr && preferDdcOverHdr) {
                    // DDC/CI can transiently fail during HDR mode transitions; fall back to SDR white level
                    // so the monitor stays visible as Main and retry DDC/CI via unresponsive backoff.
                    if (GetHdrSdrWhiteLevelPercent(targetAdapterId, targetId, curB)) {
                        hdrActive = true;
                        readOk = true;
                        ctx->unresponsiveCount++;
                    }
                }

                if (readOk) {
                    PhysicalMonitorInfo info;
                    info.hPhysical = phys[i].hPhysicalMonitor;
                    info.hasPhysicalHandle = true;
                    info.description = phys[i].szPhysicalMonitorDescription;
                    info.friendlyName = info.description;
                    info.deviceName = devName;

                    if (!dispFriendly.empty()) {
                        info.friendlyName = dispFriendly;
                    } else if (_wcsicmp(info.description.c_str(), L"Generic PnP Monitor") == 0 ||
                               _wcsicmp(info.description.c_str(), L"Generic Non-PnP Monitor") == 0) {
                        if (!connLabel.empty()) {
                            info.friendlyName = info.description + L" (" + connLabel + L")";
                        }
                    }

                    info.legacyId = legacyId;
                    info.modelIndexId = modelIndexId;
                    if (!modelId.empty()) {
                        ctx->modelCounts[modelId]++;
                        info.id = candidateId;
                    } else {
                        info.id = legacyId;
                    }
                    info.minBrightness = minB;
                    info.maxBrightness = maxB;
                    info.currentBrightness = curB;
                    info.isPrimary = isPrimary;
                    info.isInternal = (hdrActive && targetIsInternal);
                    info.isHdr = hdrActive;
                    info.displayIsHdr = targetIsHdr;
                    info.hdrAdapterId = hdrActive ? targetAdapterId : LUID{};
                    info.hdrTargetId = hdrActive ? targetId : 0;
                    info.useLowLevelVcp10 = useLowLevel;
                    info.ddcBlocked = isDdcBlocked;
                    info.isPoweredOff = (isDdcBlocked || hdrActive) ? false : IsExternalMonitorPoweredOffVcp(phys[i].hPhysicalMonitor);
                    info.consecutiveWriteFailures = 0;
                    ctx->monitors->push_back(info);
                } else {
                    ctx->unresponsiveCount++;
                }
            }
        }
    }
    return TRUE;
}

static constexpr int kNoPendingBrightness = -9999;

MonitorManager::MonitorManager()
    : m_cachedBrightness(45), m_syncBaseBrightness(45), m_driverAvailable(false), m_displayPoweredOn(true), m_consecutiveFailures(0), m_lastEnumTick(0),
      m_pendingReinit(false), m_stopWorker(false) {
}

MonitorManager::~MonitorManager() {
    Cleanup();
}

void MonitorManager::StartWorkerThread() {
    if (!m_workerThread.joinable()) {
        m_stopWorker = false;
        m_workerThread = std::thread(&MonitorManager::WorkerLoop, this);
    }
}

void MonitorManager::StopWorkerThread() {
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        m_stopWorker = true;
        m_pendingWrites.clear();
        m_pendingReinit = false;
    }
    m_workerCv.notify_all();

    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }
}

void MonitorManager::Cleanup() {
    StopWorkerThread();

    {
        std::lock_guard<std::mutex> lock(m_fnSyncMutex);
        m_fnSyncRunning = false;
        if (m_fnSyncStopEvent) {
            SetEvent(m_fnSyncStopEvent);
        }
        if (m_fnSyncThread.joinable()) {
            m_fnSyncThread.join();
        }
        if (m_fnSyncStopEvent) {
            CloseHandle(m_fnSyncStopEvent);
            m_fnSyncStopEvent = NULL;
        }
    }

    std::lock_guard<std::mutex> ioLock(m_ioMutex);
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_rawMonitors.empty()) {
        DestroyPhysicalMonitors((DWORD)m_rawMonitors.size(), m_rawMonitors.data());
        m_rawMonitors.clear();
    }
    m_monitors.clear();
    m_driverAvailable = false;
}

static int SafeCalcBrightnessPercent(DWORD curB, DWORD minB, DWORD maxB) {
    if (maxB <= minB) return (int)curB;
    if (curB <= minB) return 0;
    if (curB >= maxB) return 100;
    long pct = std::lround(static_cast<double>(curB - minB) * 100.0 / static_cast<double>(maxB - minB));
    return (int)(std::clamp)(pct, 0L, 100L);
}

static DWORD CalcRawBrightnessFromPercent(int pct, DWORD minB, DWORD maxB) {
    if (maxB <= minB) return (DWORD)(std::max)(0, pct);
    int clamped = (std::clamp)(pct, 0, 100);
    long raw = std::lround(static_cast<double>(clamped) / 100.0 * static_cast<double>(maxB - minB)) + static_cast<long>(minB);
    return static_cast<DWORD>((std::clamp)(raw, static_cast<long>(minB), static_cast<long>(maxB)));
}

static std::mutex s_simMsgMutex;
static std::vector<std::wstring> s_pendingSimMessages;

static void NotifySimulatedWrite(const std::wstring& monitorName, bool isInternal, DWORD value) {
    const wchar_t* protocol = isInternal ? L"WMI" : L"DDC";
    const std::wstring defaultFmt = L"[%s] %s \u2192 %d%%";
    std::wstring fmt = LocalizationManager::GetInstance().Get(L"Sim_MessageLine", defaultFmt);
    if (fmt.empty()) {
        fmt = defaultFmt;
    }
    size_t u1 = fmt.find(L"%lu");
    if (u1 != std::wstring::npos) {
        fmt.replace(u1, 3, L"%u");
    }
    std::wstring msg = LocalizationManager::Format(fmt, { protocol, monitorName, std::to_wstring(value) });
    {
        std::lock_guard<std::mutex> lock(s_simMsgMutex);
        if (s_pendingSimMessages.size() >= 16) {
            s_pendingSimMessages.erase(s_pendingSimMessages.begin());
        }
        s_pendingSimMessages.emplace_back(std::move(msg));
    }
    HWND hMain = FindWindowW(L"ClickBrightness_MessageWndClass", L"ClickBrightness_HiddenMsgWindow");
    if (!hMain) hMain = FindWindowW(L"ClickBrightness_MessageWndClass", NULL);
    if (hMain) {
        PostMessageW(hMain, WM_APP_SIM_MESSAGE, 0, 0);
    }
}

std::vector<std::wstring> MonitorManager::PopPendingSimMessages() {
    std::lock_guard<std::mutex> lock(s_simMsgMutex);
    std::vector<std::wstring> out;
    out.swap(s_pendingSimMessages);
    return out;
}

static int GetSimMonitorCount() {
    int count = (g_Settings.cliSimulateMonitorsOverride >= 0)
        ? g_Settings.cliSimulateMonitorsOverride
        : g_Settings.simulateMonitorsCount;
    return (std::clamp)(count, 0, 16);
}

void MonitorManager::EnumMonitorsInternal() {
    std::lock_guard<std::mutex> enumLock(m_enumMutex);

    std::vector<PHYSICAL_MONITOR> newRawMonitors;
    std::vector<PhysicalMonitorInfo> newMonitors;
    bool hasUnresponsive = false;

    int simCount = GetSimMonitorCount();
    if (simCount > 0) {
        std::map<std::wstring, DWORD> prevSimValues;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& prev : m_monitors) {
                prevSimValues[prev.id] = prev.currentBrightness;
            }
        }

        for (int i = 0; i < simCount; ++i) {
            PhysicalMonitorInfo info;
            info.hPhysical = NULL;
            info.minBrightness = 0;
            info.maxBrightness = 100;
            if (i == 0) {
                info.id = L"SIM_INTERNAL_0";
                info.friendlyName = L"Simulated Laptop Display";
                info.description = L"Simulated Internal Panel";
                info.deviceName = L"\\\\.\\DISPLAY_SIM0";
                info.isPrimary = true;
                info.isInternal = true;
            } else {
                info.id = L"SIM_DISPLAY_" + std::to_wstring(i);
                info.friendlyName = L"Simulated Monitor " + std::to_wstring(i + 1);
                info.description = L"Simulated DDC/CI Display";
                info.deviceName = L"\\\\.\\DISPLAY_SIM" + std::to_wstring(i);
                info.isPrimary = false;
                info.isInternal = false;
            }
            bool preferDdcOverHdr = false;
            int cfgCachedBrightness = -1;
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                if (const auto cfg = g_Settings.FindMonitorConfig(info.id)) {
                    preferDdcOverHdr = cfg->preferDdcOverHdr;
                    cfgCachedBrightness = cfg->cachedBrightness;
                }
            }
            bool simHdr = g_Settings.cliSimulateHdr;
            info.displayIsHdr = simHdr;
            info.isHdr = simHdr && !preferDdcOverHdr;
            if (info.isHdr) {
                info.description = info.isInternal ? L"Simulated Internal Panel (HDR)" : L"Simulated Display (HDR)";
            }
            auto prevIt = prevSimValues.find(info.id);
            if (prevIt != prevSimValues.end()) {
                info.currentBrightness = prevIt->second;
            } else if (cfgCachedBrightness >= 0) {
                info.currentBrightness = (DWORD)(std::clamp)(cfgCachedBrightness, 0, 100);
            } else {
                info.currentBrightness = (i == 0) ? 60 : 50;
            }
            newMonitors.push_back(info);
        }
    } else {
        ScopedComInit com;
        DisplayConfigSummary dispCfg = QueryDisplayConfigInfo();
        EnumContext ctx;
        ctx.rawMonitors = &newRawMonitors;
        ctx.monitors = &newMonitors;
        ctx.friendlyNames = dispCfg.friendlyNames;
        ctx.modelIds = dispCfg.modelIds;
        ctx.connectionNames = dispCfg.connectionNames;
        ctx.qdcTargets = dispCfg.targets;
        ctx.activeDevices = EnumActiveDisplayDevicesOrdered();

        EnumInternalMonitorsWmi(newMonitors, dispCfg, ctx.activeDevices);
        if (newMonitors.empty() && m_pendingPostResumeRetry.exchange(false)) {
            // WmiMonitorBrightness enumeration can transiently fail right after resume
            Sleep(400);
            EnumInternalMonitorsWmi(newMonitors, dispCfg, ctx.activeDevices);
        } else {
            m_pendingPostResumeRetry = false;
        }
        for (const auto& mon : newMonitors) {
            if (mon.isInternal && !mon.deviceName.empty()) {
                ctx.excludedWmiDevices.push_back(mon.deviceName);
            }
        }

        if (!m_skipDdcSafeMode.load()) {
            DiscoveryLockGuard lockGuard(m_useDiscoveryLock.load() ? GetDiscoveryLockPath() : L"");
            EnumDisplayMonitors(NULL, NULL, MonitorEnumCallback, reinterpret_cast<LPARAM>(&ctx));
        }
        hasUnresponsive = (ctx.unresponsiveCount > 0);
    }

    std::vector<PHYSICAL_MONITOR> oldRawMonitors;
    bool shouldSyncHdrChange = false;
    bool migratedAny = false;
    int hdrSyncBrightness = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        oldRawMonitors.swap(m_rawMonitors);
        m_rawMonitors.swap(newRawMonitors);
        m_monitors.swap(newMonitors);
        m_hasUnresponsiveMonitor = hasUnresponsive;

        if (!m_monitors.empty()) {
            m_driverAvailable = true;
            std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());

            // Migrate legacy DISPLAY#i or modelId#i configs to instance-stable model IDs on first encounter
            for (const auto& mon : m_monitors) {
                if (g_Settings.FindMonitorConfig(mon.id)) continue;
                std::wstring oldKey;
                if (!mon.modelIndexId.empty() && _wcsicmp(mon.modelIndexId.c_str(), mon.id.c_str()) != 0 &&
                    g_Settings.FindMonitorConfig(mon.modelIndexId)) {
                    oldKey = mon.modelIndexId;
                } else if (!mon.legacyId.empty() && _wcsicmp(mon.legacyId.c_str(), mon.id.c_str()) != 0 &&
                           g_Settings.FindMonitorConfig(mon.legacyId)) {
                    oldKey = mon.legacyId;
                }
                if (!oldKey.empty()) {
                    if (const auto oldCfg = g_Settings.FindMonitorConfig(oldKey)) {
                        MonitorControlConfig copied = *oldCfg;
                        g_Settings.monitorConfigs[mon.id] = copied;
                        for (auto it = g_Settings.monitorConfigs.begin(); it != g_Settings.monitorConfigs.end(); ++it) {
                            if (_wcsicmp(it->first.c_str(), oldKey.c_str()) == 0) {
                                g_Settings.monitorConfigs.erase(it);
                                break;
                            }
                        }
                        if (!g_Settings.mainMonitorId.empty() && _wcsicmp(g_Settings.mainMonitorId.c_str(), oldKey.c_str()) == 0) {
                            g_Settings.mainMonitorId = mon.id;
                        }
                        migratedAny = true;
                    }
                }
            }

            // Ensure every detected monitor has a MonitorControlConfig entry
            bool mainConnected = false;
            for (const auto& mon : m_monitors) {
                g_Settings.GetOrCreateMonitorConfig(mon.id, mon.friendlyName);
                if (!g_Settings.mainMonitorId.empty() && _wcsicmp(mon.id.c_str(), g_Settings.mainMonitorId.c_str()) == 0) {
                    mainConnected = true;
                }
            }
            if (!mainConnected && g_Settings.mainMonitorId.empty()) {
                for (const auto& mon : m_monitors) {
                    if (mon.isPrimary && !mon.ddcBlocked) {
                        g_Settings.mainMonitorId = mon.id;
                        mainConnected = true;
                        break;
                    }
                }
                if (!mainConnected) {
                    for (const auto& mon : m_monitors) {
                        if (!mon.ddcBlocked) {
                            g_Settings.mainMonitorId = mon.id;
                            mainConnected = true;
                            break;
                        }
                    }
                }
                if (!mainConnected) {
                    g_Settings.mainMonitorId = m_monitors[0].id;
                }
                migratedAny = true;
            }

            if (!m_hasPendingWrite.load()) {
                // Prioritize Main Display for cached brightness
                bool foundMain = false;
                bool foundExactMain = false;
                bool newMainDisplayHdr = false;
                bool newMainIsHdr = false;
                for (const auto& mon : m_monitors) {
                    if (!mon.ddcBlocked && _wcsicmp(mon.id.c_str(), g_Settings.mainMonitorId.c_str()) == 0) {
                        m_cachedBrightness = SafeCalcBrightnessPercent(mon.currentBrightness, mon.minBrightness, mon.maxBrightness);
                        newMainDisplayHdr = mon.displayIsHdr;
                        newMainIsHdr = mon.isHdr;
                        foundMain = true;
                        foundExactMain = true;
                        break;
                    }
                }
                if (!foundMain) {
                    for (const auto& mon : m_monitors) {
                        if (!mon.ddcBlocked) {
                            m_cachedBrightness = SafeCalcBrightnessPercent(mon.currentBrightness, mon.minBrightness, mon.maxBrightness);
                            foundMain = true;
                            break;
                        }
                    }
                }
                if (!foundMain) {
                    const auto& mon = m_monitors[0];
                    m_cachedBrightness = SafeCalcBrightnessPercent(mon.currentBrightness, mon.minBrightness, mon.maxBrightness);
                }
                if (m_cachedBrightness < 0) m_cachedBrightness = 0;
                if (m_cachedBrightness > 100) m_cachedBrightness = 100;
                bool sameMainAsPrev = foundExactMain &&
                                      !m_lastObservedMainId.empty() &&
                                      _wcsicmp(m_lastObservedMainId.c_str(), g_Settings.mainMonitorId.c_str()) == 0;
                bool hdrModeChanged = sameMainAsPrev &&
                                      ((m_lastObservedMainDisplayHdr != newMainDisplayHdr) ||
                                       (m_lastObservedMainIsHdr != newMainIsHdr));
                bool preserveOverscroll = false;
                if (sameMainAsPrev && !hdrModeChanged && (m_syncBaseBrightness < 0 || m_syncBaseBrightness > 100)) {
                    int effMain = GetEffectiveSyncedBrightnessLocked(g_Settings.mainMonitorId, m_syncBaseBrightness);
                    preserveOverscroll = (effMain == m_cachedBrightness);
                }
                if (!preserveOverscroll) {
                    m_syncBaseBrightness = m_cachedBrightness;
                }
                g_Settings.cachedBrightness = m_cachedBrightness;

                // If HDR mode toggled on/off on Main (or control source switched between HDR SDR white level
                // and DDC/CI, including after a transient unresponsive re-enum) and its effective brightness
                // changed, propagate the new brightness to connected Sync-mode monitors only.
                if (foundExactMain) {
                    if (sameMainAsPrev && m_lastObservedMainBrightness >= 0 &&
                        hdrModeChanged &&
                        m_lastObservedMainBrightness != m_cachedBrightness) {
                        for (const auto& mon : m_monitors) {
                            if (mon.ddcBlocked) continue;
                            if (_wcsicmp(mon.id.c_str(), g_Settings.mainMonitorId.c_str()) == 0) continue;
                            const auto cfg = g_Settings.FindMonitorConfig(mon.id);
                            if (cfg && !cfg->enabled) continue;
                            if (cfg && cfg->controlMode != 0) continue;
                            shouldSyncHdrChange = true;
                            hdrSyncBrightness = m_cachedBrightness;
                            break;
                        }
                    }
                    m_lastObservedMainId = g_Settings.mainMonitorId;
                    m_lastObservedMainDisplayHdr = newMainDisplayHdr;
                    m_lastObservedMainIsHdr = newMainIsHdr;
                    m_lastObservedMainBrightness = m_cachedBrightness;
                }

                HWND hMain = FindWindowW(L"ClickBrightness_MessageWndClass", L"ClickBrightness_HiddenMsgWindow");
                if (!hMain) hMain = FindWindowW(L"ClickBrightness_MessageWndClass", NULL);
                if (hMain) {
                    PostMessageW(hMain, WM_APP_BRIGHTNESS_UPDATED, m_cachedBrightness, 0);
                }
            }
        } else {
            m_driverAvailable = false;
        }
        m_consecutiveFailures = 0;
        m_lastEnumTick = GetTickCount64();
        if (hasUnresponsive) {
            static constexpr ULONGLONG kBackoffMs[] = { 3000, 15000, 30000, 60000, 120000, 300000 };
            size_t idx = (std::min)(static_cast<size_t>(m_unresponsiveEnumAttempts), std::size(kBackoffMs) - 1);
            m_nextUnresponsiveReenumTick = m_lastEnumTick + kBackoffMs[idx];
            if (m_unresponsiveEnumAttempts < static_cast<int>(std::size(kBackoffMs) - 1)) {
                m_unresponsiveEnumAttempts++;
            }
        } else {
            m_unresponsiveEnumAttempts = 0;
            m_nextUnresponsiveReenumTick = 0;
        }
    }

    if (migratedAny) {
        g_Settings.Save();
    }

    if (!oldRawMonitors.empty()) {
        std::lock_guard<std::mutex> ioLock(m_ioMutex);
        DestroyPhysicalMonitors((DWORD)oldRawMonitors.size(), oldRawMonitors.data());
    }

    if (shouldSyncHdrChange) {
        SetMonitorBrightnessTarget(L"__SYNC__", hdrSyncBrightness, true);
    }
}

bool MonitorManager::Initialize() {
    UpdateRemoteSessionState();
    std::wstring lockPath = GetDiscoveryLockPath();
    if (GetFileAttributesW(lockPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileW(lockPath.c_str());
        m_skipDdcSafeMode = true;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cachedBrightness = g_Settings.cachedBrightness;
        m_syncBaseBrightness = m_cachedBrightness;
    }
    StartWorkerThread();
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        m_pendingReinit = true;
    }
    m_workerCv.notify_one();
    return true;
}

bool MonitorManager::Reinitialize() {
    EnumMonitorsInternal();
    return m_driverAvailable.load();
}

int MonitorManager::GetCurrentBrightness() {
    struct ReadCandidate {
        std::wstring id;
        HANDLE hPhysical;
        bool isInternal;
        bool isHdr;
        LUID hdrAdapterId;
        UINT32 hdrTargetId;
        bool useLowLevelVcp10;
        std::wstring wmiInstanceName;
        DWORD minBrightness;
        DWORD maxBrightness;
    };

    bool needEnum = false;
    int cached = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cached = m_cachedBrightness;
        if (!m_driverAvailable || m_monitors.empty()) {
            needEnum = (GetTickCount64() - m_lastEnumTick > 1000);
        }
    }
    if (needEnum) {
        EnumMonitorsInternal();
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_cachedBrightness;
    }

    int pendingSyncVal = kNoPendingBrightness;
    {
        std::lock_guard<std::mutex> wlock(m_workerMutex);
        for (auto it = m_pendingWrites.rbegin(); it != m_pendingWrites.rend(); ++it) {
            if (it->targetId.empty()) {
                pendingSyncVal = it->brightness;
                break;
            }
        }
        if (pendingSyncVal == kNoPendingBrightness &&
            m_activeWriteBrightness != kNoPendingBrightness &&
            m_activeWriteTargetId.empty()) {
            pendingSyncVal = m_activeWriteBrightness;
        }
    }
    if (pendingSyncVal != kNoPendingBrightness) {
        const std::wstring effMainId = GetEffectiveMainMonitorId();
        if (!effMainId.empty()) {
            return (std::clamp)(GetEffectiveSyncedBrightness(effMainId, pendingSyncVal), 0, 100);
        }
        return (std::clamp)(pendingSyncVal, 0, 100);
    }

    std::vector<ReadCandidate> mainSelected;
    std::vector<ReadCandidate> primarySelected;
    std::vector<ReadCandidate> otherSelected;
    std::vector<ReadCandidate> fallbackCandidates;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
        if (!m_driverAvailable || m_monitors.empty()) {
            return m_cachedBrightness;
        }

        if (GetSimMonitorCount() > 0 && !m_monitors.empty()) {
            for (const auto& mon : m_monitors) {
                if (_wcsicmp(mon.id.c_str(), g_Settings.mainMonitorId.c_str()) == 0) {
                    m_cachedBrightness = SafeCalcBrightnessPercent(mon.currentBrightness, mon.minBrightness, mon.maxBrightness);
                    g_Settings.cachedBrightness = m_cachedBrightness;
                    return m_cachedBrightness;
                }
            }
            const auto& mon = m_monitors[0];
            m_cachedBrightness = SafeCalcBrightnessPercent(mon.currentBrightness, mon.minBrightness, mon.maxBrightness);
            g_Settings.cachedBrightness = m_cachedBrightness;
            return m_cachedBrightness;
        }

        for (const auto& mon : m_monitors) {
            if (mon.ddcBlocked) continue;
            ReadCandidate cand{ mon.id, mon.hPhysical, mon.isInternal, mon.isHdr, mon.hdrAdapterId, mon.hdrTargetId, mon.useLowLevelVcp10, mon.wmiInstanceName, mon.minBrightness, mon.maxBrightness };
            fallbackCandidates.push_back(cand);
            if (g_Settings.IsMonitorSelected(mon.id)) {
                if (!(g_Settings.disableTurnedOffControl && mon.isPoweredOff)) {
                    if (!g_Settings.mainMonitorId.empty() && _wcsicmp(mon.id.c_str(), g_Settings.mainMonitorId.c_str()) == 0) {
                        mainSelected.push_back(cand);
                    }
                    if (mon.isPrimary) {
                        primarySelected.push_back(cand);
                    }
                    otherSelected.push_back(cand);
                }
            }
        }
    }

    std::lock_guard<std::mutex> ioLock(m_ioMutex);
    auto tryReadCandidate = [this](const ReadCandidate& cand, int& outPct, bool updateCached) -> bool {
        DWORD minB = 0, curB = 0, maxB = 100;
        bool ok = false;
        if (cand.isHdr) {
            ok = GetHdrSdrWhiteLevelPercent(cand.hdrAdapterId, cand.hdrTargetId, curB);
        } else if (cand.isInternal) {
            ok = GetInternalBrightnessWmi(cand.wmiInstanceName, curB) || GetActiveSchemeBrightness(curB);
        } else {
            bool handleValid = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                for (const auto& mon : m_monitors) {
                    if (!mon.isInternal && !mon.isHdr && mon.id == cand.id && mon.hasPhysicalHandle && mon.hPhysical == cand.hPhysical) {
                        handleValid = true;
                        break;
                    }
                }
            }
            if (!handleValid) return false;
            ok = GetMonitorBrightnessWithRetry(cand.hPhysical, &minB, &curB, &maxB, cand.useLowLevelVcp10);
        }
        if (!ok) return false;

        std::lock_guard<std::mutex> lock(m_mutex);
        DWORD effMin = cand.minBrightness;
        DWORD effMax = cand.maxBrightness;
        for (auto& mon : m_monitors) {
            bool same = cand.isInternal
                ? (mon.isInternal && mon.wmiInstanceName == cand.wmiInstanceName)
                : (!mon.isInternal && mon.id == cand.id);
            if (same) {
                mon.currentBrightness = curB;
                if (!mon.isInternal && !mon.isHdr) {
                    mon.minBrightness = minB;
                    mon.maxBrightness = maxB;
                }
                effMin = mon.minBrightness;
                effMax = mon.maxBrightness;
                break;
            }
        }
        if (!cand.isInternal && !cand.isHdr) {
            effMin = minB;
            effMax = maxB;
        }
        outPct = SafeCalcBrightnessPercent(curB, effMin, effMax);
        if (updateCached) {
            m_cachedBrightness = outPct;
            bool preserveOverscroll = false;
            if (m_syncBaseBrightness < 0 || m_syncBaseBrightness > 100) {
                const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
                int effMain = GetEffectiveSyncedBrightnessLocked(effMainId, m_syncBaseBrightness);
                preserveOverscroll = (effMain == outPct);
            }
            if (!preserveOverscroll) {
                m_syncBaseBrightness = outPct;
            }
            {
                std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                g_Settings.cachedBrightness = outPct;
            }
        }
        m_consecutiveFailures = 0;
        return true;
    };

    int result = cached;
    const bool allowFallbackCacheUpdate = mainSelected.empty();
    std::set<std::wstring> triedIds;
    for (const auto& cand : mainSelected) {
        if (triedIds.insert(cand.id).second && tryReadCandidate(cand, result, true)) return result;
    }
    for (const auto& cand : primarySelected) {
        if (triedIds.insert(cand.id).second && tryReadCandidate(cand, result, allowFallbackCacheUpdate)) {
            return allowFallbackCacheUpdate ? result : cached;
        }
    }
    for (const auto& cand : otherSelected) {
        if (triedIds.insert(cand.id).second && tryReadCandidate(cand, result, allowFallbackCacheUpdate)) {
            return allowFallbackCacheUpdate ? result : cached;
        }
    }
    for (const auto& cand : fallbackCandidates) {
        if (triedIds.insert(cand.id).second && tryReadCandidate(cand, result, allowFallbackCacheUpdate)) {
            return allowFallbackCacheUpdate ? result : cached;
        }
    }
    if (!triedIds.empty()) {
        int fails = ++m_consecutiveFailures;
        if (fails >= 3) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_driverAvailable = false;
        }
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    return m_cachedBrightness;
}

bool MonitorManager::SetBrightness(int brightness, bool async) {
    return SetMonitorBrightnessTarget(L"", brightness, async);
}

bool MonitorManager::HasPendingWriteForTargetLocked(const std::wstring& targetId) const {
    for (const auto& pw : m_pendingWrites) {
        if (_wcsicmp(pw.targetId.c_str(), targetId.c_str()) == 0) {
            return true;
        }
    }
    return false;
}

int MonitorManager::FindPendingWriteForMonitorLocked(const std::wstring& monitorId, bool isSyncedMode, int& outSyncVal) const {
    outSyncVal = kNoPendingBrightness;
    for (auto it = m_pendingWrites.rbegin(); it != m_pendingWrites.rend(); ++it) {
        if (_wcsicmp(it->targetId.c_str(), monitorId.c_str()) == 0) {
            return (std::clamp)(it->brightness, 0, 100);
        }
        if (it->targetId.empty() && outSyncVal == kNoPendingBrightness && isSyncedMode) {
            outSyncVal = it->brightness;
        }
    }
    if (m_activeWriteBrightness != kNoPendingBrightness) {
        if (_wcsicmp(m_activeWriteTargetId.c_str(), monitorId.c_str()) == 0) {
            return (std::clamp)(m_activeWriteBrightness, 0, 100);
        }
        if (m_activeWriteTargetId.empty() && outSyncVal == kNoPendingBrightness && isSyncedMode) {
            outSyncVal = m_activeWriteBrightness;
        }
    }
    return kNoPendingBrightness;
}

int MonitorManager::GetMonitorBrightnessById(const std::wstring& monitorId) {
    bool isMainOrEmpty = false;
    bool isSyncedMode = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
        const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
        isMainOrEmpty = monitorId.empty() || (!effMainId.empty() && _wcsicmp(monitorId.c_str(), effMainId.c_str()) == 0);
        if (!isMainOrEmpty) {
            const auto cfg = g_Settings.FindMonitorConfig(monitorId);
            isSyncedMode = (!cfg || cfg->controlMode == 0);
        }
    }
    if (isMainOrEmpty) {
        return GetCurrentBrightness();
    }
    int pendingSyncVal = kNoPendingBrightness;
    {
        std::lock_guard<std::mutex> wlock(m_workerMutex);
        int directPending = FindPendingWriteForMonitorLocked(monitorId, isSyncedMode, pendingSyncVal);
        if (directPending != kNoPendingBrightness) {
            return directPending;
        }
    }
    if (pendingSyncVal != kNoPendingBrightness) {
        return GetEffectiveSyncedBrightness(monitorId, pendingSyncVal);
    }
    std::wstring matchedId;
    HANDLE hPhysical = NULL;
    bool isInternal = false;
    bool isHdr = false;
    LUID hdrAdapterId = {};
    UINT32 hdrTargetId = 0;
    bool useLowLevelVcp10 = false;
    std::wstring wmiInstanceName;
    DWORD minBrightness = 0;
    DWORD maxBrightness = 100;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& mon : m_monitors) {
            if (_wcsicmp(mon.id.c_str(), monitorId.c_str()) == 0) {
                if (GetSimMonitorCount() > 0 || mon.ddcBlocked || (g_Settings.disableTurnedOffControl && mon.isPoweredOff)) {
                    int pct = SafeCalcBrightnessPercent(mon.currentBrightness, mon.minBrightness, mon.maxBrightness);
                    g_Settings.SetMonitorCachedBrightness(mon.id, pct);
                    return pct;
                }
                matchedId = mon.id;
                hPhysical = mon.hPhysical;
                isInternal = mon.isInternal;
                isHdr = mon.isHdr;
                hdrAdapterId = mon.hdrAdapterId;
                hdrTargetId = mon.hdrTargetId;
                useLowLevelVcp10 = mon.useLowLevelVcp10;
                wmiInstanceName = mon.wmiInstanceName;
                minBrightness = mon.minBrightness;
                maxBrightness = mon.maxBrightness;
                found = true;
                break;
            }
        }
        if (!found) {
            return m_cachedBrightness;
        }
    }

    std::lock_guard<std::mutex> ioLock(m_ioMutex);
    DWORD minB = 0, curB = 0, maxB = 100;
    bool ok = false;
    if (isHdr) {
        ok = GetHdrSdrWhiteLevelPercent(hdrAdapterId, hdrTargetId, curB);
    } else if (isInternal) {
        ok = GetInternalBrightnessWmi(wmiInstanceName, curB) || GetActiveSchemeBrightness(curB);
    } else {
        bool handleValid = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& mon : m_monitors) {
                if (!mon.isInternal && !mon.isHdr && mon.id == matchedId && mon.hasPhysicalHandle && mon.hPhysical == hPhysical) {
                    handleValid = true;
                    break;
                }
            }
        }
        if (handleValid) {
            ok = GetMonitorBrightnessWithRetry(hPhysical, &minB, &curB, &maxB, useLowLevelVcp10);
        }
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (ok) {
        DWORD effMin = (isInternal || isHdr) ? minBrightness : minB;
        DWORD effMax = (isInternal || isHdr) ? maxBrightness : maxB;
        for (auto& mon : m_monitors) {
            bool same = isInternal
                ? (mon.isInternal && mon.wmiInstanceName == wmiInstanceName)
                : (!mon.isInternal && mon.id == matchedId);
            if (same) {
                mon.currentBrightness = curB;
                if (!mon.isInternal && !mon.isHdr) {
                    mon.minBrightness = minB;
                    mon.maxBrightness = maxB;
                }
                effMin = mon.minBrightness;
                effMax = mon.maxBrightness;
                break;
            }
        }
        int pct = SafeCalcBrightnessPercent(curB, effMin, effMax);
        g_Settings.SetMonitorCachedBrightness(matchedId, pct);
        return pct;
    }
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    const auto cfg = g_Settings.FindMonitorConfig(matchedId);
    return cfg ? cfg->cachedBrightness : m_cachedBrightness;
}

int MonitorManager::GetCachedMonitorBrightnessById(const std::wstring& monitorId) {
    bool isSyncedMode = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
        const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
        if (monitorId.empty() || (!effMainId.empty() && _wcsicmp(monitorId.c_str(), effMainId.c_str()) == 0)) {
            return m_cachedBrightness;
        }
        const auto cfg = g_Settings.FindMonitorConfig(monitorId);
        isSyncedMode = (!cfg || cfg->controlMode == 0);
    }
    int pendingSyncVal = kNoPendingBrightness;
    {
        std::lock_guard<std::mutex> wlock(m_workerMutex);
        int directPending = FindPendingWriteForMonitorLocked(monitorId, isSyncedMode, pendingSyncVal);
        if (directPending != kNoPendingBrightness) {
            return directPending;
        }
    }
    if (pendingSyncVal != kNoPendingBrightness) {
        return GetEffectiveSyncedBrightness(monitorId, pendingSyncVal);
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& mon : m_monitors) {
        if (_wcsicmp(mon.id.c_str(), monitorId.c_str()) == 0) {
            return SafeCalcBrightnessPercent(mon.currentBrightness, mon.minBrightness, mon.maxBrightness);
        }
    }
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    const auto cfg = g_Settings.FindMonitorConfig(monitorId);
    return cfg ? cfg->cachedBrightness : m_cachedBrightness;
}

std::wstring MonitorManager::GetEffectiveMainMonitorIdLocked() const {
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    if (m_monitors.empty()) {
        return g_Settings.mainMonitorId;
    }
    if (!g_Settings.mainMonitorId.empty()) {
        for (const auto& mon : m_monitors) {
            if (_wcsicmp(mon.id.c_str(), g_Settings.mainMonitorId.c_str()) == 0) {
                return g_Settings.mainMonitorId;
            }
        }
    }
    for (const auto& mon : m_monitors) {
        if (mon.isPrimary && !mon.ddcBlocked) {
            return mon.id;
        }
    }
    for (const auto& mon : m_monitors) {
        if (!mon.ddcBlocked) {
            return mon.id;
        }
    }
    return m_monitors[0].id;
}

std::wstring MonitorManager::GetEffectiveMainMonitorId() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return GetEffectiveMainMonitorIdLocked();
}

void MonitorManager::GetSyncFirstHitBoundsLocked(int& outFirstHit100, int& outFirstHit0) const {
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
    outFirstHit100 = 100;
    outFirstHit0 = 0;
    bool anySet = false;
    for (const auto& mon : m_monitors) {
        if (mon.ddcBlocked) continue;
        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
        if (cfg && !cfg->enabled) continue;
        if (g_Settings.disableTurnedOffControl && mon.isPoweredOff) continue;
        bool isMain = (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
        int mode = cfg ? cfg->controlMode : 0;
        if (!isMain && (mode != 0 || !cfg)) continue;

        int monMin = cfg ? (std::clamp)(cfg->minBrightnessPct, 0, 100) : 0;
        int monMax = cfg ? (std::clamp)(cfg->maxBrightnessPct, 0, 100) : 100;
        if (monMin > monMax) monMin = monMax;

        int off = (isMain || !cfg) ? 0 : cfg->offset;
        int hitMax = monMax - off;
        int hitMin = monMin - off;
        if (!anySet) {
            outFirstHit100 = hitMax;
            outFirstHit0 = hitMin;
            anySet = true;
        } else {
            if (hitMax < outFirstHit100) outFirstHit100 = hitMax;
            if (hitMin > outFirstHit0) outFirstHit0 = hitMin;
        }
    }
}

int MonitorManager::GetEffectiveSyncedBrightnessLocked(const std::wstring& monitorId, int baseBrightness) const {
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
    int firstHit100 = 100, firstHit0 = 0;
    GetSyncFirstHitBoundsLocked(firstHit100, firstHit0);

    bool isMain = (_wcsicmp(monitorId.c_str(), effMainId.c_str()) == 0);
    const auto cfg = g_Settings.FindMonitorConfig(monitorId);
    int monMin = cfg ? (std::clamp)(cfg->minBrightnessPct, 0, 100) : 0;
    int monMax = cfg ? (std::clamp)(cfg->maxBrightnessPct, 0, 100) : 100;
    if (monMin > monMax) monMin = monMax;

    int off = (isMain || !cfg) ? 0 : cfg->offset;
    bool osMax = cfg ? cfg->syncOverscrollMax : true;
    bool osMin = cfg ? cfg->syncOverscrollMin : true;

    int effBase = baseBrightness;
    if (!osMax && effBase > firstHit100) effBase = firstHit100;
    if (!osMin && effBase < firstHit0) effBase = firstHit0;
    return (std::clamp)(effBase + off, monMin, monMax);
}

int MonitorManager::GetEffectiveSyncedBrightness(const std::wstring& monitorId, int baseBrightness) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return GetEffectiveSyncedBrightnessLocked(monitorId, baseBrightness);
}

void MonitorManager::GetTargetBounds(const std::wstring& targetMonitorId, int& outMin, int& outMax) const {
    outMin = 0;
    outMax = 100;

    std::lock_guard<std::mutex> lock(m_mutex);
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
    bool isSyncTarget = targetMonitorId.empty() || _wcsicmp(targetMonitorId.c_str(), L"__SYNC__") == 0;
    if (!isSyncTarget && _wcsicmp(targetMonitorId.c_str(), effMainId.c_str()) == 0) {
        const auto mainCfg = g_Settings.FindMonitorConfig(effMainId);
        if (!mainCfg || mainCfg->controlMode == 0) {
            isSyncTarget = true;
        }
    }
    if (!isSyncTarget) {
        const auto cfg = g_Settings.FindMonitorConfig(targetMonitorId);
        if (cfg) {
            outMin = (std::clamp)(cfg->minBrightnessPct, 0, 100);
            outMax = (std::clamp)(cfg->maxBrightnessPct, 0, 100);
            if (outMin > outMax) outMin = outMax;
        }
        return;
    }

    int firstHit100 = 100, firstHit0 = 0;
    GetSyncFirstHitBoundsLocked(firstHit100, firstHit0);

    bool anyBoundSet = false;
    int maxBound = firstHit100;
    int minBound = firstHit0;

    // Each synced display (including Main) contributes the max/min base it can use:
    // if overscroll is enabled for that display, it can go until that display reaches its max/min limit;
    // if overscroll is disabled for that display, it stops at firstHit100/firstHit0.
    for (const auto& mon : m_monitors) {
        if (mon.ddcBlocked) continue;
        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
        if (cfg && !cfg->enabled) continue;
        if (g_Settings.disableTurnedOffControl && mon.isPoweredOff) continue;
        bool isMain = (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
        int mode = cfg ? cfg->controlMode : 0;
        if (!isMain && (mode != 0 || !cfg)) continue;

        int monMin = cfg ? (std::clamp)(cfg->minBrightnessPct, 0, 100) : 0;
        int monMax = cfg ? (std::clamp)(cfg->maxBrightnessPct, 0, 100) : 100;
        if (monMin > monMax) monMin = monMax;

        int off = (isMain || !cfg) ? 0 : cfg->offset;
        bool osMax = cfg ? cfg->syncOverscrollMax : true;
        bool osMin = cfg ? cfg->syncOverscrollMin : true;
        int dispMax = osMax ? (monMax - off) : firstHit100;
        int dispMin = osMin ? (monMin - off) : firstHit0;
        if (!anyBoundSet) {
            maxBound = dispMax;
            minBound = dispMin;
            anyBoundSet = true;
        } else {
            if (dispMax > maxBound) maxBound = dispMax;
            if (dispMin < minBound) minBound = dispMin;
        }
    }
    if (anyBoundSet) {
        outMax = maxBound;
        outMin = minBound;
    }
    if (outMin > outMax) {
        outMin = 0;
        outMax = 100;
    }
}

int MonitorManager::GetTargetControlBrightness(const std::wstring& targetMonitorId) {
    bool isSyncTarget = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
        const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
        isSyncTarget = targetMonitorId.empty() || _wcsicmp(targetMonitorId.c_str(), L"__SYNC__") == 0;
        if (!isSyncTarget && _wcsicmp(targetMonitorId.c_str(), effMainId.c_str()) == 0) {
            const auto mainCfg = g_Settings.FindMonitorConfig(effMainId);
            if (!mainCfg || mainCfg->controlMode == 0) {
                isSyncTarget = true;
            }
        }
    }
    if (isSyncTarget) {
        int minB = 0, maxB = 100;
        GetTargetBounds(targetMonitorId, minB, maxB);
        std::lock_guard<std::mutex> lock(m_mutex);
        return (std::clamp)(m_syncBaseBrightness, minB, maxB);
    }
    return GetCachedMonitorBrightnessById(targetMonitorId);
}

std::vector<BrightnessChangeEntry> MonitorManager::GetChangedMonitorsForTarget(const std::wstring& targetMonitorId, int targetBrightness) const {
    std::vector<BrightnessChangeEntry> result;

    std::lock_guard<std::mutex> lock(m_mutex);
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
    bool isSyncTarget = targetMonitorId.empty() || _wcsicmp(targetMonitorId.c_str(), L"__SYNC__") == 0;
    if (!isSyncTarget && _wcsicmp(targetMonitorId.c_str(), effMainId.c_str()) == 0) {
        const auto mainCfg = g_Settings.FindMonitorConfig(effMainId);
        if (!mainCfg || mainCfg->controlMode == 0) {
            isSyncTarget = true;
        }
    }

    bool isOverlayDark = ThemeHelper::IsOverlayInDarkMode(g_Settings.overlayTheme);
    for (const auto& mon : m_monitors) {
        if (mon.ddcBlocked) continue;
        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
        bool enabled = cfg ? cfg->enabled : true;
        if (!enabled) continue;
        if (g_Settings.disableTurnedOffControl && mon.isPoweredOff) continue;

        bool isMain = (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
        int mode = cfg ? cfg->controlMode : 0;

        if (isSyncTarget) {
            if (!isMain && mode != 0) continue; // Skip Separate non-main monitors
            int effB = GetEffectiveSyncedBrightnessLocked(mon.id, targetBrightness);
            const auto& effCfg = g_Settings.GetEffectiveMonitorConfig(mon.id);
            COLORREF osdCol = (effCfg.overlayUseDualColors && isOverlayDark) ? effCfg.overlayAccentColorDark : effCfg.overlayAccentColor;
            std::wstring dispName = (cfg && !cfg->customName.empty()) ? cfg->customName : AppSettings::SanitizeMonitorName(mon.friendlyName);
            if (dispName.empty()) dispName = mon.id;
            result.push_back({ mon.id, dispName, effB, effCfg.overlayUseWindowsAccent, osdCol, mon.isPoweredOff });
        } else {
            if (_wcsicmp(mon.id.c_str(), targetMonitorId.c_str()) != 0) continue;
            int effB = cfg ? (std::clamp)(targetBrightness, (std::min)(cfg->minBrightnessPct, cfg->maxBrightnessPct), (std::max)(cfg->minBrightnessPct, cfg->maxBrightnessPct)) : targetBrightness;
            const auto& effCfg = g_Settings.GetEffectiveMonitorConfig(mon.id);
            COLORREF osdCol = (effCfg.overlayUseDualColors && isOverlayDark) ? effCfg.overlayAccentColorDark : effCfg.overlayAccentColor;
            std::wstring dispName = (cfg && !cfg->customName.empty()) ? cfg->customName : AppSettings::SanitizeMonitorName(mon.friendlyName);
            if (dispName.empty()) dispName = mon.id;
            result.push_back({ mon.id, dispName, effB, effCfg.overlayUseWindowsAccent, osdCol, mon.isPoweredOff });
        }
    }
    return result;
}

bool MonitorManager::SetMonitorBrightnessTarget(const std::wstring& targetMonitorId, int brightness, bool async, bool cancelGradual) {
    if (cancelGradual && !ScheduleManager::IsApplyingGradualStep()) {
        ScheduleManager::CancelGradualTransition(targetMonitorId);
    }
    int minB = 0, maxB = 100;
    GetTargetBounds(targetMonitorId, minB, maxB);
    brightness = (std::clamp)(brightness, minB, maxB);

    bool isSyncTarget = targetMonitorId.empty() || _wcsicmp(targetMonitorId.c_str(), L"__SYNC__") == 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
        const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
        if (!isSyncTarget && _wcsicmp(targetMonitorId.c_str(), effMainId.c_str()) == 0) {
            const auto mainCfg = g_Settings.FindMonitorConfig(effMainId);
            if (!mainCfg || mainCfg->controlMode == 0) {
                isSyncTarget = true;
            }
        }
        if (isSyncTarget) {
            m_syncBaseBrightness = brightness;
            m_cachedBrightness = !effMainId.empty()
                ? (std::clamp)(GetEffectiveSyncedBrightnessLocked(effMainId, brightness), 0, 100)
                : (std::clamp)(brightness, 0, 100);
            g_Settings.cachedBrightness = m_cachedBrightness;
            if (!effMainId.empty()) {
                g_Settings.SetMonitorCachedBrightness(effMainId, m_cachedBrightness);
            }
        } else {
            g_Settings.SetMonitorCachedBrightness(targetMonitorId, brightness);
        }
    }

    if (async) {
        {
            std::lock_guard<std::mutex> lock(m_workerMutex);
            m_hasPendingWrite = true;
            std::wstring normId = isSyncTarget ? L"" : targetMonitorId;
            bool updated = false;
            for (auto& pw : m_pendingWrites) {
                if (_wcsicmp(pw.targetId.c_str(), normId.c_str()) == 0) {
                    pw.brightness = brightness;
                    updated = true;
                    break;
                }
            }
            if (!updated) {
                m_pendingWrites.push_back({ normId, brightness });
            }
        }
        m_workerCv.notify_one();
        return true;
    }

    // Synchronous execution path (fallback or shutdown)
    bool needEnum = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        needEnum = (!m_driverAvailable || m_monitors.empty());
    }
    if (needEnum) {
        EnumMonitorsInternal();
    }

    struct SyncTarget {
        std::wstring id;
        std::wstring friendlyName;
        HANDLE hPhysical;
        bool isInternal;
        bool isHdr;
        LUID hdrAdapterId;
        UINT32 hdrTargetId;
        bool useLowLevelVcp10;
        std::wstring wmiInstanceName;
        DWORD targetVal;
        int rawPercent;
    };
    std::vector<SyncTarget> syncTargets;
    bool isSim = (GetSimMonitorCount() > 0);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_driverAvailable || m_monitors.empty()) {
            return false;
        }
        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
        const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
        for (auto& mon : m_monitors) {
            if (mon.ddcBlocked) continue;
            const auto cfg = g_Settings.FindMonitorConfig(mon.id);
            if (cfg && !cfg->enabled) continue;
            if (g_Settings.disableTurnedOffControl && mon.isPoweredOff) continue;

            bool isMain = (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
            int mode = cfg ? cfg->controlMode : 0;
            int effB = brightness;

            if (isSyncTarget) {
                if (!isMain && mode != 0) continue;
                effB = GetEffectiveSyncedBrightnessLocked(mon.id, brightness);
            } else {
                if (_wcsicmp(mon.id.c_str(), targetMonitorId.c_str()) != 0) continue;
                if (cfg) effB = (std::clamp)(effB, (std::min)(cfg->minBrightnessPct, cfg->maxBrightnessPct), (std::max)(cfg->minBrightnessPct, cfg->maxBrightnessPct));
            }

            DWORD targetVal = CalcRawBrightnessFromPercent(effB, mon.minBrightness, mon.maxBrightness);
            if (isSim) {
                mon.currentBrightness = targetVal;
            } else if (mon.isInternal && !mon.isHdr) {
                targetVal = SnapToWmiLevels(targetVal, mon.wmiBrightnessLevels);
            }
            syncTargets.push_back({ mon.id, mon.friendlyName, mon.hPhysical, mon.isInternal, mon.isHdr, mon.hdrAdapterId, mon.hdrTargetId, mon.useLowLevelVcp10, mon.wmiInstanceName, targetVal, effB });
        }
    }

    ScopedComInit comSync;
    Microsoft::WRL::ComPtr<IWbemServices> pWmiSync;

    bool allSuccess = true;
    bool anySuccess = false;
    bool anyConfirmedOff = false;
    std::lock_guard<std::mutex> ioLock(m_ioMutex);
    for (const auto& tgt : syncTargets) {
        bool targetOk = false;
        if (isSim) {
            NotifySimulatedWrite(tgt.friendlyName.empty() ? tgt.id : tgt.friendlyName, tgt.isInternal, tgt.targetVal);
            targetOk = true;
        } else if (tgt.isHdr) {
            if (!SetHdrSdrWhiteLevelPercent(tgt.hdrAdapterId, tgt.hdrTargetId, tgt.targetVal)) {
                allSuccess = false;
            } else {
                targetOk = true;
            }
        } else if (tgt.isInternal) {
            RecordAppInternalWrite(static_cast<int>(tgt.targetVal));
            if (tgt.rawPercent != static_cast<int>(tgt.targetVal)) {
                RecordAppInternalWrite(tgt.rawPercent);
            }
            // Prefer targeted WMI write for live per-panel brightness, then sync the active power scheme.
            // Fall back to power scheme if WMI is unavailable or fails.
            if (ConnectWmiServices(pWmiSync) && SetInternalBrightnessWmi(pWmiSync.Get(), tgt.wmiInstanceName, tgt.targetVal)) {
                targetOk = true;
                SyncActivePowerSchemeBrightness(tgt.targetVal);
            } else if (SyncActivePowerSchemeBrightness(tgt.targetVal)) {
                targetOk = true;
            } else {
                allSuccess = false;
            }
        } else {
            bool handleValid = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                for (const auto& mon : m_monitors) {
                    if (!mon.isInternal && !mon.isHdr && mon.id == tgt.id && mon.hasPhysicalHandle && mon.hPhysical == tgt.hPhysical) {
                        handleValid = true;
                        break;
                    }
                }
            }
            if (!handleValid || !SetMonitorBrightnessWithRetry(tgt.hPhysical, tgt.targetVal, tgt.useLowLevelVcp10)) {
                allSuccess = false;
                if (handleValid && IsExternalMonitorPoweredOffVcp(tgt.hPhysical)) {
                    anyConfirmedOff = true;
                }
            } else {
                targetOk = true;
            }
        }
        if (targetOk) {
            anySuccess = true;
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto& mon : m_monitors) {
                if (isSim ? (_wcsicmp(mon.id.c_str(), tgt.id.c_str()) == 0)
                          : (tgt.isInternal ? (mon.isInternal && mon.wmiInstanceName == tgt.wmiInstanceName)
                                            : (!mon.isInternal && mon.id == tgt.id))) {
                    mon.currentBrightness = tgt.targetVal;
                    mon.consecutiveWriteFailures = 0;
                    break;
                }
            }
        }
    }

    if (!syncTargets.empty()) {
        if (anySuccess) {
            m_consecutiveFailures = 0;
        } else if (!anyConfirmedOff) {
            int fails = ++m_consecutiveFailures;
            // Match WorkerLoop: require 3 consecutive operations where all targets fail before declaring driver unavailable
            if (fails >= 3) {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_driverAvailable = false;
            }
        }
    }

    return allSuccess;
}

void MonitorManager::WorkerLoop() {
    ScopedComInit comWorker;
    Microsoft::WRL::ComPtr<IWbemServices> pWmiSvc;

    while (true) {
        int targetBrightness = kNoPendingBrightness;
        std::wstring targetMonitorId;
        bool doReinit = false;
        bool doPowerCheck = false;

        {
            std::unique_lock<std::mutex> lock(m_workerMutex);
            while (true) {
                if (m_stopWorker || m_pendingPowerCheck) {
                    break;
                }
                if (m_pendingReinit) {
                    ULONGLONG now = GetTickCount64();
                    if (now >= m_pendingReinitDueTick) {
                        break;
                    }
                    if (!m_pendingWrites.empty()) {
                        break;
                    }
                    m_workerCv.wait_for(lock, std::chrono::milliseconds(m_pendingReinitDueTick - now));
                    continue;
                }
                if (!m_pendingWrites.empty()) {
                    break;
                }
                m_workerCv.wait(lock);
            }

            if (m_stopWorker) {
                break;
            }

            if (m_pendingReinit && GetTickCount64() >= m_pendingReinitDueTick) {
                m_pendingReinit = false;
                m_pendingReinitDueTick = 0;
                doReinit = true;
            }

            if (!m_pendingWrites.empty()) {
                targetBrightness = m_pendingWrites.front().brightness;
                targetMonitorId = m_pendingWrites.front().targetId;
                m_pendingWrites.erase(m_pendingWrites.begin());
                m_activeWriteBrightness = targetBrightness;
                m_activeWriteTargetId = targetMonitorId;
            }

            if (m_pendingPowerCheck && !doReinit && targetBrightness == kNoPendingBrightness) {
                m_pendingPowerCheck = false;
                doPowerCheck = true;
            }
        }

        if (doReinit) {
            EnumMonitorsInternal();
            UpdateFnSyncListener();
        } else if (doPowerCheck && targetBrightness == kNoPendingBrightness && GetSimMonitorCount() <= 0) {
            bool monitorsChanged = false;
            bool shouldReenumUnresponsive = false;
            if (m_hasUnresponsiveMonitor.load()) {
                std::lock_guard<std::mutex> lock(m_mutex);
                shouldReenumUnresponsive = (GetTickCount64() >= m_nextUnresponsiveReenumTick);
            }
            if (shouldReenumUnresponsive) {
                std::vector<std::wstring> prevIds;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    for (const auto& mon : m_monitors) prevIds.push_back(mon.id);
                }
                EnumMonitorsInternal();
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_monitors.size() != prevIds.size()) {
                        monitorsChanged = true;
                    } else {
                        for (size_t i = 0; i < prevIds.size(); ++i) {
                            if (_wcsicmp(m_monitors[i].id.c_str(), prevIds[i].c_str()) != 0) {
                                monitorsChanged = true;
                                break;
                            }
                        }
                    }
                }
                if (monitorsChanged) {
                    UpdateFnSyncListener();
                }
            }
            struct ExtCheck {
                std::wstring id;
                HANDLE hPhysical;
            };
            std::vector<ExtCheck> toCheck;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                for (const auto& mon : m_monitors) {
                    if (!mon.isInternal && !mon.isHdr && !mon.ddcBlocked && mon.hasPhysicalHandle) {
                        toCheck.push_back({ mon.id, mon.hPhysical });
                    }
                }
            }
            bool anyChanged = false;
            ULONGLONG checkNow = GetTickCount64();
            for (const auto& item : toCheck) {
                bool isOff = false;
                bool handleValid = false;
                {
                    std::lock_guard<std::mutex> ioLock(m_ioMutex);
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        for (const auto& mon : m_monitors) {
                            if (!mon.isInternal && !mon.isHdr && !mon.ddcBlocked && mon.hasPhysicalHandle && mon.hPhysical == item.hPhysical) {
                                handleValid = true;
                                break;
                            }
                        }
                    }
                    if (handleValid) {
                        isOff = IsExternalMonitorPoweredOffVcp(item.hPhysical);
                    }
                }
                if (!handleValid) {
                    continue;
                }
                std::lock_guard<std::mutex> lock(m_mutex);
                for (auto& mon : m_monitors) {
                    if (!mon.isInternal && !mon.isHdr && mon.hasPhysicalHandle && mon.id == item.id && mon.hPhysical == item.hPhysical) {
                        mon.lastPowerCheckTick = checkNow;
                        if (mon.isPoweredOff != isOff) {
                            mon.isPoweredOff = isOff;
                            anyChanged = true;
                        }
                        if (!isOff) {
                            mon.consecutiveWriteFailures = 0;
                        }
                        break;
                    }
                }
            }
            if (monitorsChanged || anyChanged) {
                HWND hMain = FindWindowW(L"ClickBrightness_MessageWndClass", L"ClickBrightness_HiddenMsgWindow");
                if (!hMain) hMain = FindWindowW(L"ClickBrightness_MessageWndClass", NULL);
                if (hMain) {
                    PostMessageW(hMain, WM_APP_POWER_STATE_UPDATED, monitorsChanged ? 1 : 0, 0);
                }
            }
        }

        if (targetBrightness != kNoPendingBrightness) {
            if (!m_displayPoweredOn.load() || m_isRemoteSession.load()) {
                std::lock_guard<std::mutex> lock(m_workerMutex);
                m_activeWriteBrightness = kNoPendingBrightness;
                m_activeWriteTargetId.clear();
                if (m_pendingWrites.empty()) {
                    m_hasPendingWrite = false;
                }
                continue;
            }
            struct MonTarget {
                std::wstring id;
                std::wstring friendlyName;
                HANDLE hPhysical;
                bool isInternal;
                bool isHdr;
                LUID hdrAdapterId;
                UINT32 hdrTargetId;
                bool useLowLevelVcp10;
                std::wstring wmiInstanceName;
                DWORD targetVal;
                int rawPercent;
            };
            std::vector<MonTarget> targets;
            bool isSim = (GetSimMonitorCount() > 0);

            {
                std::unique_lock<std::mutex> lock(m_mutex);
                if (!m_driverAvailable || m_monitors.empty()) {
                    lock.unlock();
                    EnumMonitorsInternal();
                    lock.lock();
                }
                if (m_driverAvailable && !m_monitors.empty()) {
                    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
                    const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
                    bool isSyncTarget = targetMonitorId.empty();
                    for (const auto& mon : m_monitors) {
                        if (mon.ddcBlocked) continue;
                        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
                        if (cfg && !cfg->enabled) continue;
                        if (g_Settings.disableTurnedOffControl && mon.isPoweredOff) continue;

                        bool isMain = (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
                        int mode = cfg ? cfg->controlMode : 0;
                        int effB = targetBrightness;

                        if (isSyncTarget) {
                            if (!isMain && mode != 0) continue;
                            effB = GetEffectiveSyncedBrightnessLocked(mon.id, targetBrightness);
                        } else {
                            if (_wcsicmp(mon.id.c_str(), targetMonitorId.c_str()) != 0) continue;
                            if (cfg) effB = (std::clamp)(effB, (std::min)(cfg->minBrightnessPct, cfg->maxBrightnessPct), (std::max)(cfg->minBrightnessPct, cfg->maxBrightnessPct));
                        }

                        DWORD targetVal = CalcRawBrightnessFromPercent(effB, mon.minBrightness, mon.maxBrightness);
                        if (mon.isInternal && !mon.isHdr && !isSim) {
                            targetVal = SnapToWmiLevels(targetVal, mon.wmiBrightnessLevels);
                        }
                        targets.push_back({ mon.id, mon.friendlyName, mon.hPhysical, mon.isInternal, mon.isHdr, mon.hdrAdapterId, mon.hdrTargetId, mon.useLowLevelVcp10, mon.wmiInstanceName, targetVal, effB });
                    }
                }
            }

            bool anySuccess = false;
            bool anyConfirmedOff = false;
            bool coalescedAbort = false;
            bool abortedForReinit = false;
            for (const auto& tgt : targets) {
                // Check if a newer target brightness arrived while writing or worker is stopping
                {
                    std::lock_guard<std::mutex> lock(m_workerMutex);
                    if (m_stopWorker || HasPendingWriteForTargetLocked(targetMonitorId) ||
                        (m_pendingReinit && GetTickCount64() >= m_pendingReinitDueTick)) {
                        // Coalesce: abort remaining old writes to immediately handle new target or due reinit
                        abortedForReinit = (!m_stopWorker && m_pendingReinit && GetTickCount64() >= m_pendingReinitDueTick && !HasPendingWriteForTargetLocked(targetMonitorId));
                        coalescedAbort = true;
                        break;
                    }
                }

                // Helper to verify the monitor handle is still valid under m_mutex (call while holding m_ioMutex)
                auto isTargetStillValid = [&]() -> bool {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    for (const auto& mon : m_monitors) {
                        if (isSim ? (_wcsicmp(mon.id.c_str(), tgt.id.c_str()) == 0)
                                  : (tgt.isInternal ? (mon.isInternal && mon.isHdr == tgt.isHdr && mon.wmiInstanceName == tgt.wmiInstanceName)
                                                    : (!mon.isInternal && mon.id == tgt.id &&
                                                       (tgt.isHdr ? mon.isHdr
                                                                  : (!mon.isHdr && mon.hasPhysicalHandle && mon.hPhysical == tgt.hPhysical))))) {
                            return true;
                        }
                    }
                    return false;
                };

                bool ok = false;
                bool handleValid = false;
                {
                    std::unique_lock<std::mutex> ioLock(m_ioMutex);
                    handleValid = isTargetStillValid();
                    if (!handleValid) {
                        coalescedAbort = true;
                        break;
                    }

                    if (isSim) {
                        ok = true;
                        NotifySimulatedWrite(tgt.friendlyName.empty() ? tgt.id : tgt.friendlyName, tgt.isInternal, tgt.targetVal);
                    } else if (tgt.isHdr) {
                        ok = SetHdrSdrWhiteLevelPercent(tgt.hdrAdapterId, tgt.hdrTargetId, tgt.targetVal);
                    } else if (tgt.isInternal) {
                        RecordAppInternalWrite(static_cast<int>(tgt.targetVal));
                        if (tgt.rawPercent != static_cast<int>(tgt.targetVal)) {
                            RecordAppInternalWrite(tgt.rawPercent);
                        }
                        // Prefer targeted WMI write for live per-panel brightness, then sync the active power scheme.
                        // Fall back to power scheme if WMI is unavailable or fails.
                        if (ConnectWmiServices(pWmiSvc) && SetInternalBrightnessWmi(pWmiSvc.Get(), tgt.wmiInstanceName, tgt.targetVal)) {
                            ok = true;
                            SyncActivePowerSchemeBrightness(tgt.targetVal);
                        } else {
                            pWmiSvc.Reset();
                            if (ConnectWmiServices(pWmiSvc) && SetInternalBrightnessWmi(pWmiSvc.Get(), tgt.wmiInstanceName, tgt.targetVal)) {
                                ok = true;
                                SyncActivePowerSchemeBrightness(tgt.targetVal);
                            } else if (SyncActivePowerSchemeBrightness(tgt.targetVal)) {
                                ok = true;
                            }
                        }
                    } else {
                        ok = SetPhysicalBrightnessRaw(tgt.hPhysical, tgt.targetVal, tgt.useLowLevelVcp10);
                        if (!ok) {
                            DWORD err = GetLastError();
                            if (IsMonitorHandleGoneError(err)) {
                                std::lock_guard<std::mutex> lock(m_workerMutex);
                                m_pendingReinit = true;
                                m_pendingReinitDueTick = 0;
                            } else {
                                // Immediate 1-time retry for transient I2C/checksum errors, then progressive backoff
                                if (IsTransientDdcCiError(err)) {
                                    ok = SetPhysicalBrightnessRaw(tgt.hPhysical, tgt.targetVal, tgt.useLowLevelVcp10);
                                }
                                bool aborted = false;
                                if (!ok) {
                                    const int retryDelaysMs[] = { 25, 120 };
                                    for (int delayMs : retryDelaysMs) {
                                        ioLock.unlock();
                                        Sleep(delayMs);
                                        {
                                            std::lock_guard<std::mutex> lock(m_workerMutex);
                                            if (m_stopWorker || HasPendingWriteForTargetLocked(targetMonitorId) ||
                                                (m_pendingReinit && GetTickCount64() >= m_pendingReinitDueTick)) {
                                                abortedForReinit = (!m_stopWorker && m_pendingReinit && GetTickCount64() >= m_pendingReinitDueTick && !HasPendingWriteForTargetLocked(targetMonitorId));
                                                aborted = true;
                                                ioLock.lock();
                                                break;
                                            }
                                        }
                                        ioLock.lock();
                                        if (!isTargetStillValid()) {
                                            handleValid = false;
                                            break;
                                        }
                                        ok = SetPhysicalBrightnessRaw(tgt.hPhysical, tgt.targetVal, tgt.useLowLevelVcp10);
                                        if (ok) break;
                                        if (IsMonitorHandleGoneError(GetLastError())) {
                                            std::lock_guard<std::mutex> lock(m_workerMutex);
                                            m_pendingReinit = true;
                                            m_pendingReinitDueTick = 0;
                                            break;
                                        }
                                    }
                                }
                                if (aborted) {
                                    coalescedAbort = true;
                                    ioLock.unlock();
                                    break;
                                }
                            }
                        }
                    }

                    if (!handleValid) {
                        coalescedAbort = true;
                        break;
                    }

                    bool powerStateChanged = false;
                    if (ok) {
                        anySuccess = true;
                        bool isOff = false;
                        bool didPowerCheck = false;
                        ULONGLONG nowTick = GetTickCount64();
                        if (!tgt.isInternal && !tgt.isHdr && !isSim) {
                            bool shouldCheck = false;
                            {
                                std::lock_guard<std::mutex> lock(m_mutex);
                                for (const auto& mon : m_monitors) {
                                    if (!mon.isInternal && !mon.isHdr && mon.id == tgt.id) {
                                        shouldCheck = (mon.isPoweredOff || (nowTick - mon.lastPowerCheckTick >= 1500));
                                        break;
                                    }
                                }
                            }
                            if (shouldCheck) {
                                isOff = IsExternalMonitorPoweredOffVcp(tgt.hPhysical);
                                didPowerCheck = true;
                            }
                        }
                        std::lock_guard<std::mutex> lock(m_mutex);
                        for (auto& mon : m_monitors) {
                            if (isSim ? (_wcsicmp(mon.id.c_str(), tgt.id.c_str()) == 0)
                                      : (tgt.isInternal ? (mon.isInternal && mon.wmiInstanceName == tgt.wmiInstanceName)
                                                        : (!mon.isInternal && mon.id == tgt.id))) {
                                mon.currentBrightness = tgt.targetVal;
                                if (didPowerCheck) {
                                    mon.lastPowerCheckTick = nowTick;
                                    if (mon.isPoweredOff != isOff) {
                                        mon.isPoweredOff = isOff;
                                        powerStateChanged = true;
                                    }
                                }
                                mon.consecutiveWriteFailures = 0;
                                break;
                            }
                        }
                    } else if (!tgt.isInternal && !tgt.isHdr && !isSim) {
                        bool vcpOff = IsExternalMonitorPoweredOffVcp(tgt.hPhysical);
                        if (vcpOff) {
                            anyConfirmedOff = true;
                        }
                        std::lock_guard<std::mutex> lock(m_mutex);
                        for (auto& mon : m_monitors) {
                            if (!mon.isInternal && !mon.isHdr && mon.id == tgt.id) {
                                mon.consecutiveWriteFailures++;
                                // Only mark powered off when VCP 0xD6 explicitly reports standby/off,
                                // avoiding false positives from transient I2C/KVM write hiccups.
                                if (vcpOff && !mon.isPoweredOff) {
                                    mon.isPoweredOff = true;
                                    powerStateChanged = true;
                                }
                                break;
                            }
                        }
                    }
                    ioLock.unlock();
                    if (powerStateChanged) {
                        HWND hMain = FindWindowW(L"ClickBrightness_MessageWndClass", L"ClickBrightness_HiddenMsgWindow");
                        if (!hMain) hMain = FindWindowW(L"ClickBrightness_MessageWndClass", NULL);
                        if (hMain) {
                            PostMessageW(hMain, WM_APP_POWER_STATE_UPDATED, 0, 0);
                        }
                    }
                }
            }

            if (!targets.empty() && !coalescedAbort) {
                if (anySuccess) {
                    m_consecutiveFailures = 0;
                } else if (!anyConfirmedOff) {
                    int fails = ++m_consecutiveFailures;
                    // Require 3 consecutive operations where all targets fail before declaring driver unavailable
                    if (fails >= 3) {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_driverAvailable = false;
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lock(m_workerMutex);
                if (abortedForReinit && !m_stopWorker && !HasPendingWriteForTargetLocked(targetMonitorId)) {
                    m_pendingWrites.push_back({ targetMonitorId, targetBrightness });
                }
                m_activeWriteBrightness = kNoPendingBrightness;
                m_activeWriteTargetId.clear();
                m_hasPendingWrite = !m_pendingWrites.empty();
            }
        }
    }
}

bool MonitorManager::IsMonitorPoweredOff(const std::wstring& monitorId) const {
    if (monitorId.empty()) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& mon : m_monitors) {
        if (_wcsicmp(mon.id.c_str(), monitorId.c_str()) == 0) {
            return mon.isPoweredOff;
        }
    }
    return false;
}

void MonitorManager::RefreshExternalPowerStatesAsync() {
    if (m_sessionLocked.load() || m_isRemoteSession.load()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        m_pendingPowerCheck = true;
    }
    m_workerCv.notify_one();
}

void MonitorManager::SetSessionLocked(bool locked) {
    m_sessionLocked = locked;
}

void MonitorManager::UpdateRemoteSessionState() {
    m_isRemoteSession = (GetSystemMetrics(SM_REMOTESESSION) != 0);
}

void MonitorManager::OnDisplayChanged() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_unresponsiveEnumAttempts = 0;
        m_nextUnresponsiveReenumTick = 0;
    }
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        m_pendingReinit = true;
        m_pendingReinitDueTick = GetTickCount64() + 300;
    }
    m_workerCv.notify_one();
}

void MonitorManager::OnPowerSuspend() {
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        m_pendingWrites.clear();
        m_hasPendingWrite = false;
        m_pendingReinit = false;
        m_pendingReinitDueTick = 0;
    }
    std::lock_guard<std::mutex> enumLock(m_enumMutex);
    std::lock_guard<std::mutex> ioLock(m_ioMutex);
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_rawMonitors.empty()) {
        DestroyPhysicalMonitors((DWORD)m_rawMonitors.size(), m_rawMonitors.data());
        m_rawMonitors.clear();
    }
    m_monitors.clear();
    m_driverAvailable = false;
    m_unresponsiveEnumAttempts = 0;
    m_nextUnresponsiveReenumTick = 0;
    m_lastObservedMainBrightness = -1;
}

void MonitorManager::OnPowerResume() {
    m_displayPoweredOn = true;
    m_displayDimmed = false;
    m_pendingPostResumeRetry = true;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_unresponsiveEnumAttempts = 0;
        m_nextUnresponsiveReenumTick = 0;
    }
    {
        std::lock_guard<std::mutex> lock(m_workerMutex);
        m_pendingReinit = true;
        m_pendingReinitDueTick = GetTickCount64() + 500;
    }
    m_workerCv.notify_one();
}

void MonitorManager::OnDisplayPowerOff() {
    m_displayPoweredOn = false;
    m_displayDimmed = false;
    std::lock_guard<std::mutex> lock(m_workerMutex);
    m_pendingWrites.clear();
    m_hasPendingWrite = false;
}

void MonitorManager::OnDisplayDimmed() {
    if (m_displayPoweredOn.load()) {
        m_displayDimmed = true;
    }
}

void MonitorManager::OnDisplayPowerOn() {
    m_displayDimmed = false;
    if (!m_displayPoweredOn.load()) {
        m_displayPoweredOn = true;
        m_pendingPostResumeRetry = true;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_unresponsiveEnumAttempts = 0;
            m_nextUnresponsiveReenumTick = 0;
        }
        std::lock_guard<std::mutex> lock(m_workerMutex);
        m_pendingReinit = true;
        m_pendingReinitDueTick = GetTickCount64() + 500;
        m_workerCv.notify_one();
    }
}

bool MonitorManager::IsMainDisplayInternal() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
    for (const auto& mon : m_monitors) {
        if (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0) {
            return mon.isInternal;
        }
    }
    return false;
}

int MonitorManager::OnMainMonitorChanged() {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    for (const auto& mon : m_monitors) {
        if (_wcsicmp(mon.id.c_str(), g_Settings.mainMonitorId.c_str()) == 0) {
            int pct = SafeCalcBrightnessPercent(mon.currentBrightness, mon.minBrightness, mon.maxBrightness);
            m_cachedBrightness = (std::clamp)(pct, 0, 100);
            m_syncBaseBrightness = m_cachedBrightness;
            g_Settings.cachedBrightness = m_cachedBrightness;
            m_lastObservedMainId = g_Settings.mainMonitorId;
            m_lastObservedMainDisplayHdr = mon.displayIsHdr;
            m_lastObservedMainIsHdr = mon.isHdr;
            m_lastObservedMainBrightness = m_cachedBrightness;
            return m_cachedBrightness;
        }
    }
    return m_cachedBrightness;
}

bool MonitorManager::IsTargetWmiOnly(const std::wstring& targetMonitorId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
    bool isSyncTarget = targetMonitorId.empty() || _wcsicmp(targetMonitorId.c_str(), L"__SYNC__") == 0;
    if (!isSyncTarget && _wcsicmp(targetMonitorId.c_str(), effMainId.c_str()) == 0) {
        const auto mainCfg = g_Settings.FindMonitorConfig(effMainId);
        if (!mainCfg || mainCfg->controlMode == 0) {
            isSyncTarget = true;
        }
    }
    if (!isSyncTarget) {
        for (const auto& mon : m_monitors) {
            if (_wcsicmp(mon.id.c_str(), targetMonitorId.c_str()) == 0) {
                return mon.isInternal && !mon.isHdr;
            }
        }
        return false;
    }

    bool foundAny = false;
    for (const auto& mon : m_monitors) {
        if (mon.ddcBlocked) continue;
        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
        if (cfg && !cfg->enabled) continue;
        if (g_Settings.disableTurnedOffControl && mon.isPoweredOff) continue;
        bool isMain = (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
        int mode = cfg ? cfg->controlMode : 0;
        if (!isMain && mode != 0) continue;
        foundAny = true;
        if (!mon.isInternal || mon.isHdr) {
            return false;
        }
    }
    return foundAny;
}

bool MonitorManager::ShouldBypassDelayLimits(const std::wstring& targetMonitorId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
    const bool bypassWmi = g_Settings.disableWmiDelayLimits;
    const bool bypassHdr = g_Settings.disableHdrDelayLimits;
    if (!bypassWmi && !bypassHdr) {
        return false;
    }

    auto canBypass = [bypassWmi, bypassHdr](const PhysicalMonitorInfo& mon) -> bool {
        if (mon.isHdr) return bypassHdr;
        if (mon.isInternal) return bypassWmi;
        return false;
    };

    const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
    bool isSyncTarget = targetMonitorId.empty() || _wcsicmp(targetMonitorId.c_str(), L"__SYNC__") == 0;
    if (!isSyncTarget && _wcsicmp(targetMonitorId.c_str(), effMainId.c_str()) == 0) {
        const auto mainCfg = g_Settings.FindMonitorConfig(effMainId);
        if (!mainCfg || mainCfg->controlMode == 0) {
            isSyncTarget = true;
        }
    }
    if (!isSyncTarget) {
        for (const auto& mon : m_monitors) {
            if (_wcsicmp(mon.id.c_str(), targetMonitorId.c_str()) == 0) {
                return canBypass(mon);
            }
        }
        return false;
    }

    bool foundAny = false;
    for (const auto& mon : m_monitors) {
        if (mon.ddcBlocked) continue;
        const auto cfg = g_Settings.FindMonitorConfig(mon.id);
        if (cfg && !cfg->enabled) continue;
        if (g_Settings.disableTurnedOffControl && mon.isPoweredOff) continue;
        bool isMain = (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
        int mode = cfg ? cfg->controlMode : 0;
        if (!isMain && mode != 0) continue;
        foundAny = true;
        if (!canBypass(mon)) {
            return false;
        }
    }
    return foundAny;
}

class WmiBrightnessEventSink : public IWbemObjectSink {
public:
    WmiBrightnessEventSink(MonitorManager* mgr) : m_refCount(1), m_mgr(mgr) {}
    virtual ~WmiBrightnessEventSink() = default;

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_refCount); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG l = InterlockedDecrement(&m_refCount);
        if (l == 0) delete this;
        return l;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IWbemObjectSink) {
            *ppv = static_cast<IWbemObjectSink*>(this);
            AddRef();
            return WBEM_S_NO_ERROR;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Indicate(LONG lObjectCount, IWbemClassObject** apObjArray) override {
        for (LONG i = 0; i < lObjectCount; ++i) {
            if (!apObjArray[i]) continue;
            DWORD b = 0;
            if (ReadWmiBrightnessVariant(apObjArray[i], L"Brightness", b)) {
                if (b > 100) b = 100;
                std::wstring instName;
                VARIANT vtInst;
                VariantInit(&vtInst);
                if (SUCCEEDED(apObjArray[i]->Get(L"InstanceName", 0, &vtInst, 0, 0)) && vtInst.vt == VT_BSTR && vtInst.bstrVal) {
                    instName = vtInst.bstrVal;
                }
                VariantClear(&vtInst);
                if (m_mgr) {
                    m_mgr->HandleWmiBrightnessEvent(instName, static_cast<int>(b));
                }
            }
        }
        return WBEM_S_NO_ERROR;
    }
    HRESULT STDMETHODCALLTYPE SetStatus(LONG, HRESULT, BSTR, IWbemClassObject*) override {
        return WBEM_S_NO_ERROR;
    }

private:
    LONG m_refCount;
    MonitorManager* m_mgr;
};

void MonitorManager::RecordAppInternalWrite(int brightness) {
    std::lock_guard<std::mutex> lock(m_recentInternalWritesMutex);
    m_recentInternalWrites[m_recentInternalWriteIndex] = { GetTickCount64(), brightness };
    m_recentInternalWriteIndex = (m_recentInternalWriteIndex + 1) % std::size(m_recentInternalWrites);
}

bool MonitorManager::IsRecentAppInternalWriteEcho(int brightness) const {
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lock(m_recentInternalWritesMutex);
    for (const auto& entry : m_recentInternalWrites) {
        if (entry.value == brightness && entry.tick != 0 && (now - entry.tick) < 600) {
            return true;
        }
    }
    return false;
}

void MonitorManager::HandleWmiBrightnessEvent(const std::wstring& instanceName, int brightness) {
    if (!m_displayPoweredOn.load() || m_displayDimmed.load()) {
        return;
    }
    brightness = (std::clamp)(brightness, 0, 100);
    // Only filter echoes of our own recent WMI writes; do not drop Fn-key events
    // while unrelated slow DDC/CI writes are in flight on synced external monitors.
    if (IsRecentAppInternalWriteEcho(brightness)) {
        return;
    }

    std::wstring matchedId;
    bool matchedIsMain = false;
    int matchedControlMode = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::lock_guard<std::recursive_mutex> cfgLock(AppSettings::GetMutex());
        const std::wstring effMainId = GetEffectiveMainMonitorIdLocked();
        for (auto& mon : m_monitors) {
            if (!mon.isInternal || mon.isHdr) continue;
            if (instanceName.empty() || _wcsicmp(mon.wmiInstanceName.c_str(), instanceName.c_str()) == 0) {
                mon.currentBrightness = static_cast<DWORD>(brightness);
                matchedId = mon.id;
                matchedIsMain = (_wcsicmp(mon.id.c_str(), effMainId.c_str()) == 0);
                const auto cfg = g_Settings.FindMonitorConfig(mon.id);
                matchedControlMode = cfg ? cfg->controlMode : 0;
                break;
            }
        }
    }

    if (matchedId.empty()) return;

    if (matchedIsMain) {
        if (!IsMainDisplayInternal()) return;
        HWND hMain = FindWindowW(L"ClickBrightness_MessageWndClass", L"ClickBrightness_HiddenMsgWindow");
        if (!hMain) hMain = FindWindowW(L"ClickBrightness_MessageWndClass", NULL);
        if (hMain) {
            // Marshal sync write through the UI thread so active slider/hotkey interaction checks apply safely
            PostMessageW(hMain, WM_APP_BRIGHTNESS_UPDATED, (WPARAM)brightness, 1);
        }
    } else if (matchedControlMode == 1) {
        g_Settings.SetMonitorCachedBrightness(matchedId, brightness);
        HWND hMain = FindWindowW(L"ClickBrightness_MessageWndClass", L"ClickBrightness_HiddenMsgWindow");
        if (!hMain) hMain = FindWindowW(L"ClickBrightness_MessageWndClass", NULL);
        if (hMain) {
            PostMessageW(hMain, WM_APP_POWER_STATE_UPDATED, 0, 0);
        }
    } else {
        g_Settings.SetMonitorCachedBrightness(matchedId, brightness);
    }
}

void MonitorManager::UpdateFnSyncListener() {
    std::lock_guard<std::mutex> lock(m_fnSyncMutex);
    bool shouldRun = (GetSimMonitorCount() == 0) && IsMainDisplayInternal();
    if (!shouldRun) {
        m_fnSyncRunning = false;
        if (m_fnSyncStopEvent) SetEvent(m_fnSyncStopEvent);
        if (m_fnSyncThread.joinable()) m_fnSyncThread.join();
        if (m_fnSyncStopEvent) { CloseHandle(m_fnSyncStopEvent); m_fnSyncStopEvent = NULL; }
        return;
    }

    if (m_fnSyncRunning.load() && m_fnSyncThread.joinable()) return;

    // If the previous thread exited early, join it before starting a new one.
    if (m_fnSyncThread.joinable()) {
        if (m_fnSyncStopEvent) SetEvent(m_fnSyncStopEvent);
        m_fnSyncThread.join();
    }

    if (!m_fnSyncStopEvent) {
        m_fnSyncStopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    } else {
        ResetEvent(m_fnSyncStopEvent);
    }
    m_fnSyncRunning = true;
    m_fnSyncThread = std::thread([this]() {
        ScopedComInit com;
        Microsoft::WRL::ComPtr<IWbemServices> pSvc;
        if (!ConnectWmiServices(pSvc)) {
            m_fnSyncRunning = false;
            return;
        }
        Microsoft::WRL::ComPtr<IWbemObjectSink> pSink;
        pSink.Attach(new WmiBrightnessEventSink(this));
        ScopedBstr wql(L"WQL");
        ScopedBstr query(L"SELECT * FROM WmiMonitorBrightnessEvent");
        if (SUCCEEDED(pSvc->ExecNotificationQueryAsync(wql, query, WBEM_FLAG_SEND_STATUS, NULL, pSink.Get()))) {
            if (m_fnSyncStopEvent) {
                WaitForSingleObject(m_fnSyncStopEvent, INFINITE);
            }
            pSvc->CancelAsyncCall(pSink.Get());
        }
        m_fnSyncRunning = false;
    });
}
