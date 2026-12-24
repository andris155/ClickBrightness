#pragma once

#include <string>
#include <functional>
#include <cstdint>

namespace UpdateManager
{
    enum class UpdateMode
    {
        InstallerMsi,
        PortableZip
    };

    enum class CheckStatus
    {
        UpToDate,
        UpdateAvailable,
        NetworkError,
        ParseError,
        RateLimited
    };

    struct ReleaseInfo
    {
        std::wstring tagName;          // e.g. L"v2.1.0"
        std::wstring version;          // e.g. L"2.1.0"
        std::wstring releaseName;      // e.g. L"ClickBrightness v2.1.0"
        std::wstring releaseNotes;     // Markdown body (trimmed)
        std::wstring htmlUrl;          // GitHub release page URL
        std::wstring assetName;        // Selected asset filename
        std::wstring downloadUrl;      // Direct HTTPS download URL
        std::wstring expectedSha256;   // Optional lowercase hex SHA-256 from GitHub digest field
        uint64_t assetSize = 0;
        UpdateMode mode = UpdateMode::InstallerMsi;
    };

    struct CheckResult
    {
        CheckStatus status = CheckStatus::NetworkError;
        ReleaseInfo release;
        std::wstring errorMessage;
        DWORD httpStatus = 0;
    };

    struct DownloadResult
    {
        bool success = false;
        std::wstring filePath;
        std::wstring errorMessage;
    };

    struct InstallResult
    {
        bool success = false;
        bool shouldExitApp = false;
        std::wstring errorMessage;
    };

    // Detect whether the running copy should update via portable ZIP or MSI installer.
    UpdateMode DetectUpdateMode();

    // Parse "v1.2.3" / "1.2.3" into major, minor, patch. Returns false if invalid.
    bool ParseSemVer(const std::wstring& versionStr, int& major, int& minor, int& patch);

    // Returns the active version string (honors --simulate-version if set).
    std::wstring GetEffectiveCurrentVersion();

    // Compare two semantic versions. Returns >0 if a > b, 0 if equal, <0 if a < b.
    int CompareSemVer(const std::wstring& a, const std::wstring& b);

    // Synchronous GitHub Releases check (call from a background thread).
    CheckResult CheckForUpdatesSync();

    // Asynchronous check; callback is invoked on a worker thread.
    void CheckForUpdatesAsync(std::function<void(CheckResult)> callback);

    // Synchronous download of release.downloadUrl to %TEMP%\ClickBrightnessUpdate\<assetName>.
    // progressCallback receives (bytesDownloaded, totalBytes); return false from callback to cancel.
    DownloadResult DownloadReleaseSync(
        const ReleaseInfo& release,
        const std::function<bool(uint64_t, uint64_t)>& progressCallback = nullptr);

    // Prepares and launches the update (MSI installer or portable ZIP replacement helper).
    // If shouldCancel returns true before the helper is launched, aborts cleanly without launching it.
    // When shouldExitApp is true, the caller must invoke ExitApp() immediately.
    InstallResult ApplyUpdateSync(
        const ReleaseInfo& release,
        const std::wstring& downloadedPath,
        const std::function<bool()>& shouldCancel = nullptr);

    // Returns current UTC Unix timestamp in seconds.
    long long GetCurrentUnixTime();

    // Returns true if an automatic background check should run (respects 24h throttle & settings).
    bool ShouldAutoCheckNow();

    // Tracks the latest update discovered during a background check (thread-safe).
    bool HasPendingBackgroundUpdate(ReleaseInfo& outRelease);
    void SetPendingBackgroundUpdate(const ReleaseInfo& release);
    void ClearPendingBackgroundUpdate();

    // Process-wide active update download guard (thread-safe).
    bool IsUpdateDownloadInProgress();
    bool TryBeginUpdateDownload();
    void EndUpdateDownload();
}
