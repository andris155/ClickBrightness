#pragma once

#include <windows.h>
#include <highlevelmonitorconfigurationapi.h>
#include <physicalmonitorenumerationapi.h>
#include <vector>
#include <mutex>
#include <string>

#include <thread>
#include <condition_variable>
#include <atomic>

struct BrightnessChangeEntry {
    std::wstring monitorId;
    std::wstring displayName;
    int brightness;
    bool useWindowsAccent;
    COLORREF accentColor;
    bool isPoweredOff = false;
};

struct PhysicalMonitorInfo {
    HANDLE hPhysical = NULL;
    bool hasPhysicalHandle = false;
    std::wstring description;
    std::wstring friendlyName;
    std::wstring deviceName;
    std::wstring id;
    std::wstring modelIndexId;
    std::wstring legacyId;
    std::wstring wmiInstanceName;
    std::vector<BYTE> wmiBrightnessLevels;
    DWORD minBrightness = 0;
    DWORD maxBrightness = 100;
    DWORD currentBrightness = 0;
    bool isPrimary = false;
    bool isInternal = false;
    bool isHdr = false;
    bool displayIsHdr = false;
    LUID hdrAdapterId = {};
    UINT32 hdrTargetId = 0;
    bool useLowLevelVcp10 = false;
    bool ddcBlocked = false;
    bool isPoweredOff = false;
    int consecutiveWriteFailures = 0;
    ULONGLONG lastPowerCheckTick = 0;
};

class MonitorManager {
public:
    MonitorManager();
    ~MonitorManager();

    bool Initialize();
    void Cleanup();
    bool Reinitialize();

    std::vector<PhysicalMonitorInfo> GetMonitors() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_monitors;
    }

    int GetCurrentBrightness();
    int GetMonitorBrightnessById(const std::wstring& monitorId);
    int GetCachedMonitorBrightnessById(const std::wstring& monitorId);
    int GetTargetControlBrightness(const std::wstring& targetMonitorId);
    void GetTargetBounds(const std::wstring& targetMonitorId, int& outMin, int& outMax) const;
    int GetEffectiveSyncedBrightness(const std::wstring& monitorId, int baseBrightness) const;
    std::wstring GetEffectiveMainMonitorId() const;
    int GetCachedBrightness() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_cachedBrightness;
    }
    bool SetBrightness(int brightness, bool async = true);
    bool SetMonitorBrightnessTarget(const std::wstring& targetMonitorId, int brightness, bool async = true, bool cancelGradual = true);
    std::vector<BrightnessChangeEntry> GetChangedMonitorsForTarget(const std::wstring& targetMonitorId, int targetBrightness) const;

    bool IsMainDisplayInternal() const;
    int OnMainMonitorChanged();
    bool IsTargetWmiOnly(const std::wstring& targetMonitorId) const;
    bool ShouldBypassDelayLimits(const std::wstring& targetMonitorId) const;
    void UpdateFnSyncListener();
    void HandleWmiBrightnessEvent(const std::wstring& instanceName, int brightness);

    bool IsDriverAvailable() const { return m_driverAvailable.load(); }
    bool IsMonitorPoweredOff(const std::wstring& monitorId) const;
    void RefreshExternalPowerStatesAsync();

    void OnDisplayChanged();
    void OnPowerSuspend();
    void OnPowerResume();
    void OnDisplayPowerOff();
    void OnDisplayPowerOn();
    void OnDisplayDimmed();
    bool IsDisplayPoweredOn() const { return m_displayPoweredOn.load(); }
    bool IsDisplayDimmed() const { return m_displayDimmed.load(); }
    bool HasUnresponsiveMonitor() const { return m_hasUnresponsiveMonitor.load(); }
    bool IsDdcSafeModeActive() const { return m_skipDdcSafeMode.load(); }
    void ResetDdcSafeMode() { m_skipDdcSafeMode = false; }
    void SetUseDiscoveryLock(bool use) { m_useDiscoveryLock = use; }

    void SetSessionLocked(bool locked);
    bool IsSessionLocked() const { return m_sessionLocked.load(); }
    void UpdateRemoteSessionState();
    bool IsRemoteSession() const { return m_isRemoteSession.load(); }

    static std::vector<std::wstring> PopPendingSimMessages();

private:
    void EnumMonitorsInternal();
    void WorkerLoop();
    void StartWorkerThread();
    void StopWorkerThread();
    void GetSyncFirstHitBoundsLocked(int& outFirstHit100, int& outFirstHit0) const;
    int GetEffectiveSyncedBrightnessLocked(const std::wstring& monitorId, int baseBrightness) const;
    std::wstring GetEffectiveMainMonitorIdLocked() const;

    mutable std::mutex m_mutex;
    mutable std::mutex m_enumMutex;
    mutable std::mutex m_ioMutex; // Serializes physical handle destruction with unlocked DDC/CI & WMI I/O
    std::vector<PHYSICAL_MONITOR> m_rawMonitors;
    std::vector<PhysicalMonitorInfo> m_monitors;
    int m_cachedBrightness;
    int m_syncBaseBrightness{ 45 };
    std::wstring m_lastObservedMainId;
    bool m_lastObservedMainDisplayHdr{ false };
    bool m_lastObservedMainIsHdr{ false };
    int m_lastObservedMainBrightness{ -1 };
    std::atomic<bool> m_driverAvailable;
    std::atomic<bool> m_displayPoweredOn;
    std::atomic<bool> m_displayDimmed{ false };
    std::atomic<bool> m_hasUnresponsiveMonitor{ false };
    std::atomic<bool> m_sessionLocked{ false };
    std::atomic<bool> m_isRemoteSession{ false };
    std::atomic<bool> m_skipDdcSafeMode{ false };
    std::atomic<bool> m_useDiscoveryLock{ true };
    std::atomic<bool> m_hasPendingWrite{ false };
    std::atomic<bool> m_pendingPostResumeRetry{ false };
    std::atomic<int> m_consecutiveFailures;
    ULONGLONG m_lastEnumTick;
    int m_unresponsiveEnumAttempts{ 0 };
    ULONGLONG m_nextUnresponsiveReenumTick{ 0 };

    struct PendingTargetWrite {
        std::wstring targetId; // empty = Main/Sync group
        int brightness;
    };
    bool HasPendingWriteForTargetLocked(const std::wstring& targetId) const;
    int FindPendingWriteForMonitorLocked(const std::wstring& monitorId, bool isSyncedMode, int& outSyncVal) const;

    // Async worker thread state
    std::thread m_workerThread;
    std::mutex m_workerMutex;
    std::condition_variable m_workerCv;
    std::vector<PendingTargetWrite> m_pendingWrites;
    std::wstring m_activeWriteTargetId;
    int m_activeWriteBrightness{ -9999 };
    bool m_pendingReinit;
    ULONGLONG m_pendingReinitDueTick{ 0 };
    bool m_pendingPowerCheck{ false };
    bool m_stopWorker;

    // Laptop Fn-key WMI event listener
    struct RecentInternalWrite {
        ULONGLONG tick = 0;
        int value = -1;
    };
    void RecordAppInternalWrite(int brightness);
    bool IsRecentAppInternalWriteEcho(int brightness) const;

    std::mutex m_fnSyncMutex;
    std::thread m_fnSyncThread;
    std::atomic<bool> m_fnSyncRunning{ false };
    HANDLE m_fnSyncStopEvent{ NULL };
    mutable std::mutex m_recentInternalWritesMutex;
    RecentInternalWrite m_recentInternalWrites[16] = {};
    size_t m_recentInternalWriteIndex{ 0 };
};

extern MonitorManager g_MonitorManager;
