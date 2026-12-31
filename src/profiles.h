#pragma once

#include "common.h"

namespace wgc_itm {

struct ProfileTestHooks {
    static std::atomic<int> failWrite;
    static std::atomic<int> failHandleDispose;
    static std::atomic<void (*)(const std::wstring&)> onCleanupBeforeFallback;
};

class ProfileStore {
public:
    static std::wstring DefaultPresetsDir();
    static bool IsValidPresetName(const std::wstring& name);
    static bool ListPresets(const std::wstring& dir, std::vector<std::wstring>& outNames);
    static bool ParseJsonStrict(const std::string& utf8, Settings& outSettings, std::wstring& outErr);
    static std::string SerializeJson(const Settings& s);
    static bool LoadPreset(const std::wstring& dir, const std::wstring& name, Settings& outSettings, std::wstring& outErr);
    static bool SavePresetAtomic(const std::wstring& dir, const std::wstring& name, const Settings& s,
                                 std::wstring& outErr, FileIdentity* outIdentity = nullptr,
                                 bool replaceIfExists = true);
    // Case-insensitive, like the file system. Anything that cannot be ruled out counts as existing.
    static bool PresetExists(const std::wstring& dir, const std::wstring& name, std::wstring* outActualName = nullptr);
};

} // namespace wgc_itm
