#pragma once

#include "common.h"

namespace wgc_itm {

// Synthetic cross-process smoke test confined to a safe <= 192x96 Display-2 corner.
int RunSmokeTest(uint32_t durationMs);

// Child helper process launched under JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE.
int RunSmokeHelper();

// Parsed arguments for supervised --smoke-helper launches.
struct SmokeHelperArgs {
    RECT reserved{};
    uint32_t parentPid = 0;
    uint64_t token = 0;
    std::wstring tokenHex;
    std::wstring mode;
};
bool ParseSmokeHelperArgs(int argc, const wchar_t* const* argv, SmokeHelperArgs& out);

// Test windows: the whole decorated window stays within this footprint. Client sizes leave
// room for the title bar, which is 56 px tall at the test display's scaling.
constexpr int kHelperMaxOuterW = 192;
constexpr int kHelperMaxOuterH = 96;
constexpr uint32_t kHelperClientW = 96;
constexpr uint32_t kHelperClientH = 32;
constexpr uint32_t kHelperResizedW = 112;
constexpr uint32_t kHelperResizedH = 40;

// Spawns the helper suspended, confines it to a kill-on-close job, then resumes it. Every
// step is checked; on any failure the suspended child is terminated and Window() is null.
class SmokeHelperProcess {
public:
    SmokeHelperProcess(const RECT& corner, const wchar_t* mode);
    ~SmokeHelperProcess();
    SmokeHelperProcess(const SmokeHelperProcess&) = delete;
    SmokeHelperProcess& operator=(const SmokeHelperProcess&) = delete;
    HWND Window() const { return hwnd_; }
    const std::string& Error() const { return error_; }

private:
    HANDLE job_ = nullptr;
    HANDLE process_ = nullptr;
    HANDLE supervisionEvent_ = nullptr;
    HWND hwnd_ = nullptr;
    std::string error_;
};

// If another process's window comes up over the helper (someone working on that display),
// puts the helper back on top of the normal band without activating anything. The test's own
// occluders are left alone.
void KeepHelperUnobstructed(HWND helper, HWND overlay);

struct FootprintMetrics {
    long outerW = 0;
    long outerH = 0;
    long clientW = 0;
    long clientH = 0;
    bool inCorner = false;
};

// True when the window's full outer rectangle is within the footprint and inside the corner.
bool HelperFootprintOk(HWND helper, const RECT& corner, std::string& outDetail, FootprintMetrics* outMetrics = nullptr);

} // namespace wgc_itm
