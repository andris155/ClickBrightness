#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <initializer_list>
#include <cwctype>

class LocalizationManager {
public:
    static LocalizationManager& GetInstance();

    void Initialize(const std::wstring& baseDir = L"");
    void SetLanguage(const std::wstring& langCode);

    std::wstring Get(const std::wstring& key, const std::wstring& fallback = L"") const;
    std::wstring GetWindowsDisplayLanguage() const;

    // Safely substitutes printf-style placeholders (%s, %d, %02d, %%) from a localized
    // template without invoking swprintf_s on untrusted format strings.
    static std::wstring Format(const std::wstring& tmpl, std::initializer_list<std::wstring> args) {
        std::wstring out;
        out.reserve(tmpl.size() + 32);
        auto it = args.begin();
        for (size_t i = 0; i < tmpl.size(); ++i) {
            if (tmpl[i] == L'%' && i + 1 < tmpl.size()) {
                if (tmpl[i + 1] == L'%') {
                    out.push_back(L'%');
                    ++i;
                    continue;
                }
                size_t j = i + 1;
                bool zeroPad = false;
                int width = 0;
                if (j < tmpl.size() && tmpl[j] == L'0') {
                    zeroPad = true;
                    ++j;
                }
                while (j < tmpl.size() && iswdigit(tmpl[j])) {
                    if (width < 64) {
                        width = width * 10 + (tmpl[j] - L'0');
                    }
                    ++j;
                }
                if (width > 64) {
                    width = 64;
                }
                if (j < tmpl.size() && (tmpl[j] == L's' || tmpl[j] == L'd' || tmpl[j] == L'i' || tmpl[j] == L'u')) {
                    if (it != args.end()) {
                        std::wstring val = *it++;
                        if (tmpl[j] != L's' && width > 0 && static_cast<int>(val.size()) < width) {
                            size_t insertPos = (zeroPad && !val.empty() && val[0] == L'-') ? 1 : 0;
                            val.insert(insertPos, static_cast<size_t>(width) - val.size(), zeroPad ? L'0' : L' ');
                        }
                        out += val;
                    }
                    i = j;
                    continue;
                }
            }
            out.push_back(tmpl[i]);
        }
        return out;
    }

    struct LanguageItem {
        std::wstring code;       // e.g. "default", "en-US", "de-DE"
        std::wstring displayName;// e.g. "Follow Windows", "English (United States)"
    };

    std::vector<LanguageItem> GetAvailableLanguages() const;

private:
    LocalizationManager();
    ~LocalizationManager() = default;

    void ScanLanguageFiles();
    bool LoadLanguageFile(const std::wstring& filePath, std::unordered_map<std::wstring, std::wstring>& targetMap, std::wstring& outCode, std::wstring& outName);
    std::wstring DetectWindowsLanguage() const;
    void LoadBuiltInDefaults();

    mutable std::recursive_mutex m_mutex;
    std::wstring m_langDir;
    std::wstring m_configuredLang; // "default", "en-US", etc.
    std::wstring m_effectiveLang;  // actual loaded lang, e.g. "en-US"

    std::unordered_map<std::wstring, std::wstring> m_strings;
    std::unordered_map<std::wstring, std::wstring> m_fallbackStrings; // en-US fallback
    std::vector<LanguageItem> m_availableLanguages;
};

#define g_Loc LocalizationManager::GetInstance()
