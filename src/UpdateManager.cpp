#include "pch.h"
#include "UpdateManager.h"
#include "Settings.h"
#include "version.h"

#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <winrt/Windows.Data.Json.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

namespace UpdateManager
{
    namespace
    {
        constexpr wchar_t GITHUB_API_HOST[] = L"api.github.com";
        constexpr wchar_t GITHUB_RELEASES_PATH[] = L"/repos/andris155/ClickBrightness/releases?per_page=30";
        constexpr wchar_t USER_AGENT[] = L"ClickBrightness-Updater/" APP_VERSION_WSTR;
        constexpr long long AUTO_CHECK_INTERVAL_SEC = 24LL * 60LL * 60LL; // 24 hours

        std::mutex g_pendingMutex;
        bool g_hasPendingUpdate = false;
        ReleaseInfo g_pendingUpdate;
        std::atomic<bool> g_updateDownloadInProgress{ false };

        struct WinHttpHandle
        {
            HINTERNET handle = nullptr;
            explicit WinHttpHandle(HINTERNET h = nullptr) : handle(h) {}
            ~WinHttpHandle()
            {
                if (handle)
                {
                    WinHttpCloseHandle(handle);
                }
            }
            WinHttpHandle(const WinHttpHandle&) = delete;
            WinHttpHandle& operator=(const WinHttpHandle&) = delete;
            void Reset(HINTERNET h = nullptr)
            {
                if (handle)
                {
                    WinHttpCloseHandle(handle);
                }
                handle = h;
            }
            operator HINTERNET() const { return handle; }
            explicit operator bool() const { return handle != nullptr; }
        };

        std::wstring ToLower(std::wstring s)
        {
            for (wchar_t& ch : s)
            {
                ch = static_cast<wchar_t>(std::towlower(ch));
            }
            return s;
        }

        bool EndsWithInsensitive(const std::wstring& value, const std::wstring& suffix)
        {
            if (suffix.size() > value.size()) return false;
            return _wcsicmp(value.c_str() + (value.size() - suffix.size()), suffix.c_str()) == 0;
        }

        std::wstring GetBuildArchLower()
        {
#if defined(_M_ARM64)
            return L"arm64";
#elif defined(_M_X64)
            return L"x64";
#else
            return L"x86";
#endif
        }

        std::wstring GetExePath()
        {
            wchar_t buf[MAX_PATH] = {};
            DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
            if (len == 0 || len >= MAX_PATH) return L"";
            return std::wstring(buf, len);
        }

        std::filesystem::path GetUpdateTempDir()
        {
            std::filesystem::path base;
            wchar_t localAppData[MAX_PATH] = {};
            DWORD ladLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
            if (ladLen > 0 && ladLen < MAX_PATH && localAppData[0] != L'\0')
            {
                base = std::filesystem::path(localAppData) / L"ClickBrightness" / L"Updates";
            }
            else
            {
                wchar_t tempPath[MAX_PATH] = {};
                DWORD len = GetTempPathW(MAX_PATH, tempPath);
                if (len == 0 || len >= MAX_PATH)
                {
                    base = std::filesystem::temp_directory_path();
                }
                else
                {
                    base = std::filesystem::path(tempPath);
                }
            }
            std::wstring uniqueName = L"ClickBrightnessUpdate-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
            return base / uniqueName;
        }

        std::wstring Utf8ToWide(const std::string& utf8)
        {
            if (utf8.empty()) return L"";
            int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
            if (len <= 0) return L"";
            std::wstring out(static_cast<size_t>(len), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
            return out;
        }

        std::string WideToUtf8(const std::wstring& wide)
        {
            if (wide.empty()) return "";
            int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
            if (len <= 0) return "";
            std::string out(static_cast<size_t>(len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len, nullptr, nullptr);
            return out;
        }

        bool WriteUtf8BomScript(const std::filesystem::path& path, const std::wstring& content)
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (!out) return false;
            static constexpr unsigned char kBom[3] = { 0xEF, 0xBB, 0xBF };
            out.write(reinterpret_cast<const char*>(kBom), sizeof(kBom));
            std::string utf8 = WideToUtf8(content);
            out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
            out.flush();
            bool ok = out.good();
            out.close();
            return ok && !out.fail();
        }

        bool IsAllowedGitHubHost(const std::wstring& host)
        {
            std::wstring lower = ToLower(host);
            return lower == L"github.com" ||
                   lower == L"api.github.com" ||
                   lower == L"objects.githubusercontent.com" ||
                   lower == L"release-assets.githubusercontent.com" ||
                   lower == L"github-releases.githubusercontent.com";
        }

        bool CrackHttpsUrl(const std::wstring& url, std::wstring& outHost, std::wstring& outPath, INTERNET_PORT& outPort)
        {
            if (url.empty()) return false;
            const size_t bufLen = url.size() + 1;
            std::vector<wchar_t> hostBuf(bufLen, L'\0');
            std::vector<wchar_t> pathBuf(bufLen, L'\0');
            std::vector<wchar_t> extraBuf(bufLen, L'\0');
            URL_COMPONENTS uc{};
            uc.dwStructSize = sizeof(uc);
            uc.lpszHostName = hostBuf.data();
            uc.dwHostNameLength = static_cast<DWORD>(hostBuf.size());
            uc.lpszUrlPath = pathBuf.data();
            uc.dwUrlPathLength = static_cast<DWORD>(pathBuf.size());
            uc.lpszExtraInfo = extraBuf.data();
            uc.dwExtraInfoLength = static_cast<DWORD>(extraBuf.size());

            if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc))
            {
                return false;
            }
            if (uc.nScheme != INTERNET_SCHEME_HTTPS)
            {
                return false;
            }
            outHost.assign(uc.lpszHostName, uc.dwHostNameLength);
            outPath.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
            if (uc.dwExtraInfoLength > 0)
            {
                outPath.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
            }
            if (outPath.empty()) outPath = L"/";
            outPort = uc.nPort ? uc.nPort : INTERNET_DEFAULT_HTTPS_PORT;
            return IsAllowedGitHubHost(outHost);
        }

        std::wstring ComputeFileSha256Hex(const std::wstring& filePath)
        {
            BCRYPT_ALG_HANDLE hAlg = nullptr;
            if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
            {
                return L"";
            }

            DWORD hashObjSize = 0;
            DWORD cbData = 0;
            if (!BCRYPT_SUCCESS(BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hashObjSize), sizeof(hashObjSize), &cbData, 0)))
            {
                BCryptCloseAlgorithmProvider(hAlg, 0);
                return L"";
            }

            DWORD hashLen = 0;
            if (!BCRYPT_SUCCESS(BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen), &cbData, 0)))
            {
                BCryptCloseAlgorithmProvider(hAlg, 0);
                return L"";
            }

            std::vector<UCHAR> hashObj(hashObjSize);
            std::vector<UCHAR> hashVal(hashLen);

            BCRYPT_HASH_HANDLE hHash = nullptr;
            if (!BCRYPT_SUCCESS(BCryptCreateHash(hAlg, &hHash, hashObj.data(), hashObjSize, nullptr, 0, 0)))
            {
                BCryptCloseAlgorithmProvider(hAlg, 0);
                return L"";
            }

            HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (hFile == INVALID_HANDLE_VALUE)
            {
                BCryptDestroyHash(hHash);
                BCryptCloseAlgorithmProvider(hAlg, 0);
                return L"";
            }

            std::vector<UCHAR> buffer(64 * 1024);
            DWORD bytesRead = 0;
            bool ok = true;
            for (;;)
            {
                if (!ReadFile(hFile, buffer.data(), static_cast<DWORD>(buffer.size()), &bytesRead, nullptr))
                {
                    ok = false;
                    break;
                }
                if (bytesRead == 0) break;
                if (!BCRYPT_SUCCESS(BCryptHashData(hHash, buffer.data(), bytesRead, 0)))
                {
                    ok = false;
                    break;
                }
            }
            CloseHandle(hFile);

            std::wstring hex;
            if (ok && BCRYPT_SUCCESS(BCryptFinishHash(hHash, hashVal.data(), hashLen, 0)))
            {
                static constexpr wchar_t kHex[] = L"0123456789abcdef";
                hex.reserve(static_cast<size_t>(hashLen) * 2);
                for (UCHAR b : hashVal)
                {
                    hex.push_back(kHex[(b >> 4) & 0x0F]);
                    hex.push_back(kHex[b & 0x0F]);
                }
            }

            BCryptDestroyHash(hHash);
            BCryptCloseAlgorithmProvider(hAlg, 0);
            return hex;
        }

        std::wstring EscapePowerShellSingleQuoted(const std::wstring& s)
        {
            std::wstring out;
            out.reserve(s.size() + 8);
            for (wchar_t ch : s)
            {
                if (ch == L'\'')
                {
                    out.append(L"''");
                }
                else
                {
                    out.push_back(ch);
                }
            }
            return out;
        }

        std::wstring GetJsonString(const winrt::Windows::Data::Json::JsonObject& obj, const wchar_t* key)
        {
            try
            {
                if (!obj.HasKey(key)) return L"";
                auto val = obj.Lookup(key);
                if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::String)
                {
                    return std::wstring(val.GetString());
                }
            }
            catch (...) {}
            return L"";
        }

        bool GetJsonBool(const winrt::Windows::Data::Json::JsonObject& obj, const wchar_t* key, bool defVal = false)
        {
            try
            {
                if (!obj.HasKey(key)) return defVal;
                auto val = obj.Lookup(key);
                if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Boolean)
                {
                    return val.GetBoolean();
                }
            }
            catch (...) {}
            return defVal;
        }

        uint64_t GetJsonUint64(const winrt::Windows::Data::Json::JsonObject& obj, const wchar_t* key)
        {
            try
            {
                if (!obj.HasKey(key)) return 0;
                auto val = obj.Lookup(key);
                if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Number)
                {
                    double num = val.GetNumber();
                    return (num > 0.0) ? static_cast<uint64_t>(num) : 0;
                }
            }
            catch (...) {}
            return 0;
        }

        std::wstring NormalizeDigestSha256(const std::wstring& digest)
        {
            std::wstring lower = ToLower(digest);
            const std::wstring prefix = L"sha256:";
            if (lower.rfind(prefix, 0) == 0)
            {
                std::wstring hex = lower.substr(prefix.size());
                if (hex.size() == 64 &&
                    std::all_of(hex.begin(), hex.end(), [](wchar_t ch) {
                        return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f');
                    }))
                {
                    return hex;
                }
            }
            return L"";
        }

        std::wstring TrimReleaseNotes(const std::wstring& body, size_t maxLen = 8000)
        {
            std::wstring trimmed = body;
            while (!trimmed.empty() && (trimmed.front() == L'\r' || trimmed.front() == L'\n' || trimmed.front() == L' '))
            {
                trimmed.erase(trimmed.begin());
            }
            while (!trimmed.empty() && (trimmed.back() == L'\r' || trimmed.back() == L'\n' || trimmed.back() == L' '))
            {
                trimmed.pop_back();
            }
            if (trimmed.size() > maxLen)
            {
                trimmed.resize(maxLen);
                trimmed += L"...";
            }
            return trimmed;
        }

        std::wstring GetSystem32Path(const wchar_t* relPath)
        {
            wchar_t sysDir[MAX_PATH] = {};
            UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
            std::wstring base = (len > 0 && len < MAX_PATH) ? std::wstring(sysDir, len) : L"C:\\Windows\\System32";
            if (!base.empty() && base.back() != L'\\') base.push_back(L'\\');
            return base + relPath;
        }

        bool RunHiddenProcessAndWait(const std::wstring& cmdLine, DWORD timeoutMs, DWORD& outExitCode, const wchar_t* applicationName = nullptr)
        {
            outExitCode = 1;
            std::wstring mutableCmd = cmdLine;
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};

            if (!CreateProcessW(applicationName, mutableCmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
            {
                return false;
            }

            DWORD waitRes = WaitForSingleObject(pi.hProcess, timeoutMs);
            if (waitRes == WAIT_OBJECT_0)
            {
                GetExitCodeProcess(pi.hProcess, &outExitCode);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                return true;
            }

            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return false;
        }
    } // namespace

    UpdateMode DetectUpdateMode()
    {
        std::wstring exePath = GetExePath();
        if (!exePath.empty())
        {
            std::filesystem::path exeDir = std::filesystem::path(exePath).parent_path();
            std::error_code ec;
            if (std::filesystem::exists(exeDir / L"portable.txt", ec))
            {
                return UpdateMode::PortableZip;
            }
            if (!AppSettings::IsInstalledInProgramFiles() &&
                (std::filesystem::exists(exeDir / L"settings.ini", ec) ||
                 std::filesystem::exists(exeDir / L"simulated_settings.ini", ec)))
            {
                return UpdateMode::PortableZip;
            }
        }
        return UpdateMode::InstallerMsi;
    }

    bool ParseSemVer(const std::wstring& versionStr, int& major, int& minor, int& patch)
    {
        major = 0;
        minor = 0;
        patch = 0;

        size_t pos = 0;
        while (pos < versionStr.size() && std::iswspace(versionStr[pos])) pos++;
        if (pos < versionStr.size() && (versionStr[pos] == L'v' || versionStr[pos] == L'V')) pos++;

        auto readNumber = [&](int& outVal) -> bool
        {
            if (pos >= versionStr.size() || !std::iswdigit(versionStr[pos])) return false;
            long long acc = 0;
            while (pos < versionStr.size() && std::iswdigit(versionStr[pos]))
            {
                acc = acc * 10 + (versionStr[pos] - L'0');
                if (acc > 999999) return false;
                pos++;
            }
            outVal = static_cast<int>(acc);
            return true;
        };

        if (!readNumber(major)) return false;
        if (pos < versionStr.size() && versionStr[pos] == L'.')
        {
            pos++;
            if (!readNumber(minor)) return false;
            if (pos < versionStr.size() && versionStr[pos] == L'.')
            {
                pos++;
                if (!readNumber(patch)) return false;
            }
        }
        while (pos < versionStr.size() && std::iswspace(versionStr[pos])) pos++;
        if (pos != versionStr.size()) return false;
        return true;
    }

    std::wstring GetEffectiveCurrentVersion()
    {
        if (!g_Settings.cliSimulateVersionOverride.empty())
        {
            return g_Settings.cliSimulateVersionOverride;
        }
        return APP_VERSION_WSTR;
    }

    int CompareSemVer(const std::wstring& a, const std::wstring& b)
    {
        int aMaj = 0, aMin = 0, aPat = 0;
        int bMaj = 0, bMin = 0, bPat = 0;
        if (!ParseSemVer(a, aMaj, aMin, aPat) || !ParseSemVer(b, bMaj, bMin, bPat))
        {
            return 0;
        }
        if (aMaj != bMaj) return (aMaj > bMaj) ? 1 : -1;
        if (aMin != bMin) return (aMin > bMin) ? 1 : -1;
        if (aPat != bPat) return (aPat > bPat) ? 1 : -1;
        return 0;
    }

    long long GetCurrentUnixTime()
    {
        auto now = std::chrono::system_clock::now();
        return std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    }

    bool ShouldAutoCheckNow()
    {
        if (!g_Settings.autoCheckUpdates) return false;
        if (!g_Settings.cliSimulateVersionOverride.empty()) return true;
        if (g_Settings.IsSimulatedMode()) return false;
        long long now = GetCurrentUnixTime();
        if (g_Settings.lastUpdateCheckUnix <= 0) return true;
        return (now - g_Settings.lastUpdateCheckUnix) >= AUTO_CHECK_INTERVAL_SEC;
    }

    bool HasPendingBackgroundUpdate(ReleaseInfo& outRelease)
    {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        if (!g_hasPendingUpdate) return false;
        outRelease = g_pendingUpdate;
        return true;
    }

    void SetPendingBackgroundUpdate(const ReleaseInfo& release)
    {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        g_pendingUpdate = release;
        g_hasPendingUpdate = true;
    }

    void ClearPendingBackgroundUpdate()
    {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        g_pendingUpdate = ReleaseInfo{};
        g_hasPendingUpdate = false;
    }

    bool IsUpdateDownloadInProgress()
    {
        return g_updateDownloadInProgress.load();
    }

    bool TryBeginUpdateDownload()
    {
        bool expected = false;
        return g_updateDownloadInProgress.compare_exchange_strong(expected, true);
    }

    void EndUpdateDownload()
    {
        g_updateDownloadInProgress.store(false);
    }

    CheckResult CheckForUpdatesSync()
    {
        CheckResult result;

        WinHttpHandle hSession(WinHttpOpen(USER_AGENT, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
        if (!hSession)
        {
            result.status = CheckStatus::NetworkError;
            result.errorMessage = L"Failed to initialize HTTP session.";
            return result;
        }

        WinHttpSetTimeouts(hSession, 10000, 10000, 15000, 15000);

        WinHttpHandle hConnect(WinHttpConnect(hSession, GITHUB_API_HOST, INTERNET_DEFAULT_HTTPS_PORT, 0));
        if (!hConnect)
        {
            result.status = CheckStatus::NetworkError;
            result.errorMessage = L"Failed to connect to GitHub API.";
            return result;
        }

        WinHttpHandle hRequest(WinHttpOpenRequest(
            hConnect,
            L"GET",
            GITHUB_RELEASES_PATH,
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            WINHTTP_FLAG_SECURE));
        if (!hRequest)
        {
            result.status = CheckStatus::NetworkError;
            result.errorMessage = L"Failed to create HTTP request.";
            return result;
        }

        const wchar_t* headers = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
        if (!WinHttpSendRequest(hRequest, headers, static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(hRequest, nullptr))
        {
            result.status = CheckStatus::NetworkError;
            result.errorMessage = L"Could not reach GitHub Releases.";
            return result;
        }

        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
        result.httpStatus = statusCode;

        if (statusCode == 403 || statusCode == 429)
        {
            result.status = CheckStatus::RateLimited;
            result.errorMessage = L"GitHub API rate limit reached. Please try again later.";
            return result;
        }

        if (statusCode != 200)
        {
            result.status = CheckStatus::NetworkError;
            result.errorMessage = L"GitHub API returned HTTP " + std::to_wstring(statusCode) + L".";
            return result;
        }

        std::string bodyUtf8;
        constexpr DWORD kMaxBodySize = 2 * 1024 * 1024;
        std::vector<char> chunk(8192);
        DWORD bytesRead = 0;
        bool readOk = true;
        for (;;)
        {
            if (!WinHttpReadData(hRequest, chunk.data(), static_cast<DWORD>(chunk.size()), &bytesRead))
            {
                readOk = false;
                break;
            }
            if (bytesRead == 0) break;
            if (bodyUtf8.size() + bytesRead > kMaxBodySize)
            {
                result.status = CheckStatus::ParseError;
                result.errorMessage = L"Release response was unexpectedly large.";
                return result;
            }
            bodyUtf8.append(chunk.data(), bytesRead);
        }
        if (!readOk)
        {
            result.status = CheckStatus::NetworkError;
            result.errorMessage = L"Network error while reading GitHub Releases response.";
            return result;
        }

        std::wstring bodyWide = Utf8ToWide(bodyUtf8);
        if (bodyWide.empty())
        {
            result.status = CheckStatus::ParseError;
            result.errorMessage = L"Empty response from GitHub Releases.";
            return result;
        }

        try
        {
            using namespace winrt::Windows::Data::Json;
            JsonArray releasesArray;
            if (!JsonArray::TryParse(bodyWide, releasesArray))
            {
                result.status = CheckStatus::ParseError;
                result.errorMessage = L"Failed to parse GitHub releases metadata.";
                return result;
            }

            struct ParsedRelease
            {
                std::wstring tagName;
                std::wstring version;
                std::wstring name;
                std::wstring body;
                std::wstring htmlUrl;
                JsonObject jsonObj{ nullptr };
            };

            std::vector<ParsedRelease> validReleases;
            for (uint32_t i = 0; i < releasesArray.Size(); ++i)
            {
                auto item = releasesArray.GetAt(i);
                if (item.ValueType() != JsonValueType::Object) continue;
                JsonObject obj = item.GetObject();
                if (GetJsonBool(obj, L"draft", false) || GetJsonBool(obj, L"prerelease", false))
                {
                    continue;
                }

                std::wstring tag = GetJsonString(obj, L"tag_name");
                int maj = 0, min = 0, pat = 0;
                if (!ParseSemVer(tag, maj, min, pat)) continue;

                ParsedRelease pr;
                pr.tagName = std::move(tag);
                pr.version = std::to_wstring(maj) + L"." + std::to_wstring(min) + L"." + std::to_wstring(pat);
                pr.name = GetJsonString(obj, L"name");
                pr.body = TrimReleaseNotes(GetJsonString(obj, L"body"), 8000);
                pr.htmlUrl = GetJsonString(obj, L"html_url");
                pr.jsonObj = std::move(obj);
                validReleases.push_back(std::move(pr));
            }

            if (validReleases.empty())
            {
                result.status = CheckStatus::ParseError;
                result.errorMessage = L"No valid published releases found.";
                return result;
            }

            std::sort(validReleases.begin(), validReleases.end(), [](const ParsedRelease& a, const ParsedRelease& b)
            {
                return CompareSemVer(a.version, b.version) > 0;
            });

            const ParsedRelease& latest = validReleases.front();
            const std::wstring currentVer = GetEffectiveCurrentVersion();

            ReleaseInfo info;
            info.tagName = latest.tagName;
            info.version = latest.version;
            info.releaseName = latest.name;
            info.htmlUrl = (latest.htmlUrl.rfind(L"https://github.com/andris155/ClickBrightness/", 0) == 0)
                ? latest.htmlUrl
                : L"https://github.com/andris155/ClickBrightness/releases";
            info.mode = DetectUpdateMode();

            // Collect release notes for every version strictly newer than currentVer
            std::vector<const ParsedRelease*> newerReleases;
            for (const auto& pr : validReleases)
            {
                if (CompareSemVer(pr.version, currentVer) > 0)
                {
                    newerReleases.push_back(&pr);
                }
            }

            if (newerReleases.size() <= 1)
            {
                info.releaseNotes = latest.body;
            }
            else
            {
                std::wstring combined;
                for (const ParsedRelease* pr : newerReleases)
                {
                    if (!combined.empty())
                    {
                        combined += L"\n\n---\n\n";
                    }
                    combined += L"# v" + pr->version;
                    if (!pr->body.empty())
                    {
                        combined += L"\n\n" + pr->body;
                    }
                }
                info.releaseNotes = TrimReleaseNotes(combined, 16000);
            }

            const std::wstring arch = GetBuildArchLower();
            const std::wstring wantSuffix = (info.mode == UpdateMode::PortableZip)
                ? (L"-" + arch + L"-portable.zip")
                : (L"-" + arch + L".msi");
            const std::wstring fallbackSuffix = (info.mode == UpdateMode::PortableZip)
                ? L".zip"
                : L".msi";

            if (latest.jsonObj.HasKey(L"assets"))
            {
                auto assetsVal = latest.jsonObj.Lookup(L"assets");
                if (assetsVal.ValueType() == JsonValueType::Array)
                {
                    auto assets = assetsVal.GetArray();
                    bool foundExact = false;
                    for (uint32_t i = 0; i < assets.Size(); ++i)
                    {
                        auto item = assets.GetAt(i);
                        if (item.ValueType() != JsonValueType::Object) continue;
                        JsonObject asset = item.GetObject();
                        std::wstring name = GetJsonString(asset, L"name");
                        std::wstring lowerName = ToLower(name);
                        std::wstring url = GetJsonString(asset, L"browser_download_url");
                        if (name.empty() || url.empty()) continue;

                        bool isExact = EndsWithInsensitive(lowerName, wantSuffix);
                        bool isFallback = !foundExact &&
                                          EndsWithInsensitive(lowerName, fallbackSuffix) &&
                                          lowerName.find(L"clickbrightness") != std::wstring::npos &&
                                          lowerName.find(arch) != std::wstring::npos &&
                                          lowerName.find(L"debug") == std::wstring::npos &&
                                          lowerName.find(L"symbol") == std::wstring::npos &&
                                          lowerName.find(L"pdb") == std::wstring::npos;

                        if (isExact || isFallback)
                        {
                            info.assetName = name;
                            info.downloadUrl = url;
                            info.assetSize = GetJsonUint64(asset, L"size");
                            info.expectedSha256 = NormalizeDigestSha256(GetJsonString(asset, L"digest"));
                            if (isExact)
                            {
                                foundExact = true;
                                break;
                            }
                        }
                    }
                }
            }

            result.release = std::move(info);
            int cmp = CompareSemVer(result.release.version, currentVer);
            result.status = (cmp > 0) ? CheckStatus::UpdateAvailable : CheckStatus::UpToDate;
            return result;
        }
        catch (...)
        {
            result.status = CheckStatus::ParseError;
            result.errorMessage = L"Unexpected error while parsing release info.";
            return result;
        }
    }

    void CheckForUpdatesAsync(std::function<void(CheckResult)> callback)
    {
        std::thread([cb = std::move(callback)]()
        {
            try
            {
                CheckResult res = CheckForUpdatesSync();
                if (cb) cb(std::move(res));
            }
            catch (...)
            {
                if (cb)
                {
                    CheckResult err;
                    err.status = CheckStatus::NetworkError;
                    err.errorMessage = L"Unexpected error while checking for updates.";
                    cb(std::move(err));
                }
            }
        }).detach();
    }

    DownloadResult DownloadReleaseSync(
        const ReleaseInfo& release,
        const std::function<bool(uint64_t, uint64_t)>& progressCallback)
    {
        DownloadResult result;
        if (release.downloadUrl.empty() || release.assetName.empty())
        {
            result.errorMessage = L"No downloadable package found for this release.";
            return result;
        }

        // Prevent path traversal, ADS, and batch-unsafe characters in asset filename
        std::wstring safeName = std::filesystem::path(release.assetName).filename().wstring();
        bool hasBadChar = false;
        for (wchar_t ch : release.assetName)
        {
            if (ch == L':' || ch == L'\\' || ch == L'/' || ch < 32)
            {
                hasBadChar = true;
                break;
            }
        }
        if (safeName.empty() || safeName != release.assetName || safeName == L"." || safeName == L".." || hasBadChar ||
            safeName.find_first_of(L"\"%&^|<>;\r\n") != std::wstring::npos)
        {
            result.errorMessage = L"Invalid asset filename.";
            return result;
        }

        if (release.expectedSha256.empty())
        {
            result.errorMessage = L"Update package is missing a required SHA-256 digest.";
            return result;
        }

        std::wstring currentUrl = release.downloadUrl;
        std::wstring host, path;
        INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
        if (!CrackHttpsUrl(currentUrl, host, path, port))
        {
            result.errorMessage = L"Blocked untrusted download URL.";
            return result;
        }

        std::filesystem::path tempDir = GetUpdateTempDir();
        std::error_code ec;
        std::filesystem::create_directories(tempDir, ec);
        if (ec)
        {
            result.errorMessage = L"Failed to create temporary update directory.";
            return result;
        }

        std::filesystem::path targetPath = tempDir / safeName;
        std::filesystem::path partPath = targetPath;
        partPath += L".part";
        std::filesystem::remove(partPath, ec);

        bool finalized = false;
        struct TempCleanupGuard
        {
            std::filesystem::path dir;
            std::filesystem::path part;
            bool* finalized;
            ~TempCleanupGuard()
            {
                if (!*finalized)
                {
                    std::error_code cleanEc;
                    std::filesystem::remove(part, cleanEc);
                    if (!dir.empty() && std::filesystem::exists(dir, cleanEc) && std::filesystem::is_empty(dir, cleanEc))
                    {
                        std::filesystem::remove(dir, cleanEc);
                    }
                }
            }
        } cleanupGuard{ tempDir, partPath, &finalized };

        WinHttpHandle hSession(WinHttpOpen(USER_AGENT, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
        if (!hSession)
        {
            result.errorMessage = L"Failed to initialize HTTP session.";
            return result;
        }
        WinHttpSetTimeouts(hSession, 15000, 15000, 30000, 60000);

        WinHttpHandle hConnect;
        WinHttpHandle hRequest;
        DWORD statusCode = 0;
        constexpr int kMaxRedirects = 5;
        for (int redirectCount = 0; redirectCount <= kMaxRedirects; ++redirectCount)
        {
            hConnect.Reset(WinHttpConnect(hSession, host.c_str(), port, 0));
            if (!hConnect)
            {
                result.errorMessage = L"Failed to connect to download server.";
                return result;
            }

            hRequest.Reset(WinHttpOpenRequest(
                hConnect,
                L"GET",
                path.c_str(),
                nullptr,
                WINHTTP_NO_REFERER,
                WINHTTP_DEFAULT_ACCEPT_TYPES,
                WINHTTP_FLAG_SECURE));
            if (!hRequest)
            {
                result.errorMessage = L"Failed to create download request.";
                return result;
            }

            DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
            WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

            if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                !WinHttpReceiveResponse(hRequest, nullptr))
            {
                result.errorMessage = L"Failed to start download.";
                return result;
            }

            statusCode = 0;
            DWORD statusSize = sizeof(statusCode);
            WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);

            if (statusCode == 301 || statusCode == 302 || statusCode == 303 || statusCode == 307 || statusCode == 308)
            {
                if (redirectCount == kMaxRedirects)
                {
                    result.errorMessage = L"Too many redirects while downloading update.";
                    return result;
                }
                DWORD locSize = 0;
                WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &locSize, WINHTTP_NO_HEADER_INDEX);
                if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || locSize == 0 || locSize > 8192)
                {
                    result.errorMessage = L"Invalid redirect location.";
                    return result;
                }
                std::wstring loc(locSize / sizeof(wchar_t), L'\0');
                if (!WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, loc.data(), &locSize, WINHTTP_NO_HEADER_INDEX))
                {
                    result.errorMessage = L"Failed to read redirect location.";
                    return result;
                }
                while (!loc.empty() && loc.back() == L'\0') loc.pop_back();
                if (!CrackHttpsUrl(loc, host, path, port))
                {
                    result.errorMessage = L"Blocked untrusted redirect URL.";
                    return result;
                }
                continue;
            }
            break;
        }
        if (statusCode != 200)
        {
            result.errorMessage = L"Download failed with HTTP " + std::to_wstring(statusCode) + L".";
            return result;
        }

        uint64_t totalBytes = release.assetSize;
        bool hasContentLength = false;
        wchar_t contentLengthBuf[64] = {};
        DWORD contentLengthSize = sizeof(contentLengthBuf);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, contentLengthBuf, &contentLengthSize, WINHTTP_NO_HEADER_INDEX))
        {
            wchar_t* endPtr = nullptr;
            unsigned long long parsed = wcstoull(contentLengthBuf, &endPtr, 10);
            if (endPtr != contentLengthBuf && parsed > 0)
            {
                totalBytes = static_cast<uint64_t>(parsed);
                hasContentLength = true;
            }
        }

        HANDLE hFile = CreateFileW(partPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE)
        {
            result.errorMessage = L"Failed to create temporary download file.";
            return result;
        }

        std::vector<char> buffer(64 * 1024);
        DWORD bytesRead = 0;
        uint64_t downloaded = 0;
        bool cancelled = false;
        bool writeOk = true;
        bool readOk = true;

        for (;;)
        {
            if (!WinHttpReadData(hRequest, buffer.data(), static_cast<DWORD>(buffer.size()), &bytesRead))
            {
                readOk = false;
                break;
            }
            if (bytesRead == 0) break;
            DWORD bytesWritten = 0;
            if (!WriteFile(hFile, buffer.data(), bytesRead, &bytesWritten, nullptr) || bytesWritten != bytesRead)
            {
                writeOk = false;
                break;
            }
            downloaded += bytesWritten;
            if (progressCallback && !progressCallback(downloaded, totalBytes))
            {
                cancelled = true;
                break;
            }
        }
        CloseHandle(hFile);

        if (cancelled)
        {
            std::filesystem::remove(partPath, ec);
            result.errorMessage = L"Download cancelled.";
            return result;
        }

        if (!readOk || !writeOk || downloaded == 0 || (hasContentLength && totalBytes > 0 && downloaded != totalBytes))
        {
            std::filesystem::remove(partPath, ec);
            result.errorMessage = L"Download was incomplete or interrupted.";
            return result;
        }

        if (release.expectedSha256.empty())
        {
            std::filesystem::remove(partPath, ec);
            result.errorMessage = L"Update package is missing a required SHA-256 digest.";
            return result;
        }
        {
            std::wstring actualSha = ComputeFileSha256Hex(partPath.wstring());
            if (actualSha.empty() || _wcsicmp(actualSha.c_str(), release.expectedSha256.c_str()) != 0)
            {
                std::filesystem::remove(partPath, ec);
                result.errorMessage = L"Downloaded file failed SHA-256 verification.";
                return result;
            }
        }

        std::filesystem::remove(targetPath, ec);
        std::filesystem::rename(partPath, targetPath, ec);
        if (ec)
        {
            std::filesystem::remove(partPath, ec);
            result.errorMessage = L"Failed to finalize downloaded file.";
            return result;
        }

        finalized = true;
        result.success = true;
        result.filePath = targetPath.wstring();
        return result;
    }

    InstallResult ApplyUpdateSync(
        const ReleaseInfo& release,
        const std::wstring& downloadedPath,
        const std::function<bool()>& shouldCancel)
    {
        InstallResult result;
        std::error_code ec;
        if (downloadedPath.empty() || !std::filesystem::exists(downloadedPath, ec))
        {
            result.errorMessage = L"Downloaded update package was not found.";
            return result;
        }

        std::wstring exePath = GetExePath();
        if (exePath.empty())
        {
            result.errorMessage = L"Could not determine current executable path.";
            return result;
        }

        // Re-verify package SHA-256 immediately before execution to prevent TOCTOU tampering
        if (release.expectedSha256.empty())
        {
            std::filesystem::remove(downloadedPath, ec);
            result.errorMessage = L"Update package is missing a required SHA-256 digest.";
            return result;
        }
        {
            std::wstring actualSha = ComputeFileSha256Hex(downloadedPath);
            if (actualSha.empty() || _wcsicmp(actualSha.c_str(), release.expectedSha256.c_str()) != 0)
            {
                std::filesystem::remove(downloadedPath, ec);
                result.errorMessage = L"Downloaded update failed integrity verification.";
                return result;
            }
        }

        std::filesystem::path tempDir = std::filesystem::path(downloadedPath).parent_path();
        if (tempDir.empty()) tempDir = GetUpdateTempDir();

        auto cleanupUpdateArtifacts = [&](const std::filesystem::path& extraDir = {}, const std::filesystem::path& scriptFile = {})
        {
            std::error_code cleanEc;
            if (!extraDir.empty())
            {
                std::filesystem::remove_all(extraDir, cleanEc);
            }
            if (!scriptFile.empty())
            {
                std::filesystem::remove(scriptFile, cleanEc);
            }
            std::filesystem::remove(downloadedPath, cleanEc);
            if (!tempDir.empty() && std::filesystem::exists(tempDir, cleanEc) && std::filesystem::is_empty(tempDir, cleanEc))
            {
                std::filesystem::remove(tempDir, cleanEc);
            }
        };

        if (release.mode == UpdateMode::InstallerMsi)
        {
            // Launch a tiny detached PowerShell helper that waits for this PID to exit,
            // runs msiexec /passive (which triggers UAC if needed), and relaunches ClickBrightness.
            // Uses UTF-8 with BOM so non-ASCII usernames/paths work reliably without cmd.exe chcp bugs.
            ec.clear();
            std::filesystem::create_directories(tempDir, ec);
            if (ec)
            {
                cleanupUpdateArtifacts({});
                result.errorMessage = L"Failed to create updater temporary directory.";
                return result;
            }
            std::filesystem::path scriptPath = tempDir / L"apply_msi_update.ps1";
            DWORD pid = GetCurrentProcessId();

            std::wstring psDownloadedPath = EscapePowerShellSingleQuoted(downloadedPath);
            std::wstring psExePath = EscapePowerShellSingleQuoted(exePath);
            std::wstring psMsiExec = EscapePowerShellSingleQuoted(GetSystem32Path(L"msiexec.exe"));

            std::wstringstream ss;
            ss << L"$ErrorActionPreference = 'SilentlyContinue'\r\n"
               << L"try { Wait-Process -Id " << pid << L" -ErrorAction SilentlyContinue } catch {}\r\n"
               << L"$msi = '" << psDownloadedPath << L"'\r\n"
               << L"$exe = '" << psExePath << L"'\r\n"
               << L"$p = Start-Process -FilePath '" << psMsiExec << L"' -ArgumentList @('/i', ('\"' + $msi + '\"'), '/passive', '/norestart') -Wait -PassThru\r\n"
               << L"$err = if ($p) { $p.ExitCode } else { -1 }\r\n"
               << L"if ($err -ne 0 -and $err -ne 3010 -and $err -ne 1602 -and $err -ne 1223) {\r\n"
               << L"  try {\r\n"
               << L"    (New-Object -ComObject WScript.Shell).Popup(\"ClickBrightness could not apply the update (installer exit code $err). The previous version will be restarted.\", 0, \"ClickBrightness Update Failed\", 48) | Out-Null\r\n"
               << L"  } catch {}\r\n"
               << L"}\r\n"
               << L"if (Test-Path -LiteralPath $exe) {\r\n"
               << L"  Start-Process -FilePath $exe\r\n"
               << L"}\r\n"
               << L"$dir = Split-Path -Parent $MyInvocation.MyCommand.Path\r\n"
               << L"Remove-Item -LiteralPath $msi -Force -ErrorAction SilentlyContinue\r\n"
               << L"Remove-Item -LiteralPath $MyInvocation.MyCommand.Path -Force -ErrorAction SilentlyContinue\r\n"
               << L"if ($dir -and (Test-Path -LiteralPath $dir) -and -not (Get-ChildItem -LiteralPath $dir -Force -ErrorAction SilentlyContinue)) {\r\n"
               << L"  Remove-Item -LiteralPath $dir -Force -ErrorAction SilentlyContinue\r\n"
               << L"}\r\n";

            if (!WriteUtf8BomScript(scriptPath, ss.str()))
            {
                cleanupUpdateArtifacts({}, scriptPath);
                result.errorMessage = L"Failed to create updater helper script.";
                return result;
            }

            if (shouldCancel && shouldCancel())
            {
                cleanupUpdateArtifacts({}, scriptPath);
                result.errorMessage = L"Update cancelled.";
                return result;
            }

            std::wstring psExe = GetSystem32Path(L"WindowsPowerShell\\v1.0\\powershell.exe");
            std::wstring scriptParams = L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + scriptPath.wstring() + L"\"";
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.lpVerb = L"open";
            sei.lpFile = psExe.c_str();
            sei.lpParameters = scriptParams.c_str();
            sei.nShow = SW_HIDE;
            if (!ShellExecuteExW(&sei))
            {
                cleanupUpdateArtifacts({}, scriptPath);
                result.errorMessage = L"Failed to launch installer.";
                return result;
            }

            result.success = true;
            result.shouldExitApp = true;
            return result;
        }
        else
        {
            // Portable ZIP: extract FIRST before closing the running app.
            std::filesystem::path extractDir = tempDir / L"extracted";
            ec.clear();
            std::filesystem::remove_all(extractDir, ec);
            ec.clear();
            if (!std::filesystem::create_directories(extractDir, ec) && ec)
            {
                cleanupUpdateArtifacts(extractDir);
                result.errorMessage = L"Failed to prepare extraction directory for portable update.";
                return result;
            }

            std::wstring psExe = GetSystem32Path(L"WindowsPowerShell\\v1.0\\powershell.exe");
            std::wstring psCmd = L"\"" + psExe + L"\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"Expand-Archive -LiteralPath '"
                + EscapePowerShellSingleQuoted(downloadedPath)
                + L"' -DestinationPath '"
                + EscapePowerShellSingleQuoted(extractDir.wstring())
                + L"' -Force\"";

            DWORD exitCode = 1;
            if (!RunHiddenProcessAndWait(psCmd, 120000, exitCode, psExe.c_str()) || exitCode != 0)
            {
                cleanupUpdateArtifacts(extractDir);
                result.errorMessage = L"Failed to extract portable update archive.";
                return result;
            }

            if (shouldCancel && shouldCancel())
            {
                cleanupUpdateArtifacts(extractDir);
                result.errorMessage = L"Update cancelled.";
                return result;
            }

            std::filesystem::path extractedExe = extractDir / L"ClickBrightness.exe";
            if (!std::filesystem::exists(extractedExe, ec))
            {
                cleanupUpdateArtifacts(extractDir);
                result.errorMessage = L"Portable archive did not contain ClickBrightness.exe.";
                return result;
            }

            std::filesystem::path appDir = std::filesystem::path(exePath).parent_path();
            std::filesystem::path scriptPath = tempDir / L"apply_portable_update.ps1";
            DWORD pid = GetCurrentProcessId();

            std::wstring psExtractDir = EscapePowerShellSingleQuoted(extractDir.wstring());
            std::wstring psAppDir = EscapePowerShellSingleQuoted(appDir.wstring());
            std::wstring psExePath = EscapePowerShellSingleQuoted(exePath);
            std::wstring psDownloadedPath = EscapePowerShellSingleQuoted(downloadedPath);
            std::wstring psRobocopy = EscapePowerShellSingleQuoted(GetSystem32Path(L"robocopy.exe"));

            std::wstringstream ss;
            ss << L"$ErrorActionPreference = 'SilentlyContinue'\r\n"
               << L"try { Wait-Process -Id " << pid << L" -ErrorAction SilentlyContinue } catch {}\r\n"
               << L"$src = '" << psExtractDir << L"'\r\n"
               << L"$dst = '" << psAppDir << L"'\r\n"
               << L"$exe = '" << psExePath << L"'\r\n"
               << L"$zip = '" << psDownloadedPath << L"'\r\n"
               << L"& '" << psRobocopy << L"' $src $dst /E /IS /IT /R:5 /W:1 /XF settings.ini simulated_settings.ini *.log | Out-Null\r\n"
               << L"$err = $LASTEXITCODE\r\n"
               << L"Remove-Item -LiteralPath $src -Recurse -Force -ErrorAction SilentlyContinue\r\n"
               << L"Remove-Item -LiteralPath $zip -Force -ErrorAction SilentlyContinue\r\n"
               << L"if ($err -ge 8) {\r\n"
               << L"  try {\r\n"
               << L"    (New-Object -ComObject WScript.Shell).Popup(\"ClickBrightness could not apply the portable update (robocopy exit code $err). Some files may be in use or write-protected. The previous version will be restarted.\", 0, \"ClickBrightness Update Failed\", 48) | Out-Null\r\n"
               << L"  } catch {}\r\n"
               << L"}\r\n"
               << L"if (Test-Path -LiteralPath $exe) {\r\n"
               << L"  Start-Process -FilePath $exe\r\n"
               << L"}\r\n"
               << L"$dir = Split-Path -Parent $MyInvocation.MyCommand.Path\r\n"
               << L"Remove-Item -LiteralPath $MyInvocation.MyCommand.Path -Force -ErrorAction SilentlyContinue\r\n"
               << L"if ($dir -and (Test-Path -LiteralPath $dir) -and -not (Get-ChildItem -LiteralPath $dir -Force -ErrorAction SilentlyContinue)) {\r\n"
               << L"  Remove-Item -LiteralPath $dir -Force -ErrorAction SilentlyContinue\r\n"
               << L"}\r\n";

            if (!WriteUtf8BomScript(scriptPath, ss.str()))
            {
                cleanupUpdateArtifacts(extractDir, scriptPath);
                result.errorMessage = L"Failed to create portable update helper script.";
                return result;
            }

            if (shouldCancel && shouldCancel())
            {
                cleanupUpdateArtifacts(extractDir, scriptPath);
                result.errorMessage = L"Update cancelled.";
                return result;
            }

            std::wstring scriptParams = L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + scriptPath.wstring() + L"\"";
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.lpVerb = L"open";
            sei.lpFile = psExe.c_str();
            sei.lpParameters = scriptParams.c_str();
            sei.nShow = SW_HIDE;
            if (!ShellExecuteExW(&sei))
            {
                cleanupUpdateArtifacts(extractDir, scriptPath);
                result.errorMessage = L"Failed to launch portable update helper.";
                return result;
            }

            result.success = true;
            result.shouldExitApp = true;
            return result;
        }
    }
}
