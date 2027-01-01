#include "profiles.h"

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <charconv>
#include <unordered_set>

namespace wgc_itm {

std::atomic<int> ProfileTestHooks::failWrite{0};
std::atomic<int> ProfileTestHooks::failHandleDispose{0};
std::atomic<uint32_t> ProfileTestHooks::appFolderUses{0};
std::atomic<void (*)(const std::wstring&)> ProfileTestHooks::onCleanupBeforeFallback{nullptr};

namespace {

constexpr size_t kMaxPresetBytes = 64u * 1024u;
constexpr wchar_t kNameTaken[] = L"A preset with that name already exists. Use Save As again to replace it.";

constexpr const char* kRequiredKeys[] = {
    "version",
    "sourceEotf", "targetGamma",
    "paperWhiteNits", "displayPeakNits", "saturation",
    "toneCurve", "expansionStart", "rationalShape",
    "adaptation", "releaseSeconds",
    "rcas", "rcasAmount", "denoise",
    "deband", "multiScale", "fineRadius", "wideRadius",
    "threshold", "grainProtect", "animateTaps",
    "marginDimmer", "marginWhiteNits", "marginFeather",
    "top", "bottom", "left", "right",
    "preview", "split", "presentation"
};

// Added in preset version 2. A version 1 preset must contain exactly the list above.
constexpr const char* kVersion2Keys[] = {
    "analysisOverlay", "showMetricsHud", "showWaveform", "showCie",
    "shotMode", "shotSize", "shotIncludeHud"
};

// Added in preset version 3. A version 2 preset must contain exactly v1 + v2 keys.
constexpr const char* kVersion3Keys[] = {
    "aplFloor", "emissiveLift", "gamutTarget", "highlightSat",
    "specularBlowout", "localHighlights", "localHighlightFloor", "outputDither"
};

// Added in preset version 4. A version 3 preset must contain exactly v1 + v2 + v3 keys.
constexpr const char* kVersion4Keys[] = {
    "renofxStart", "renofxRamp", "renofxGamutExp", "uiMaskFile", "invertMask"
};

constexpr wchar_t kDefaultName[] = L"Default";
constexpr wchar_t kDefaultOverrideFile[] = L"Default.local.json"; // not a valid preset name, so users cannot pick it

bool IsDefaultName(const std::wstring& name) {
    return _wcsicmp(name.c_str(), kDefaultName) == 0;
}

std::wstring JoinPath(const std::wstring& dir, const std::wstring& leaf) {
    std::wstring path = dir;
    if (!path.empty() && path.back() != L'\\') path.push_back(L'\\');
    return path + leaf;
}

// Only "not found" counts as absent; anything unreadable is treated as existing.
bool FileMayExist(const std::wstring& path, std::wstring* outActualLeaf = nullptr) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(path.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        return err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND;
    }
    FindClose(h);
    if (outActualLeaf) *outActualLeaf = fd.cFileName;
    return true;
}

std::wstring WriteLeaf(const std::wstring& name) {
    return IsDefaultName(name) ? std::wstring(kDefaultOverrideFile) : name + L".json";
}

std::wstring ReadLeaf(const std::wstring& dir, const std::wstring& name) {
    if (IsDefaultName(name) && !FileMayExist(JoinPath(dir, kDefaultOverrideFile))) return name + L".json";
    return WriteLeaf(name);
}

bool IsReservedDeviceName(const std::wstring& upper) {
    static constexpr const wchar_t* kReserved[] = {
        L"CON", L"PRN", L"AUX", L"NUL",
        L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6", L"COM7", L"COM8", L"COM9",
        L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9"
    };
    for (const wchar_t* r : kReserved) {
        if (upper == r) return true;
    }
    return false;
}

bool ValidateUtf8Strict(const std::string& s) {
    if (s.empty()) return false;
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    return len > 0;
}

bool IsReparsePointOrEscape(const std::wstring& dir, const std::wstring& filePath) {
    DWORD dirAttr = GetFileAttributesW(dir.c_str());
    if (dirAttr == INVALID_FILE_ATTRIBUTES) return true;
    if (!(dirAttr & FILE_ATTRIBUTE_DIRECTORY)) return true;
    if (dirAttr & FILE_ATTRIBUTE_REPARSE_POINT) return true;

    DWORD fileAttr = GetFileAttributesW(filePath.c_str());
    if (fileAttr != INVALID_FILE_ATTRIBUTES && (fileAttr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return true;
    }

    // Verify canonical prefix stays inside dir
    std::wstring normDir = dir;
    if (!normDir.empty() && normDir.back() != L'\\') normDir.push_back(L'\\');
    if (filePath.size() <= normDir.size()) return true;
    if (_wcsnicmp(filePath.c_str(), normDir.c_str(), normDir.size()) != 0) return true;
    return false;
}

std::wstring NormalizeFullPath(const std::wstring& p) {
    if (p.empty()) return {};
    DWORD needed = GetFullPathNameW(p.c_str(), 0, nullptr, nullptr);
    if (needed == 0) return {};
    std::wstring buf(static_cast<size_t>(needed), L'\0');
    DWORD written = GetFullPathNameW(p.c_str(), needed, buf.data(), nullptr);
    if (written == 0) return {};
    if (written >= needed) {
        buf.assign(static_cast<size_t>(written) + 1, L'\0');
        DWORD written2 = GetFullPathNameW(p.c_str(), written + 1, buf.data(), nullptr);
        if (written2 == 0 || written2 >= written + 1) return {};
        buf.resize(written2);
        return buf;
    }
    buf.resize(written);
    return buf;
}

bool RenamePresetHandle(HANDLE h, const std::wstring& fullDestPath, bool replaceIfExists, DWORD& outErr) noexcept {
    outErr = 0;
    if (h == INVALID_HANDLE_VALUE || h == nullptr || fullDestPath.empty()) {
        outErr = ERROR_INVALID_PARAMETER;
        return false;
    }
    constexpr size_t kHeaderBytes = offsetof(FILE_RENAME_INFO, FileName);
    if (fullDestPath.size() > (static_cast<size_t>(0xFFFFFFFFu) - kHeaderBytes - sizeof(wchar_t)) / sizeof(wchar_t)) {
        outErr = ERROR_FILENAME_EXCED_RANGE;
        return false;
    }
    const size_t nameBytes = fullDestPath.size() * sizeof(wchar_t);
    const size_t totalBytes = kHeaderBytes + nameBytes;
    const size_t allocBytes = totalBytes + sizeof(wchar_t);
    try {
        std::vector<uint8_t> buf(allocBytes, 0);
        auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
        info->ReplaceIfExists = replaceIfExists ? TRUE : FALSE;
        info->RootDirectory = nullptr;
        info->FileNameLength = static_cast<DWORD>(nameBytes);
        std::memcpy(info->FileName, fullDestPath.data(), nameBytes);
        if (!SetFileInformationByHandle(h, FileRenameInfo, info, static_cast<DWORD>(totalBytes))) {
            outErr = GetLastError();
            return false;
        }
        return true;
    } catch (...) {
        outErr = ERROR_NOT_ENOUGH_MEMORY;
        return false;
    }
}

bool DeletePresetIfIdentityMatches(const std::wstring& fullPath, const FileIdentity& expected, bool& outNotFound) noexcept {
    outNotFound = false;
    if (fullPath.empty() || !expected.valid) return false;
    HANDLE dh = CreateFileW(fullPath.c_str(), DELETE | FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (dh == INVALID_HANDLE_VALUE) {
        outNotFound = (GetLastError() == ERROR_FILE_NOT_FOUND);
        return false;
    }
    bool deleted = false;
    if (CaptureFileIdentity(dh).Matches(expected)) {
        FILE_DISPOSITION_INFO fdi{};
        fdi.DeleteFile = TRUE;
        deleted = SetFileInformationByHandle(dh, FileDispositionInfo, &fdi, sizeof(fdi)) != FALSE;
    }
    CloseHandle(dh);
    return deleted;
}

void DisposePresetTempHandle(HANDLE& h, const std::wstring& tmpPath, const FileIdentity& createdId,
                             std::wstring& outErr, const wchar_t* baseErr) {
    bool dispOk = false;
    if (h != INVALID_HANDLE_VALUE && h != nullptr) {
        if (ProfileTestHooks::failHandleDispose.exchange(0) == 0) {
            FILE_DISPOSITION_INFO fdi{};
            fdi.DeleteFile = TRUE;
            dispOk = SetFileInformationByHandle(h, FileDispositionInfo, &fdi, sizeof(fdi)) != FALSE;
        }
        CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
    if (dispOk) {
        outErr = baseErr;
        return;
    }
    if (auto hook = ProfileTestHooks::onCleanupBeforeFallback.load()) {
        hook(tmpPath);
    }
    bool notFound = false;
    const bool deleted = createdId.valid && DeletePresetIfIdentityMatches(tmpPath, createdId, notFound);
    outErr = baseErr;
    if (!deleted && !notFound) {
        const size_t slash = tmpPath.find_last_of(L'\\');
        const std::wstring leafName = (slash != std::wstring::npos) ? tmpPath.substr(slash + 1) : tmpPath;
        outErr += L"; temporary file left on disk: ";
        outErr += leafName;
    }
}

// Escape-aware flat JSON scanner that rejects duplicate keys, non-flat nesting, and trailing content.
bool ScanFlatObjectKeys(const std::string& s, std::unordered_set<std::string>& outKeys, std::wstring& outErr) {
    outKeys.clear();
    size_t i = 0;
    const size_t n = s.size();
    auto skipWs = [&]() {
        while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    };
    auto parseString = [&](std::string& out) -> bool {
        out.clear();
        if (i >= n || s[i] != '"') return false;
        ++i;
        while (i < n) {
            char c = s[i++];
            if (c == '"') return true;
            if (c == '\\') {
                if (i >= n) return false;
                char e = s[i++];
                switch (e) {
                case '"': case '\\': case '/': out.push_back(e); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                    if (i + 4 > n) return false;
                    out.append("\\u");
                    out.append(s.data() + i, 4);
                    i += 4;
                    break;
                default: return false;
                }
            } else if (static_cast<unsigned char>(c) < 0x20) {
                return false;
            } else {
                out.push_back(c);
            }
        }
        return false;
    };

    skipWs();
    if (i >= n || s[i] != '{') {
        outErr = L"JSON root must be an object";
        return false;
    }
    ++i;
    skipWs();
    if (i < n && s[i] == '}') {
        ++i;
        skipWs();
        if (i != n) {
            outErr = L"Trailing content after JSON object";
            return false;
        }
        return true;
    }

    for (;;) {
        skipWs();
        std::string key;
        if (!parseString(key)) {
            outErr = L"Invalid JSON key";
            return false;
        }
        if (!outKeys.insert(key).second) {
            outErr = L"Duplicate JSON key: " + Utf8ToWide(key);
            return false;
        }
        skipWs();
        if (i >= n || s[i] != ':') {
            outErr = L"Expected ':' after key";
            return false;
        }
        ++i;
        skipWs();
        if (i >= n) {
            outErr = L"Truncated JSON value";
            return false;
        }
        if (s[i] == '{' || s[i] == '[') {
            outErr = L"Nested objects/arrays not allowed in preset JSON";
            return false;
        }
        if (s[i] == '"') {
            std::string dummy;
            if (!parseString(dummy)) {
                outErr = L"Invalid JSON string value";
                return false;
            }
        } else {
            while (i < n && s[i] != ',' && s[i] != '}' &&
                   s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') {
                ++i;
            }
        }
        skipWs();
        if (i >= n) {
            outErr = L"Truncated JSON object";
            return false;
        }
        if (s[i] == ',') {
            ++i;
            continue;
        }
        if (s[i] == '}') {
            ++i;
            skipWs();
            if (i != n) {
                outErr = L"Trailing content after JSON object";
                return false;
            }
            return true;
        }
        outErr = L"Unexpected token in JSON object";
        return false;
    }
}

bool GetNumberField(const winrt::Windows::Data::Json::JsonObject& obj, const wchar_t* key,
                    double lo, double hi, float& outVal, std::wstring& outErr, double* outDouble = nullptr) {
    using winrt::Windows::Data::Json::JsonValueType;
    if (!obj.HasKey(key)) {
        outErr = std::wstring(L"Missing key: ") + key;
        return false;
    }
    auto val = obj.GetNamedValue(key);
    if (val.ValueType() != JsonValueType::Number) {
        outErr = std::wstring(L"Expected number for key: ") + key;
        return false;
    }
    double d = val.GetNumber();
    if (!std::isfinite(d) || d < lo || d > hi) {
        outErr = std::wstring(L"Out-of-range value for key: ") + key;
        return false;
    }
    if (outDouble) *outDouble = d;
    outVal = static_cast<float>(d);
    return true;
}

bool GetBoolField(const winrt::Windows::Data::Json::JsonObject& obj, const wchar_t* key,
                  bool& outVal, std::wstring& outErr) {
    using winrt::Windows::Data::Json::JsonValueType;
    if (!obj.HasKey(key)) {
        outErr = std::wstring(L"Missing key: ") + key;
        return false;
    }
    auto val = obj.GetNamedValue(key);
    if (val.ValueType() != JsonValueType::Boolean) {
        outErr = std::wstring(L"Expected boolean for key: ") + key;
        return false;
    }
    outVal = val.GetBoolean();
    return true;
}

bool GetStringField(const winrt::Windows::Data::Json::JsonObject& obj, const wchar_t* key,
                    std::wstring& outVal, std::wstring& outErr) {
    using winrt::Windows::Data::Json::JsonValueType;
    if (!obj.HasKey(key)) {
        outErr = std::wstring(L"Missing key: ") + key;
        return false;
    }
    auto val = obj.GetNamedValue(key);
    if (val.ValueType() != JsonValueType::String) {
        outErr = std::wstring(L"Expected string for key: ") + key;
        return false;
    }
    const winrt::hstring text = val.GetString();
    outVal.assign(text.data(), text.size()); // keeps an embedded NUL, so validation can refuse it
    return true;
}

} // namespace

std::wstring ProfileStore::DefaultPresetsDir() {
    ProfileTestHooks::appFolderUses.fetch_add(1, std::memory_order_relaxed);
    return GetExeDirectory() + L"presets";
}

bool ProfileStore::IsValidPresetName(const std::wstring& name) {
    if (name.empty() || name.size() > 48) return false;
    if (name.back() == L' ') return false;
    std::wstring upper;
    upper.reserve(name.size());
    for (wchar_t ch : name) {
        bool ok = (ch >= L'A' && ch <= L'Z') ||
                  (ch >= L'a' && ch <= L'z') ||
                  (ch >= L'0' && ch <= L'9') ||
                  ch == L' ' || ch == L'_' || ch == L'-';
        if (!ok) return false;
        upper.push_back((ch >= L'a' && ch <= L'z') ? static_cast<wchar_t>(ch - L'a' + L'A') : ch);
    }
    if (IsReservedDeviceName(upper)) return false;
    return true;
}

bool ProfileStore::PresetExists(const std::wstring& dir, const std::wstring& name, std::wstring* outActualName) {
    if (outActualName) *outActualName = name;
    if (!IsValidPresetName(name)) return false;
    if (IsDefaultName(name)) {
        if (outActualName) *outActualName = kDefaultName;
        return FileMayExist(JoinPath(dir, kDefaultOverrideFile)) || FileMayExist(JoinPath(dir, name + L".json"));
    }
    std::wstring actual;
    if (!FileMayExist(JoinPath(dir, name + L".json"), &actual)) return false;
    if (outActualName && actual.size() == name.size() + 5) *outActualName = actual.substr(0, name.size());
    return true;
}

std::wstring ProfileStore::LogicalName(const std::wstring& name) {
    return IsDefaultName(name) ? std::wstring(kDefaultName) : name;
}

bool ProfileStore::ListPresets(const std::wstring& dir, std::vector<std::wstring>& outNames) {
    outNames.clear();
    DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return false;
    }
    std::wstring pattern = dir;
    if (!pattern.empty() && pattern.back() != L'\\') pattern.push_back(L'\\');
    pattern += L"*.json";

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return true;
    bool hasOverride = false;
    do {
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        std::wstring fname = fd.cFileName;
        hasOverride = hasOverride || _wcsicmp(fname.c_str(), kDefaultOverrideFile) == 0;
        if (fname.size() > 5 && _wcsicmp(fname.c_str() + fname.size() - 5, L".json") == 0) {
            std::wstring base = fname.substr(0, fname.size() - 5);
            if (IsValidPresetName(base)) {
                outNames.push_back(std::move(base));
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    // Both files of Default are one entry, also when only the private one exists.
    if (hasOverride && std::none_of(outNames.begin(), outNames.end(), IsDefaultName)) outNames.push_back(kDefaultName);
    std::sort(outNames.begin(), outNames.end());
    return true;
}

bool ProfileStore::ParseJsonStrict(const std::string& utf8, Settings& outSettings, std::wstring& outErr) {
    if (utf8.empty() || utf8.size() > kMaxPresetBytes) {
        outErr = L"Preset size invalid";
        return false;
    }
    if (!ValidateUtf8Strict(utf8)) {
        outErr = L"Invalid UTF-8 encoding";
        return false;
    }

    std::unordered_set<std::string> keys;
    if (!ScanFlatObjectKeys(utf8, keys, outErr)) return false;

    try {
        using winrt::Windows::Data::Json::JsonObject;
        using winrt::Windows::Data::Json::JsonValueType;
        JsonObject obj = JsonObject::Parse(Utf8ToWide(utf8));

        if (!obj.HasKey(L"version")) {
            outErr = L"Missing key: version";
            return false;
        }
        auto verVal = obj.GetNamedValue(L"version");
        if (verVal.ValueType() != JsonValueType::Number) {
            outErr = L"version must be a number";
            return false;
        }
        const double verNum = verVal.GetNumber();
        if (!std::isfinite(verNum) || (verNum != 1.0 && verNum != 2.0 && verNum != 3.0 && verNum != 4.0)) {
            outErr = L"Unsupported preset version";
            return false;
        }

        std::unordered_set<std::string> expected;
        for (const char* k : kRequiredKeys) expected.insert(k);
        if (verNum >= 2.0) {
            for (const char* k : kVersion2Keys) expected.insert(k);
        }
        if (verNum >= 3.0) {
            for (const char* k : kVersion3Keys) expected.insert(k);
        }
        if (verNum >= 4.0) {
            for (const char* k : kVersion4Keys) expected.insert(k);
        }
        for (const auto& k : keys) {
            if (expected.find(k) == expected.end()) {
                outErr = L"Unknown key in preset JSON: " + Utf8ToWide(k);
                return false;
            }
        }
        if (keys.size() != expected.size()) {
            outErr = L"Missing keys in preset JSON";
            return false;
        }

        Settings s{};
        std::wstring str;

        if (!GetStringField(obj, L"sourceEotf", str, outErr)) return false;
        if (str == L"gamma22") s.sourceEotf = SourceEotf::Gamma22;
        else if (str == L"gamma24") s.sourceEotf = SourceEotf::Gamma24;
        else if (str == L"srgb") s.sourceEotf = SourceEotf::Srgb;
        else { outErr = L"Invalid sourceEotf"; return false; }

        double peakDouble = 0.0;
        double marginWhiteDouble = 0.0;
        if (!GetNumberField(obj, L"targetGamma", 2.0, 2.6, s.targetGamma, outErr)) return false;
        if (!GetNumberField(obj, L"paperWhiteNits", 80.0, 350.0, s.paperWhiteNits, outErr)) return false;
        if (!GetNumberField(obj, L"displayPeakNits", 400.0, 4000.0, s.displayPeakNits, outErr, &peakDouble)) return false;
        if (!GetNumberField(obj, L"saturation", 0.0, 1.5, s.saturation, outErr)) return false;

        if (!GetStringField(obj, L"toneCurve", str, outErr)) return false;
        if (str == L"smoothPQ") s.toneCurve = ToneCurve::SmoothPQ;
        else if (str == L"rational") s.toneCurve = ToneCurve::Rational;
        else if (str == L"renofx" && verNum >= 4.0) s.toneCurve = ToneCurve::RenoFX;
        else { outErr = L"Invalid toneCurve"; return false; }

        if (!GetNumberField(obj, L"expansionStart", 0.20, 0.90, s.expansionStart, outErr)) return false;
        if (!GetNumberField(obj, L"rationalShape", 1.3, 4.0, s.rationalShape, outErr)) return false;

        if (!GetStringField(obj, L"adaptation", str, outErr)) return false;
        if (str == L"off") s.adaptation = AdaptationMode::Off;
        else if (str == L"smoothAsymmetric") s.adaptation = AdaptationMode::SmoothAsymmetric;
        else { outErr = L"Invalid adaptation"; return false; }

        if (!GetNumberField(obj, L"releaseSeconds", 0.05, 5.0, s.releaseSeconds, outErr)) return false;
        if (!GetBoolField(obj, L"rcas", s.rcas, outErr)) return false;
        if (!GetNumberField(obj, L"rcasAmount", 0.0, 1.0, s.rcasAmount, outErr)) return false;
        if (!GetBoolField(obj, L"denoise", s.denoise, outErr)) return false;
        if (!GetBoolField(obj, L"deband", s.deband, outErr)) return false;
        if (!GetBoolField(obj, L"multiScale", s.multiScale, outErr)) return false;
        if (!GetNumberField(obj, L"fineRadius", 2.0, 64.0, s.fineRadius, outErr)) return false;
        if (!GetNumberField(obj, L"wideRadius", 4.0, 128.0, s.wideRadius, outErr)) return false;
        if (!GetNumberField(obj, L"threshold", 0.5, 6.0, s.threshold, outErr)) return false;
        if (!GetNumberField(obj, L"grainProtect", 0.25, 6.0, s.grainProtect, outErr)) return false;
        if (!GetBoolField(obj, L"animateTaps", s.animateTaps, outErr)) return false;
        if (!GetBoolField(obj, L"marginDimmer", s.marginDimmer, outErr)) return false;
        if (!GetNumberField(obj, L"marginWhiteNits", 80.0, 4000.0, s.marginWhiteNits, outErr, &marginWhiteDouble)) return false;
        if (!GetNumberField(obj, L"marginFeather", 0.005, 0.20, s.marginFeather, outErr)) return false;
        if (!GetNumberField(obj, L"top", 0.0, 0.5, s.top, outErr)) return false;
        if (!GetNumberField(obj, L"bottom", 0.0, 0.5, s.bottom, outErr)) return false;
        if (!GetNumberField(obj, L"left", 0.0, 0.5, s.left, outErr)) return false;
        if (!GetNumberField(obj, L"right", 0.0, 0.5, s.right, outErr)) return false;

        if (!GetStringField(obj, L"preview", str, outErr)) return false;
        if (str == L"off") s.preview = DebugMode::Off;
        else if (str == L"split") s.preview = DebugMode::Split;
        else if (str == L"heatmap") s.preview = DebugMode::Heatmap;
        else if (str == L"gate") s.preview = DebugMode::Gate;
        else if (str == L"gamut" && verNum >= 2.0) s.preview = DebugMode::Gamut;
        else if (str == L"clip" && verNum >= 2.0) s.preview = DebugMode::Clip;
        else { outErr = L"Invalid preview"; return false; }

        if (!GetNumberField(obj, L"split", 0.0, 1.0, s.split, outErr)) return false;

        if (!GetStringField(obj, L"presentation", str, outErr)) return false;
        if (str == L"lowLatency") s.presentation = PresentationMode::LowLatency;
        else if (str == L"synchronized") s.presentation = PresentationMode::Synchronized;
        else { outErr = L"Invalid presentation"; return false; }

        if (verNum >= 2.0) {
            if (!GetBoolField(obj, L"analysisOverlay", s.analysisOverlay, outErr)) return false;
            if (!GetBoolField(obj, L"showMetricsHud", s.showMetricsHud, outErr)) return false;
            if (!GetBoolField(obj, L"showWaveform", s.showWaveform, outErr)) return false;
            if (!GetBoolField(obj, L"showCie", s.showCie, outErr)) return false;
            if (!GetStringField(obj, L"shotMode", str, outErr)) return false;
            if (str == L"after") s.shotMode = ShotMode::After;
            else if (str == L"pair") s.shotMode = ShotMode::Pair;
            else if (str == L"sideBySide") s.shotMode = ShotMode::SideBySide;
            else { outErr = L"Invalid shotMode"; return false; }
            if (!GetStringField(obj, L"shotSize", str, outErr)) return false;
            if (str == L"discord") s.shotSize = ShotSize::Discord;
            else if (str == L"lossless") s.shotSize = ShotSize::Lossless;
            else { outErr = L"Invalid shotSize"; return false; }
            if (!GetBoolField(obj, L"shotIncludeHud", s.shotIncludeHud, outErr)) return false;
        }

        if (verNum >= 3.0) {
            if (!GetNumberField(obj, L"aplFloor", 0.20, 0.85, s.aplFloor, outErr)) return false;
            if (!GetNumberField(obj, L"emissiveLift", 0.0, 0.35, s.emissiveLift, outErr)) return false;
            if (!GetStringField(obj, L"gamutTarget", str, outErr)) return false;
            if (str == L"rec709") s.gamutTarget = GamutTarget::Rec709;
            else if (str == L"displayP3") s.gamutTarget = GamutTarget::DisplayP3;
            else if (str == L"bt2020") s.gamutTarget = GamutTarget::Bt2020;
            else { outErr = L"Invalid gamutTarget"; return false; }
            if (!GetNumberField(obj, L"highlightSat", 0.0, 0.40, s.highlightSat, outErr)) return false;
            if (!GetNumberField(obj, L"specularBlowout", 0.0, 1.0, s.specularBlowout, outErr)) return false;
            if (!GetBoolField(obj, L"localHighlights", s.localHighlights, outErr)) return false;
            if (!GetNumberField(obj, L"localHighlightFloor", 0.15, 0.85, s.localHighlightFloor, outErr)) return false;
            if (!GetBoolField(obj, L"outputDither", s.outputDither, outErr)) return false;
        }

        if (verNum >= 4.0) {
            if (!GetNumberField(obj, L"renofxStart", 0.05, 0.60, s.renofxStart, outErr)) return false;
            if (!GetNumberField(obj, L"renofxRamp", 0.25, 4.0, s.renofxRamp, outErr)) return false;
            if (!GetNumberField(obj, L"renofxGamutExp", 0.0, 1.0, s.renofxGamutExp, outErr)) return false;
            // The file itself may be missing; that is a mask warning later, not a preset error.
            if (!GetStringField(obj, L"uiMaskFile", str, outErr)) return false;
            if (!str.empty() && !TryMaskLeaf(str, s.uiMaskFile)) { outErr = L"Invalid uiMaskFile"; return false; }
            if (!GetBoolField(obj, L"invertMask", s.invertMask, outErr)) return false;
            if (s.uiMaskFile.empty() && s.invertMask) { outErr = L"invertMask needs a uiMaskFile"; return false; }
        }

        if (marginWhiteDouble > peakDouble || s.marginWhiteNits > s.displayPeakNits) {
            outErr = L"Out-of-range value for key: marginWhiteNits (above displayPeakNits)";
            return false;
        }
        if (!s.IsValid()) {
            outErr = L"Preset failed final validation";
            return false;
        }
        outSettings = s;
        return true;
    } catch (...) {
        outErr = L"Malformed preset JSON";
        return false;
    }
}

std::string ProfileStore::SerializeJson(const Settings& inS) {
    // Never written if it could not be read back: the name is the only free text in a preset.
    if (!ValidStoredLeaf(inS.uiMaskFile) || (inS.uiMaskFile.empty() && inS.invertMask)) return {};
    Settings s = inS.Clamped();
    const char* eotfStr = (s.sourceEotf == SourceEotf::Gamma24) ? "gamma24"
                        : (s.sourceEotf == SourceEotf::Srgb) ? "srgb" : "gamma22";
    const char* curveStr = (s.toneCurve == ToneCurve::Rational) ? "rational"
                         : (s.toneCurve == ToneCurve::RenoFX) ? "renofx" : "smoothPQ"; // smoothPQ is PQ Quartic
    const char* adaptStr = (s.adaptation == AdaptationMode::SmoothAsymmetric) ? "smoothAsymmetric" : "off";
    const char* prevStr  = (s.preview == DebugMode::Split) ? "split"
                         : (s.preview == DebugMode::Heatmap) ? "heatmap"
                         : (s.preview == DebugMode::Gate) ? "gate"
                         : (s.preview == DebugMode::Gamut) ? "gamut"
                         : (s.preview == DebugMode::Clip) ? "clip" : "off";
    const char* shotModeStr = (s.shotMode == ShotMode::Pair) ? "pair"
                            : (s.shotMode == ShotMode::SideBySide) ? "sideBySide" : "after";
    const char* shotSizeStr = (s.shotSize == ShotSize::Lossless) ? "lossless" : "discord";
    const char* gamutStr = (s.gamutTarget == GamutTarget::Rec709) ? "rec709"
                         : (s.gamutTarget == GamutTarget::Bt2020) ? "bt2020" : "displayP3";
    auto b = [](bool v) { return v ? "true" : "false"; };
    const char* presStr  = (s.presentation == PresentationMode::Synchronized) ? "synchronized" : "lowLatency";

    // Shortest text that parses back to exactly the same float.
    auto f = [](float v) {
        char num[48]{};
        const auto r = std::to_chars(num, num + sizeof(num) - 1, v);
        return std::string(num, r.ptr);
    };

    char buf[3072]{};
    const int written = std::snprintf(buf, sizeof(buf),
        "{\n"
        "  \"version\": 4,\n"
        "  \"sourceEotf\": \"%s\",\n"
        "  \"targetGamma\": %s,\n"
        "  \"paperWhiteNits\": %s,\n"
        "  \"displayPeakNits\": %s,\n"
        "  \"saturation\": %s,\n"
        "  \"toneCurve\": \"%s\",\n"
        "  \"expansionStart\": %s,\n"
        "  \"rationalShape\": %s,\n"
        "  \"adaptation\": \"%s\",\n"
        "  \"releaseSeconds\": %s,\n"
        "  \"rcas\": %s,\n"
        "  \"rcasAmount\": %s,\n"
        "  \"denoise\": %s,\n"
        "  \"deband\": %s,\n"
        "  \"multiScale\": %s,\n"
        "  \"fineRadius\": %s,\n"
        "  \"wideRadius\": %s,\n"
        "  \"threshold\": %s,\n"
        "  \"grainProtect\": %s,\n"
        "  \"animateTaps\": %s,\n"
        "  \"marginDimmer\": %s,\n"
        "  \"marginWhiteNits\": %s,\n"
        "  \"marginFeather\": %s,\n"
        "  \"top\": %s,\n"
        "  \"bottom\": %s,\n"
        "  \"left\": %s,\n"
        "  \"right\": %s,\n"
        "  \"preview\": \"%s\",\n"
        "  \"split\": %s,\n"
        "  \"presentation\": \"%s\",\n"
        "  \"analysisOverlay\": %s,\n"
        "  \"showMetricsHud\": %s,\n"
        "  \"showWaveform\": %s,\n"
        "  \"showCie\": %s,\n"
        "  \"shotMode\": \"%s\",\n"
        "  \"shotSize\": \"%s\",\n"
        "  \"shotIncludeHud\": %s,\n"
        "  \"aplFloor\": %s,\n"
        "  \"emissiveLift\": %s,\n"
        "  \"gamutTarget\": \"%s\",\n"
        "  \"highlightSat\": %s,\n"
        "  \"specularBlowout\": %s,\n"
        "  \"localHighlights\": %s,\n"
        "  \"localHighlightFloor\": %s,\n"
        "  \"outputDither\": %s,\n"
        "  \"renofxStart\": %s,\n"
        "  \"renofxRamp\": %s,\n"
        "  \"renofxGamutExp\": %s,\n"
        "  \"uiMaskFile\": \"%s\",\n"
        "  \"invertMask\": %s\n"
        "}\n",
        eotfStr, f(s.targetGamma).c_str(), f(s.paperWhiteNits).c_str(), f(s.displayPeakNits).c_str(),
        f(s.saturation).c_str(), curveStr, f(s.expansionStart).c_str(), f(s.rationalShape).c_str(), adaptStr,
        f(s.releaseSeconds).c_str(), b(s.rcas), f(s.rcasAmount).c_str(), b(s.denoise), b(s.deband),
        b(s.multiScale), f(s.fineRadius).c_str(), f(s.wideRadius).c_str(), f(s.threshold).c_str(),
        f(s.grainProtect).c_str(), b(s.animateTaps), b(s.marginDimmer), f(s.marginWhiteNits).c_str(),
        f(s.marginFeather).c_str(), f(s.top).c_str(), f(s.bottom).c_str(), f(s.left).c_str(),
        f(s.right).c_str(), prevStr, f(s.split).c_str(), presStr,
        b(s.analysisOverlay), b(s.showMetricsHud), b(s.showWaveform), b(s.showCie),
        shotModeStr, shotSizeStr, b(s.shotIncludeHud),
        f(s.aplFloor).c_str(), f(s.emissiveLift).c_str(), gamutStr, f(s.highlightSat).c_str(),
        f(s.specularBlowout).c_str(), b(s.localHighlights), f(s.localHighlightFloor).c_str(),
        b(s.outputDither), f(s.renofxStart).c_str(), f(s.renofxRamp).c_str(), f(s.renofxGamutExp).c_str(),
        s.uiMaskFile.bytes.data(), b(s.invertMask));
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(buf)) return {};
    return std::string(buf, static_cast<size_t>(written));
}

bool ProfileStore::LoadPreset(const std::wstring& dir, const std::wstring& name,
                              Settings& outSettings, std::wstring& outErr) {
    if (!IsValidPresetName(name)) {
        outErr = L"Invalid preset name";
        return false;
    }
    const std::wstring path = JoinPath(dir, ReadLeaf(dir, name));
    if (IsReparsePointOrEscape(dir, path)) {
        outErr = L"Preset path rejected (reparse/escape)";
        return false;
    }

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        outErr = L"Preset file not found";
        return false;
    }
    BY_HANDLE_FILE_INFORMATION fi{};
    LARGE_INTEGER sz1{};
    if (!GetFileInformationByHandle(h, &fi) ||
        (fi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        !GetFileSizeEx(h, &sz1) || sz1.QuadPart <= 0 || sz1.QuadPart > static_cast<LONGLONG>(kMaxPresetBytes)) {
        CloseHandle(h);
        outErr = L"Preset file attributes or size invalid";
        return false;
    }

    std::string buf(static_cast<size_t>(sz1.QuadPart), '\0');
    DWORD readBytes = 0;
    BOOL ok = ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &readBytes, nullptr);
    LARGE_INTEGER sz2{};
    bool sameSize = GetFileSizeEx(h, &sz2) && (sz2.QuadPart == sz1.QuadPart);
    CloseHandle(h);
    if (!ok || readBytes != buf.size() || !sameSize) {
        outErr = L"Failed reading preset file stably";
        return false;
    }
    return ParseJsonStrict(buf, outSettings, outErr);
}

bool ProfileStore::SavePresetAtomic(const std::wstring& dir, const std::wstring& name,
                                    const Settings& s, std::wstring& outErr, FileIdentity* outIdentity,
                                    bool replaceIfExists) {
    if (outIdentity) *outIdentity = {};
    if (!IsValidPresetName(name)) {
        outErr = L"Invalid preset name (1..48 ASCII letters, digits, space, _, -)";
        return false;
    }
    if (!s.IsValid()) {
        outErr = L"Settings out of valid range";
        return false;
    }
    // Either file of Default counts as existing, though only the private one is ever written.
    if (!replaceIfExists && IsDefaultName(name) && PresetExists(dir, name)) {
        outErr = kNameTaken;
        return false;
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring fullBaseDir = NormalizeFullPath(dir);
    if (fullBaseDir.empty()) {
        outErr = L"Preset destination rejected (reparse/escape)";
        return false;
    }
    if (fullBaseDir.back() != L'\\') fullBaseDir.push_back(L'\\');
    std::wstring fullFinalPath = NormalizeFullPath(fullBaseDir + WriteLeaf(name));
    if (fullFinalPath.empty() || IsReparsePointOrEscape(fullBaseDir, fullFinalPath)) {
        outErr = L"Preset destination rejected (reparse/escape)";
        return false;
    }

    std::string json = SerializeJson(s);
    if (json.empty() || json.size() > kMaxPresetBytes) {
        outErr = L"Serialized preset size invalid";
        return false;
    }

    wchar_t tmpName[96]{};
    std::swprintf(tmpName, 96, L".tmp_%lu_%llu.json", GetCurrentProcessId(), QpcNowTicks());
    std::wstring fullTmpPath = NormalizeFullPath(fullBaseDir + tmpName);
    if (fullTmpPath.empty() || IsReparsePointOrEscape(fullBaseDir, fullTmpPath)) {
        outErr = L"Preset destination rejected (reparse/escape)";
        return false;
    }

    HANDLE h = CreateFileW(fullTmpPath.c_str(), GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES, 0, nullptr,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        outErr = L"Cannot create temporary preset file";
        return false;
    }

    const FileIdentity createdId = CaptureFileIdentity(h);

    DWORD written = 0;
    BOOL ok = WriteFile(h, json.data(), static_cast<DWORD>(json.size()), &written, nullptr) &&
              written == json.size();
    const bool injectWriteFail = (ProfileTestHooks::failWrite.exchange(0) != 0);
    if (ok && !injectWriteFail) {
        ok = FlushFileBuffers(h);
    } else {
        ok = FALSE;
    }
    if (!ok) {
        DisposePresetTempHandle(h, fullTmpPath, createdId, outErr, L"Failed writing temporary preset file");
        return false;
    }

    DWORD rnErr = 0;
    if (!RenamePresetHandle(h, fullFinalPath, replaceIfExists, rnErr)) {
        const bool collided = !replaceIfExists && (rnErr == ERROR_ALREADY_EXISTS || rnErr == ERROR_FILE_EXISTS);
        DisposePresetTempHandle(h, fullTmpPath, createdId, outErr,
                                collided ? kNameTaken
                                         : L"Failed replacing preset file atomically");
        return false;
    }

    const FileIdentity finalId = createdId.valid ? createdId : CaptureFileIdentity(h);
    CloseHandle(h);
    h = INVALID_HANDLE_VALUE;
    if (outIdentity) *outIdentity = finalId;
    return true;
}

} // namespace wgc_itm
