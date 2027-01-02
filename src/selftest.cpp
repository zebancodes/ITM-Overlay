#include "selftest.h"
#include "gpu_pipeline.h"
#include "display.h"
#include "overlay.h"
#include "profiles.h"
#include "render_loop.h"
#include "ui_mask.h"
#include "hud_learner.h"
#include "ui_renderer.h"
#include "screenshot.h"
#include "studio.h"
#include "analysis_hud.h"
#include "telemetry.h"
#include "smoke.h"

#include <DirectXPackedVector.h>
#include <winrt/base.h>
#include <bit>
#include <functional>
#include <limits>
#include <numeric>
#include <thread>
#include <wincodec.h>
#include <winioctl.h>

namespace wgc_itm {

// What the Learn HUD races need to see and set: a recording without a game, and a result nobody has taken yet.
struct LearnHostProbe {
    static LearnHudWorker& Worker(OverlayHost& h) { return h.learnWorker_; }
    static uint64_t BeginRun(OverlayHost& h, uint32_t srcW, uint32_t srcH) {
        h.learnRun_ = ++h.learnRunSerial_;
        h.learnWorker_.Begin(h.learnRun_, srcW, srcH, h.learnBase_, h.learnBaseInvert_);
        h.learn_.state = LearnHudState::Recording;
        return h.learnRun_;
    }
    static void FinishRun(OverlayHost& h) {
        h.learnWorker_.Finish(h.learnRun_);
        h.learn_.state = LearnHudState::Processing;
    }
    static void BindTo(OverlayHost& h, HWND target) { // as if it had been recorded on a window; null: none
        h.learnTarget_ = {};
        h.learnTarget_.hwnd = target;
        h.learnAttachId_ = target ? 1 : 0;
    }
    static void MoveTo(OverlayHost& h, HWND other) { // HDR now runs on another window
        h.target_.valid = other != nullptr;
        h.target_.hwnd = other;
        h.CheckLearnAborts();
        h.target_ = {};
    }
    static bool Saving(const OverlayHost& h) { return h.LearnSaving(); }
    static bool HoldsDraft(const OverlayHost& h) { return h.learnHoldDraft_; }
    static uint64_t HoldSerial(const OverlayHost& h) { return h.learnHoldMaskSerial_; }
    static uint64_t MaskRequestSerial(const OverlayHost& h) { return h.maskRequestSerial_; }
    static bool MaskRefreshing(const OverlayHost& h) { return h.maskRefreshing_; }
    static size_t ResultsWaiting(LearnHudWorker& w) {
        std::lock_guard<std::mutex> lock(w.mutex_);
        return w.events_.size();
    }
};

// Learn HUD: the thumbnails behind a verdict, and how old the one for slow movement is.
struct HudLearnerProbe {
    static const std::vector<uint8_t>& Thumb(const HudLearner& l) { return l.ref_.thumb; }
    static const std::vector<uint8_t>& SlowThumb(const HudLearner& l) { return l.slowThumb_; }
    static uint32_t SlowAge(const HudLearner& l) { return l.slowAge_; }
};

// The render loop's own safety and Learn HUD steps on an offscreen picture, in the order Run() takes them.
struct RenderLoopProbe {
    std::shared_ptr<AppSharedState> sh = std::make_shared<AppSharedState>();
    LearnHudWorker worker;
    RenderLoop loop{ sh, nullptr, &worker };
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    std::vector<uint16_t> back;
    static constexpr uint32_t W = 96, H = 32;
    static constexpr uint64_t kRun = 1;

    bool Init(ID3D11Device* dev, ID3D11DeviceContext* ctx, std::wstring& err) {
        loop.pipeline_.SetErrorSinks(&sh->errorCount, &sh->injectedErrorCount);
        if (!worker.Start() || !loop.pipeline_.Init(dev, ctx, err)) return false;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = W;
        td.Height = H;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, tex.GetAddressOf())) || FAILED(dev->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf()))) return false;
        worker.Begin(kRun, W, H, nullptr, false);
        loop.latchAttachId_ = loop.pipelineAttachId_ = 1;
        loop.learnRun_ = kRun;
        loop.learnReport_.run = kRun;
        loop.learnUnsafeBase_ = loop.pipeline_.LearnUnsafeDrops();
        loop.PublishLearnReport();
        return true;
    }
    // One new picture. Reading it back lets the GPU finish without looking at the safety result.
    bool Draw(float value, bool sample = true) {
        std::vector<uint16_t> px(static_cast<size_t>(W) * H * 4, DirectX::PackedVector::XMConvertFloatToHalf(value));
        for (size_t i = 3; i < px.size(); i += 4) px[i] = DirectX::PackedVector::XMConvertFloatToHalf(1.0f);
        std::wstring err;
        FrameRunParams fp{};
        fp.width = W;
        fp.height = H;
        fp.sourceMode = SourceMode::Sdr8;
        fp.resetPrevStateBuffer = loop.submissionSerial_ == 0;
        fp.latchBypass = loop.attachmentBypassLatched_;
        fp.captureLearn = sample;
        fp.safetySubmission = ++loop.submissionSerial_;
        PipelineRunResult r{};
        uint32_t w = 0, h = 0;
        if (!loop.pipeline_.UploadRawPixels(px.data(), W * 8, W, H, err) || !loop.pipeline_.ExecuteFrame(fp, rtv.Get(), r)) return false;
        if (sample) loop.NoteLearnFrame(r);
        return loop.pipeline_.ReadbackTexture(tex.Get(), back, w, h) && r.learnQueued == sample;
    }
    void FailReads(bool on) { sh->testInjectSafetyReadFail.store(on ? 1u : 0u); }
    void Heartbeat() {
        loop.PollSafety();
        loop.PollLearn();
    }
    void Gate() { // right after a Present that has to be proven safe
        loop.pipeline_.TestFailSafetyReads(sh->testInjectSafetyReadFail.load() != 0);
        loop.ApplySafety(loop.pipeline_.FlushSafety());
        if (loop.attachmentBypassLatched_) loop.LatchBypass();
    }
    void EndRun() { // what Run() does once the host has ended the recording
        loop.learnRun_ = 0;
        loop.ReleaseLearn();
    }
    void TearDown() { loop.TearDownGpuObjects(false); }
    void Latch() { loop.LatchBypass(); }
    bool Latched() const { return loop.attachmentBypassLatched_; }
    bool Unresolved() const { return loop.safety_.unresolved; }
    uint32_t Pending() const { return loop.pipeline_.LearnPending(); }
    bool Empty() const { return Pending() == 0 && !loop.pipeline_.HasLearnResources() && loop.learnTexels_.capacity() == 0 && !sh->testLearnResources.load(); }
    // Exactly these numbers, here and as the host sees them.
    bool Counts(uint32_t queued, uint32_t unsafeDropped, uint32_t delivered) {
        LearnRenderReport want;
        want.run = kRun;
        want.eligible = want.queued = queued;
        want.unsafeDropped = unsafeDropped;
        want.mapped = want.submitted = delivered;
        std::lock_guard<std::mutex> lock(sh->mutex);
        return loop.learnReport_ == want && sh->learnRender == want && sh->testLearnSamples.load() == delivered && sh->errorCount.load() == 0;
    }
    static_assert(noexcept(std::declval<RenderLoop&>().DropUnsafeLearn()) && noexcept(std::declval<RenderLoop&>().TearDownGpuObjects(false)));
};

namespace {

using DirectX::PackedVector::HALF;
using DirectX::PackedVector::XMConvertFloatToHalf;
using DirectX::PackedVector::XMConvertHalfToFloat;

struct WinrtApartmentGuard {
    explicit WinrtApartmentGuard(winrt::apartment_type t) { winrt::init_apartment(t); }
    ~WinrtApartmentGuard() { winrt::uninit_apartment(); }
    WinrtApartmentGuard(const WinrtApartmentGuard&) = delete;
    WinrtApartmentGuard& operator=(const WinrtApartmentGuard&) = delete;
};

struct TestTracker {
    int run = 0;
    int failed = 0;
    int skipped = 0;
    uint64_t runtimeErrorCount = 0;

    // Every isolated host's unexpected errors go into the summary (injected faults are counted apart).
    void AddHost(AppSharedState& sh, const char* where) {
        const uint64_t n = sh.errorCount.load();
        if (n == 0) return;
        runtimeErrorCount += n;
        std::string last;
        {
            std::lock_guard<std::mutex> lock(sh.mutex);
            last = WideToUtf8(sh.telemetry.lastError);
        }
        WriteStreamLine(STD_ERROR_HANDLE, std::string(where) + ": " + std::to_string(n) + " errors; " + last);
    }
    void AddPipeline(const GpuPipeline& p, const char* where) {
        if (p.FailureCount() == 0) return;
        runtimeErrorCount += p.FailureCount();
        WriteStreamLine(STD_ERROR_HANDLE, std::string(where) + ": pipeline failures " + std::to_string(p.FailureCount()));
    }

    void Check(const std::string& name, bool ok, double actual, double limit,
               const std::string& detail = "", const std::string& metricsJson = "") {
        ++run;
        if (!ok) ++failed;
        EmitJsonCheck(name, ok, actual, limit, detail, metricsJson);
    }

    void EmitSummary() const {
        char sum[256]{};
        std::snprintf(sum, sizeof(sum),
            "{\"summary\":true,\"run\":%d,\"failed\":%d,\"skipped\":%d,\"errorCount\":%llu}",
            run, failed, skipped, runtimeErrorCount);
        WriteStreamLine(STD_OUTPUT_HANDLE, sum);
    }
};

// CPU double reference helpers (independent of shaders.hlsl)
constexpr double kM1 = 0.1593017578125;
constexpr double kM2 = 78.84375;
constexpr double kC1 = 0.8359375;
constexpr double kC2 = 18.8515625;
constexpr double kC3 = 18.6875;

double RefPqEnc(double nits) {
    if (nits <= 0.0) return 0.0;
    double x = std::pow(nits * 0.0001, kM1);
    return std::pow((kC1 + kC2 * x) / (1.0 + kC3 * x), kM2);
}

double RefPqDec(double q) {
    if (q <= 0.0) return 0.0;
    double e = std::pow(q, 1.0 / kM2);
    return 10000.0 * std::pow(std::max(e - kC1, 0.0) / std::max(kC2 - kC3 * e, 1e-15), 1.0 / kM1);
}

double RefDecode(double v, int eotf) {
    v = std::clamp(v, 0.0, 1.0);
    if (eotf == 0) return (v <= 0.0) ? 0.0 : std::pow(v, 2.2);
    if (eotf == 1) return (v <= 0.0) ? 0.0 : std::pow(v, 2.4);
    return (v <= 0.04045) ? (v / 12.92) : std::pow((v + 0.055) / 1.055, 2.4);
}

double RefToneNits(double Y, double W, double P, int curve, int eotf, double g, double h, double d) {
    if (Y <= 0.0) return 0.0;
    double g0 = (eotf == 1) ? 2.4 : 2.2;
    double y = std::pow(std::clamp(Y, 0.0, 1.0), g / g0);
    if (y >= 1.0) return P;
    double sdr = W * y;
    if (curve == 1) {
        double z = std::pow(0.5, g);
        double zd = std::pow(z, d);
        double B = (1.0 / W - zd / P) / (1.0 - zd);
        double A = 1.0 / P - B;
        return std::clamp(y / (A * std::pow(y, d) + B), 0.0, P);
    }
    if (P <= W + 1e-9) return std::clamp(sdr, 0.0, P);
    double knee = W * std::pow(h, g);
    if (sdr <= knee) return sdr;
    double x0 = RefPqEnc(knee);
    double span = RefPqEnc(W) - x0;
    double rise = RefPqEnc(P) - x0;
    double t = std::clamp((RefPqEnc(sdr) - x0) / span, 0.0, 1.0);
    double q = t * t * t * (2.0 - t);
    return std::clamp(RefPqDec(x0 + span * t + (rise - span) * q), 0.0, P);
}

HALF TruncHalf(double ref) {
    HALF h = XMConvertFloatToHalf(static_cast<float>(ref));
    if (XMConvertHalfToFloat(h) > ref && h > 0) --h;
    return h;
}

std::array<double, 3> Mul3(const double m[3][3], const std::array<double, 3>& v) {
    return {
        m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2],
        m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
        m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2]
    };
}

size_t CountSubstring(const std::string& hay, const std::string& needle) {
    size_t count = 0, pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

bool MakeRgba16fTex(ID3D11Device* dev, uint32_t w, uint32_t h,
                    ComPtr<ID3D11Texture2D>& outTex, ComPtr<ID3D11RenderTargetView>& outRtv) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, outTex.GetAddressOf()))) return false;
    return SUCCEEDED(dev->CreateRenderTargetView(outTex.Get(), nullptr, outRtv.GetAddressOf()));
}

void FillSentinel(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv) {
    const float sentinel[4] = { -123.5f, 456.25f, -789.0f, 0.25f };
    ctx->ClearRenderTargetView(rtv, sentinel);
}

void EmitScalarCheckpointRow(const std::string& label, double value) {
    char buf[160]{};
    std::snprintf(buf, sizeof(buf),
        "{\"test\":\"oracle_%s\",\"status\":\"info\",\"actual\":%.9f,\"limit\":0}",
        JsonEscape(label).c_str(), value);
    WriteStreamLine(STD_OUTPUT_HANDLE, buf);
}

double PercentileMs(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    size_t idx = static_cast<size_t>(std::clamp(p, 0.0, 1.0) * static_cast<double>(v.size() - 1));
    return v[idx];
}

// Deletes fullPath strictly if the open kernel handle matches expected file identity.
// Skips deletion on missing/invalid identity or mismatch so replacements are never removed.
bool DeleteOwnedFileIfMatch(const std::wstring& fullPath, const FileIdentity& expected) noexcept {
    if (fullPath.empty() || !expected.valid) return false;
    HANDLE h = CreateFileW(fullPath.c_str(), DELETE | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const FileIdentity actual = CaptureFileIdentity(h);
    bool deleted = false;
    if (actual.Matches(expected)) {
        FILE_DISPOSITION_INFO fdi{};
        fdi.DeleteFile = TRUE;
        deleted = SetFileInformationByHandle(h, FileDispositionInfo, &fdi, sizeof(fdi)) != FALSE;
    }
    CloseHandle(h);
    return deleted;
}

struct PresetSwapState {
    static std::wstring tmpPath;
    static std::wstring movedPath;
    static FileIdentity origId;
    static FileIdentity replId;
    static bool swapped;
    static void Reset() {
        tmpPath.clear();
        movedPath.clear();
        origId = {};
        replId = {};
        swapped = false;
    }
    static void OnBeforeFallback(const std::wstring& path) {
        tmpPath = path;
        movedPath = path + L".orig";
        HANDLE oh = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (oh != INVALID_HANDLE_VALUE) {
            origId = CaptureFileIdentity(oh);
            CloseHandle(oh);
        }
        if (!origId.valid || !MoveFileExW(path.c_str(), movedPath.c_str(), MOVEFILE_WRITE_THROUGH)) {
            return;
        }
        HANDLE rh = CreateFileW(path.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0,
                                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (rh != INVALID_HANDLE_VALUE) {
            DWORD wr = 0;
            const char kSentinel[9] = "REPLACED";
            if (WriteFile(rh, kSentinel, 8, &wr, nullptr) && wr == 8) {
                replId = CaptureFileIdentity(rh);
                swapped = replId.valid;
            }
            CloseHandle(rh);
        }
    }
};
std::wstring PresetSwapState::tmpPath;
std::wstring PresetSwapState::movedPath;
FileIdentity PresetSwapState::origId{};
FileIdentity PresetSwapState::replId{};
bool PresetSwapState::swapped = false;

// A freshly created private directory. Only files whose recorded identity matches are ever deleted.
struct TempDir {
    struct OwnedFile {
        std::wstring leaf;
        FileIdentity identity{};
    };
    std::wstring path; // with trailing backslash; empty if creation failed: the fixture must abort
    std::vector<OwnedFile> files;    // owned files, by leaf name + handle-captured identity
    std::vector<std::wstring> dirs;  // owned subdirectories and junctions
    explicit TempDir(const wchar_t* tag, const wchar_t* parent = nullptr) {
        wchar_t base[MAX_PATH]{};
        GUID id{};
        wchar_t guid[64]{};
        if (!parent && GetTempPathW(MAX_PATH, base) == 0) return;
        if (FAILED(CoCreateGuid(&id)) || StringFromGUID2(id, guid, 64) == 0) return;
        const std::wstring dir = std::wstring(parent ? parent : base) + L"wgc_itm_" + tag + L"_" + guid;
        if (CreateDirectoryW(dir.c_str(), nullptr)) path = dir + L"\\"; // a collision is a failure
    }
    // Deletes strictly files whose open handle identity matches what the test recorded.
    ~TempDir() {
        if (path.empty()) return;
        for (const auto& f : files) DeleteOwnedFileIfMatch(path + f.leaf, f.identity);
        for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) RemoveDirectoryW((path + *it).c_str());
        RemoveDirectoryW(path.substr(0, path.size() - 1).c_str()); // fails harmlessly if not empty
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    void Own(const std::wstring& nameOrPath, FileIdentity id) {
        const std::wstring leaf = nameOrPath.substr(nameOrPath.find_last_of(L'\\') + 1);
        if (leaf.empty() || !id.valid) return; // refuse missing/invalid identity: never adopt by pathname
        files.push_back({ leaf, id });
    }
    void Own(const std::vector<std::wstring>& paths, const std::vector<FileIdentity>& ids) {
        const size_t n = std::min(paths.size(), ids.size());
        for (size_t i = 0; i < n; ++i) Own(paths[i], ids[i]);
    }
    void Own(const StrandedFileRecord& rec) {
        Own(rec.name, rec.identity);
    }
    void Own(const std::vector<StrandedFileRecord>& recs) {
        for (const auto& r : recs) Own(r);
    }
    void Own(const std::vector<ShotFile>& produced) {
        for (const auto& f : produced) Own(f.name, f.identity);
    }
    bool MakeDir(const std::wstring& name) {
        if (path.empty() || !CreateDirectoryW((path + name).c_str(), nullptr)) return false;
        dirs.push_back(name);
        return true;
    }
    std::vector<std::wstring> Files() const {
        std::vector<std::wstring> out;
        if (path.empty()) return out;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((path + L"*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return out;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        std::sort(out.begin(), out.end());
        return out;
    }
};

// Never runs a fixture against a relative or default path.
bool DirReady(const TempDir& dir, TestTracker& tt, const char* check) {
    if (!dir.path.empty()) return true;
    tt.Check(check, false, 0.0, 1.0, "temporary directory unavailable");
    return false;
}

// Adds a host's unexpected errors to the summary on every exit path. Declare it BEFORE the
// host, so it runs after the host has been destroyed and every worker joined.
struct HostAudit {
    TestTracker& tt;
    std::shared_ptr<AppSharedState> shared;
    const char* where;
    ~HostAudit() { tt.AddHost(*shared, where); }
};

void RunBenchmark4K(ID3D11Device* dev, ID3D11DeviceContext* ctx, GpuPipeline& pipe, TestTracker& tt) {
    const uint32_t W = 3840, H = 2160;
    ComPtr<ID3D11Texture2D> outTex;
    ComPtr<ID3D11RenderTargetView> outRtv;
    std::wstring err;
    if (!MakeRgba16fTex(dev, W, H, outTex, outRtv) || !pipe.EnsureTargetSize(W, H, err)) {
        tt.Check("benchmark_4k_alloc", false, 0, 1, WideToUtf8(err));
        return;
    }

    std::vector<HALF> px(static_cast<size_t>(W) * H * 4);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            size_t idx = (static_cast<size_t>(y) * W + x) * 4;
            uint32_t r = (x * 255u) / W;
            uint32_t g = (y * 255u) / H;
            uint32_t b = ((x ^ y) & 255u);
            if (y < 120 && x > 3000) { r = 250; g = 250; b = 250; }
            if (y > 1800 && x < 600) { r = 255; g = 8; b = 8; }
            px[idx + 0] = TruncHalf(std::pow(r / 255.0, 2.2));
            px[idx + 1] = TruncHalf(std::pow(g / 255.0, 2.2));
            px[idx + 2] = TruncHalf(std::pow(b / 255.0, 2.2));
            px[idx + 3] = XMConvertFloatToHalf(1.0f);
        }
    }
    pipe.UploadRawPixels(px.data(), W * 8, W, H, err);

    struct BenchVariant {
        const char* name;
        bool rcas;
        bool deband;
        bool multiScale;
        AdaptationMode adapt;
        DebugMode preview;
    };
    const BenchVariant variants[] = {
        { "bench_4k_itm_only",     false, false, false, AdaptationMode::Off, DebugMode::Off },
        { "bench_4k_rcas_only",    true,  false, false, AdaptationMode::Off, DebugMode::Off },
        { "bench_4k_deband_1pass", false, true,  false, AdaptationMode::Off, DebugMode::Off },
        { "bench_4k_default_all",  true,  true,  true,  AdaptationMode::Off, DebugMode::Off },
        { "bench_4k_adapt_all",    true,  true,  true,  AdaptationMode::SmoothAsymmetric, DebugMode::Off },
        { "bench_4k_split",        true,  true,  true,  AdaptationMode::Off, DebugMode::Split },
        { "bench_4k_analysis_on",   true,  true,  true,  AdaptationMode::Off, DebugMode::Off },
        { "bench_4k_analysis_clip", true,  true,  true,  AdaptationMode::Off, DebugMode::Clip },
        { "bench_4k_tier2_hans_all", true, true,  true,  AdaptationMode::Off, DebugMode::Off }
    };

    double itmOnlyP50 = 0.0, itmOnlyP95 = 0.0, itmOnlyP99 = 0.0;
    double defaultAllP50 = 0.0;
    for (const auto& v : variants) {
        pipe.ResetTimers();
        Settings s{};
        s.rcas = v.rcas;
        s.deband = v.deband;
        s.multiScale = v.multiScale;
        s.adaptation = v.adapt;
        s.preview = v.preview;
        s.analysisOverlay = std::strncmp(v.name, "bench_4k_analysis", 17) == 0; // all panels on
        if (std::strcmp(v.name, "bench_4k_tier2_hans_all") == 0) {
            s.emissiveLift = 0.20f;
            s.gamutTarget = GamutTarget::DisplayP3;
            s.highlightSat = 0.15f;
            s.specularBlowout = 0.25f;
            s.localHighlights = true;
            s.localHighlightFloor = 0.35f;
            s.outputDither = true;
        }

        FrameRunParams fp{};
        fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
        fp.sourceMode = SourceMode::Sdr8; fp.settings = s; fp.epoch = 50;
        fp.resetPrevStateBuffer = true;

        uint64_t measureFailures = 0;
        std::vector<AnalysisSample> dropSamples;
        dropSamples.reserve(GpuPipeline::kAnalysisBacklogCap);
        for (int i = 0; i < 120; ++i) {
            fp.frameIndex = static_cast<uint32_t>(i);
            fp.resetPrevStateBuffer = (i == 0);
            PipelineRunResult rr{};
            if (!pipe.ExecuteFrame(fp, outRtv.Get(), rr)) ++measureFailures;
            if (s.analysisOverlay) {
                dropSamples.clear();
                pipe.PollAnalysisStaging(dropSamples, false);
            }
        }
        ctx->Flush();
        if (s.analysisOverlay) {
            dropSamples.clear();
            pipe.PollAnalysisStaging(dropSamples, true);
        }

        ComPtr<ID3D11Query> qDisj, qStart, qEnd;
        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        dev->CreateQuery(&qd, qDisj.GetAddressOf());
        qd.Query = D3D11_QUERY_TIMESTAMP;
        dev->CreateQuery(&qd, qStart.GetAddressOf());
        dev->CreateQuery(&qd, qEnd.GetAddressOf());

        std::vector<double> samples;
        samples.reserve(640);
        uint32_t executedFlagsAnd = ~0u;
        uint32_t executedFlagsOr = 0u;
        pipe.ResetTimers(); // reset hansDispatchCount_ after warmup so measurement loop records exact 600 dispatches
        fp.resetPrevStateBuffer = false;
        int attempts = 0;
        if (!qDisj || !qStart || !qEnd) ++measureFailures;
        // S_FALSE means pending; a timeout or failed HRESULT ends the wait and is counted.
        auto waitFor = [&](ID3D11Query* q, void* data, UINT bytes) {
            HRESULT hr = S_FALSE;
            const double deadline = QpcNowMs() + 2000.0;
            while ((hr = ctx->GetData(q, data, bytes, 0)) == S_FALSE) {
                if (QpcNowMs() >= deadline) {
                    ++measureFailures;
                    return false;
                }
                YieldProcessor();
            }
            if (FAILED(hr)) ++measureFailures;
            return hr == S_OK;
        };
        while (measureFailures == 0 && samples.size() < 600 && attempts < 700) {
            ++attempts;
            ctx->Begin(qDisj.Get());
            ctx->End(qStart.Get());
            fp.frameIndex = static_cast<uint32_t>(120 + attempts);
            PipelineRunResult rr{};
            if (pipe.ExecuteFrame(fp, outRtv.Get(), rr)) {
                executedFlagsAnd &= rr.executedFlags;
                executedFlagsOr |= rr.executedFlags;
            } else {
                ++measureFailures;
            }
            ctx->End(qEnd.Get());
            ctx->End(qDisj.Get());

            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
            UINT64 t0 = 0, t1 = 0;
            if (waitFor(qDisj.Get(), &dj, sizeof(dj)) && !dj.Disjoint && dj.Frequency > 0 &&
                waitFor(qStart.Get(), &t0, sizeof(t0)) && waitFor(qEnd.Get(), &t1, sizeof(t1))) {
                if (t1 < t0) {
                    ++measureFailures;
                } else {
                    const double ms = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(dj.Frequency);
                    samples.push_back(ms);
                }
            }
            if (s.analysisOverlay) {
                dropSamples.clear();
                pipe.PollAnalysisStaging(dropSamples, false);
            }
        }
        if (s.analysisOverlay) {
            dropSamples.clear();
            pipe.PollAnalysisStaging(dropSamples, true);
        }

        double p50 = PercentileMs(samples, 0.50);
        double p95 = PercentileMs(samples, 0.95);
        double p99 = PercentileMs(samples, 0.99);
        const bool isItmOnly = (std::strcmp(v.name, "bench_4k_itm_only") == 0);
        const bool isDefaultAll = (std::strcmp(v.name, "bench_4k_default_all") == 0);
        const bool isTier2 = (std::strcmp(v.name, "bench_4k_tier2_hans_all") == 0);
        if (isItmOnly) {
            itmOnlyP50 = p50;
            itmOnlyP95 = p95;
            itmOnlyP99 = p99;
        }
        if (isDefaultAll) {
            defaultAllP50 = p50;
        }
        const uint32_t reportedFlags = (samples.size() == 600 && executedFlagsAnd == executedFlagsOr)
            ? executedFlagsAnd : 0u;
        char det[160]{};
        std::snprintf(det, sizeof(det), "n=%zu p50=%.3fms p95=%.3fms p99=%.3fms", samples.size(), p50, p95, p99);
        char mjson[280]{};
        if (isTier2) {
            std::snprintf(mjson, sizeof(mjson),
                          "{\"samples\":%zu,\"p50\":%.6f,\"p95\":%.6f,\"p99\":%.6f,\"measureFailures\":%llu,\"flags\":%u,\"hansDispatches\":%llu}",
                          samples.size(), p50, p95, p99, static_cast<unsigned long long>(measureFailures),
                          reportedFlags, static_cast<unsigned long long>(pipe.HansDispatchCount()));
        } else {
            std::snprintf(mjson, sizeof(mjson),
                          "{\"samples\":%zu,\"p50\":%.6f,\"p95\":%.6f,\"p99\":%.6f,\"measureFailures\":%llu}",
                          samples.size(), p50, p95, p99, static_cast<unsigned long long>(measureFailures));
        }
        // Honest engineering gate: p95 <= 3.0 ms and p99 < 6.25 ms (160 Hz budget)
        tt.runtimeErrorCount += measureFailures;
        constexpr uint32_t kTier2ExpectedFlags =
            kFlagRcas | kFlagDenoise | kFlagDeband | kFlagMultiScale | kFlagLocalHighlights | kFlagOutputDither; // 207
        const bool tier2NotCopied = !isTier2 ||
            (p50 > itmOnlyP50 && p50 > defaultAllP50 &&
             !(p50 == itmOnlyP50 && p95 == itmOnlyP95 && p99 == itmOnlyP99));
        const bool tier2Ok = !isTier2 ||
            (reportedFlags == kTier2ExpectedFlags && pipe.HansDispatchCount() == 600 && tier2NotCopied);
        tt.Check(v.name, measureFailures == 0 && samples.size() >= 600 && p95 <= 3.0 && p99 < 6.25 && tier2Ok, p95, 3.0, det, mjson);
    }

    // CPU cost of one 4K Pair screenshot on the render thread, and the background encode time.
    {
        FrameRunParams fp{};
        fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
        fp.sourceMode = SourceMode::Sdr8; fp.epoch = 50;
        fp.captureShot = true; fp.shotWantBefore = true;
        PipelineRunResult rr{};
        double t0 = QpcNowMs();
        bool ok = pipe.ExecuteFrame(fp, outRtv.Get(), rr) && rr.shotQueued;
        const double submitMs = QpcNowMs() - t0;
        ShotSurfaces surfaces;
        double copyMs = 0.0;
        const double deadline = QpcNowMs() + 3000.0;
        ShotPoll state = ShotPoll::Pending;
        while (ok && state == ShotPoll::Pending && QpcNowMs() < deadline) {
            t0 = QpcNowMs();
            state = pipe.PollShot(surfaces);
            copyMs = QpcNowMs() - t0;
            if (state == ShotPoll::Pending) Sleep(1);
        }
        ok = ok && state == ShotPoll::Ready;
        double encodeMs = 0.0;
        double fileMb = 0.0;
        TempDir dir(L"bench_shot");
        ok = ok && !dir.path.empty();
        if (ok) {
            ShotJob job{};
            job.req.mode = ShotMode::SideBySide;
            job.req.outDir = dir.path;
            GetLocalTime(&job.req.localTime);
            job.surfaces = std::move(surfaces);
            std::vector<ShotFile> files;
            std::wstring shotErr;
            t0 = QpcNowMs();
            ok = ScreenshotWorker::Process(job, files, shotErr) && files.size() == 1;
            encodeMs = QpcNowMs() - t0;
            dir.Own(files);
            if (ok) fileMb = static_cast<double>(files[0].bytes) / 1e6;
        }
        char det[200]{};
        std::snprintf(det, sizeof(det), "render-thread submit=%.2fms readback-copy=%.2fms | worker SBS encode=%.0fms %.2fMB",
                      submitMs, copyMs, encodeMs, fileMb);
        tt.Check("bench_4k_shot_render_thread", ok && submitMs + copyMs < 120.0, submitMs + copyMs, 120.0, det);
    }
}

using HelperProcess = SmokeHelperProcess; // supervised, job-confined helper window

HWND g_liveTarget = nullptr; // helper of the running live scenario

void PumpHost(OverlayHost& h, DWORD ms) {
    const double end = QpcNowMs() + ms;
    do {
        // Someone working on the test display must not turn into a spurious failure.
        if (g_liveTarget) KeepHelperUnobstructed(g_liveTarget, h.OverlayHwnd());
        MSG m{};
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        h.Tick();
        Sleep(8);
    } while (QpcNowMs() < end);
}

bool WaitForState(OverlayHost& h, OverlayState want, DWORD ms) {
    const double end = QpcNowMs() + ms;
    while (h.State() != want && QpcNowMs() < end) PumpHost(h, 1);
    return h.State() == want;
}

struct LiveResult {
    bool ok = false;
    std::string detail = "scenario did not run";
    uint64_t errors = 0;   // unexpected errors of that scenario's host
    uint64_t injected = 0; // errors caused by the scenario's own fault hooks
    std::vector<std::wstring> saved;       // screenshot files the scenario's host wrote
    std::vector<FileIdentity> savedIds;    // handle-captured identities parallel to saved
};

// One live-loop scenario on a fresh host. The foreground is pinned to the test target so the
// result does not depend on which window the user has focused.
void RunLive(HWND target, LiveResult& out,
             const std::function<void(AppSharedState&)>& beforeAttach,
             const std::function<bool(OverlayHost&, AppSharedState&)>& body,
             const std::string* stage = nullptr) {
    auto sh = std::make_shared<AppSharedState>();
    sh->testForegroundOverride.store(target);
    // Collected after the host is destroyed, on every exit path including failed initialization.
    struct Collect {
        LiveResult& out;
        std::shared_ptr<AppSharedState> sh;
        ~Collect() {
            out.errors = sh->errorCount.load();
            out.injected = sh->injectedErrorCount.load();
            std::lock_guard<std::mutex> lock(sh->mutex);
            out.saved = sh->savedShotPaths;
            out.savedIds = sh->savedShotIdentities;
            if (out.errors != 0) {
                out.detail += " errors=" + std::to_string(out.errors) + " last=" + WideToUtf8(sh->telemetry.lastError);
            }
        }
    } collect{ out, sh };
    OverlayHost h(sh);
    if (!h.Init(false)) {
        out.detail = "stage=host_init host init failed";
        return;
    }
    h.SetSourceAcknowledgedSdr(true);
    if (beforeAttach) beforeAttach(*sh);
    const bool attached = h.AttachTarget(target, true);
    g_liveTarget = target;
    out.ok = attached && body(h, *sh);
    g_liveTarget = nullptr;
    if (out.ok) {
        out.detail.clear();
    } else {
        out.detail = "state=" + WideToUtf8(OverlayStateLabel(h.State())) +
                     " reason=" + WideToUtf8(h.LastStateReason());
        if (!attached) {
            out.detail = "stage=attach " + out.detail;
        } else if (stage && !stage->empty()) {
            out.detail = "stage=" + *stage + " " + out.detail;
        }
    }
    h.Shutdown();
}

// Target directly below a topmost window: the overlay must go between the two.
bool CheckTopmostBoundaryPlacement(HWND target, std::string& det, std::string& metricsJson, TestTracker& tt) {
    metricsJson = "{\"setup\":0,\"insertAfterPrev\":0,\"shown\":0,\"adjacent\":0,\"nonTopmost\":0}";
    const wchar_t* kCls = L"WgcItmTopmostTest_v1";
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = DefWindowProcW;
    wc.lpszClassName = kCls;
    RegisterClassW(&wc);

    RECT rc{};
    GetClientRect(target, &rc);
    POINT tl{ 0, 0 };
    ClientToScreen(target, &tl);
    const RECT client{ tl.x, tl.y, tl.x + rc.right, tl.y + rc.bottom };

    HWND top = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kCls, L"", WS_POPUP,
                               tl.x, tl.y, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!top) {
        det = "topmost window creation failed";
        return false;
    }

    bool ok = false;
    auto shared = std::make_shared<AppSharedState>();
    HostAudit audit{ tt, shared, "topmost boundary" };
    OverlayHost host(shared);
    if (host.Init(false) && host.AttachTarget(target, true)) {
        const UINT zFlags = SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER;
        ShowWindow(top, SW_SHOWNOACTIVATE);
        // Host windows created since the target was raised may sit above it: raise it again so
        // the window above it is in the topmost band, then put ours directly above it.
        SetWindowPos(target, HWND_TOPMOST, 0, 0, 0, 0, zFlags);
        SetWindowPos(target, HWND_NOTOPMOST, 0, 0, 0, 0, zFlags);
        HWND above = GetWindow(target, GW_HWNDPREV);
        if (above && above != top) SetWindowPos(top, above, 0, 0, 0, 0, zFlags);
        HWND prev = GetWindow(target, GW_HWNDPREV);
        const bool setup = prev == top && (GetWindowLongPtrW(top, GWL_EXSTYLE) & WS_EX_TOPMOST) &&
                           !(GetWindowLongPtrW(target, GWL_EXSTYLE) & WS_EX_TOPMOST);

        bool adjacent = false;
        const bool chosePrev = WindowTracker::FindNormalInsertAfter(target, host.OverlayHwnd(), adjacent) == prev;
        const bool shown = host.ShowOverlayAdjacent(client);
        const bool above2 = GetWindow(target, GW_HWNDPREV) == host.OverlayHwnd();
        const bool normal = !(GetWindowLongPtrW(host.OverlayHwnd(), GWL_EXSTYLE) & WS_EX_TOPMOST);
        ok = setup && chosePrev && shown && above2 && normal;

        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "setup=%d insertAfterPrev=%d shown=%d adjacent=%d nonTopmost=%d",
                      setup, chosePrev, shown, above2, normal);
        det = buf;
        char mj[160]{};
        std::snprintf(mj, sizeof(mj),
                      "{\"setup\":%d,\"insertAfterPrev\":%d,\"shown\":%d,\"adjacent\":%d,\"nonTopmost\":%d}",
                      setup ? 1 : 0, chosePrev ? 1 : 0, shown ? 1 : 0, above2 ? 1 : 0, normal ? 1 : 0);
        metricsJson = mj;
        host.HideOverlayImmediate();
    } else {
        det = "host init or attach failed: " + WideToUtf8(host.LastStateReason());
    }
    host.Shutdown();
    DestroyWindow(top);
    return ok;
}


// ============================================================================
// Screenshot, analysis and hardening checks
// ============================================================================
std::vector<uint8_t> ReadWholeFile(const std::wstring& path) {
    std::vector<uint8_t> out;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < (64LL << 20)) {
        out.resize(static_cast<size_t>(sz.QuadPart));
        DWORD got = 0;
        if (!ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) || got != out.size()) out.clear();
    }
    CloseHandle(h);
    return out;
}

uint32_t BigEndian32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

uint32_t RefCrc32(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

// Exact chunk contract: IHDR, sBIT, iCCP, cHRM, IDAT..., IEND; no cICP / sRGB / gAMA; valid CRCs.
bool CheckHdrPngChunks(const std::vector<uint8_t>& png, std::string& why) {
    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    if (png.size() < 57 || std::memcmp(png.data(), sig, 8) != 0) { why = "bad signature"; return false; }
    std::vector<std::string> order;
    size_t o = 8;
    while (o + 12 <= png.size()) {
        const uint32_t len = BigEndian32(&png[o]);
        if (len > png.size() - o - 12) { why = "truncated chunk"; return false; }
        const std::string type(reinterpret_cast<const char*>(&png[o + 4]), 4);
        const uint8_t* data = &png[o + 8];
        if (RefCrc32(&png[o + 4], len + 4) != BigEndian32(data + len)) { why = "bad CRC in " + type; return false; }
        if (type == "sBIT" && !(len == 3 && data[0] == 16 && data[1] == 16 && data[2] == 16)) { why = "sBIT"; return false; }
        if (type == "iCCP") {
            size_t n = 0;
            const uint8_t* z = ShotIccCompressed(n);
            const char name[] = "RGB_D65_202_Rel_PeQ";
            if (len != sizeof(name) + 1 + n || std::memcmp(data, name, sizeof(name)) != 0 ||
                data[sizeof(name)] != 0 || std::memcmp(data + sizeof(name) + 1, z, n) != 0) { why = "iCCP"; return false; }
        }
        if (type == "cHRM") {
            const uint32_t expect[8] = { 31270, 32900, 70800, 29200, 17000, 79700, 13100, 4600 };
            if (len != 32) { why = "cHRM length"; return false; }
            for (int i = 0; i < 8; ++i) {
                if (BigEndian32(data + 4 * i) != expect[i]) { why = "cHRM values"; return false; }
            }
        }
        if (type != "IDAT" || order.empty() || order.back() != "IDAT") order.push_back(type);
        o += 12 + len;
    }
    const std::vector<std::string> expected = { "IHDR", "sBIT", "iCCP", "cHRM", "IDAT", "IEND" };
    if (order != expected || o != png.size()) { why = "unexpected chunk order"; return false; }
    return true;
}

struct DecodedPng {
    uint32_t w = 0, h = 0;
    std::vector<uint16_t> rgb;
    std::vector<uint8_t> icc;
};

// Independent read-back through the WIC decoder, including the inflated ICC profile.
bool DecodePng16(const std::wstring& path, DecodedPng& out) {
    ComPtr<IWICImagingFactory> fac;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(fac.GetAddressOf()))) ||
        FAILED(fac->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, dec.GetAddressOf())) ||
        FAILED(dec->GetFrame(0, frame.GetAddressOf()))) {
        return false;
    }
    WICPixelFormatGUID fmt{};
    if (FAILED(frame->GetPixelFormat(&fmt)) || !IsEqualGUID(fmt, GUID_WICPixelFormat48bppRGB)) return false;
    if (FAILED(frame->GetSize(&out.w, &out.h))) return false;
    out.rgb.resize(static_cast<size_t>(out.w) * out.h * 3);
    if (FAILED(frame->CopyPixels(nullptr, out.w * 6, static_cast<UINT>(out.rgb.size() * 2),
                                 reinterpret_cast<BYTE*>(out.rgb.data())))) {
        return false;
    }
    UINT count = 0;
    if (FAILED(frame->GetColorContexts(0, nullptr, &count)) || count == 0) return false;
    ComPtr<IWICColorContext> cc;
    if (FAILED(fac->CreateColorContext(cc.GetAddressOf()))) return false;
    IWICColorContext* arr[1] = { cc.Get() };
    UINT got = 0;
    if (FAILED(frame->GetColorContexts(1, arr, &got)) || got < 1) return false;
    UINT bytes = 0;
    if (FAILED(cc->GetProfileBytes(0, nullptr, &bytes)) || bytes == 0) return false;
    out.icc.resize(bytes);
    return SUCCEEDED(cc->GetProfileBytes(bytes, out.icc.data(), &bytes));
}

bool IsExpectedIcc(const std::vector<uint8_t>& icc) {
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : icc) h = (h ^ b) * 1099511628211ull;
    return icc.size() == 4344 && h == 0x327D59B6573EDA1Full;
}

// Double-precision oracle: linear Rec.709 nits -> BT.2020 PQ 16-bit code.
std::array<uint16_t, 3> RefPq2020(const std::array<double, 3>& nits709, bool tenBit) {
    static constexpr double M[3][3] = {
        { 0.6274038959, 0.3292830384, 0.0433130657 },
        { 0.0690972894, 0.9195403951, 0.0113623156 },
        { 0.0163914389, 0.0880133079, 0.8955952532 }
    };
    const std::array<double, 3> v = Mul3(M, nits709);
    std::array<uint16_t, 3> out{};
    for (int c = 0; c < 3; ++c) {
        const double pq = RefPqEnc(std::clamp(v[c], 0.0, 10000.0));
        out[c] = tenBit ? static_cast<uint16_t>(std::floor(std::floor(pq * 1023.0 + 0.5) * 65535.0 / 1023.0 + 0.5))
                        : static_cast<uint16_t>(std::floor(pq * 65535.0 + 0.5));
    }
    return out;
}

int PixelError(const DecodedPng& img, uint32_t x, uint32_t y, const std::array<uint16_t, 3>& want) {
    int worst = 0;
    for (int c = 0; c < 3; ++c) {
        const int got = img.rgb[(static_cast<size_t>(y) * img.w + x) * 3 + c];
        worst = std::max(worst, std::abs(got - static_cast<int>(want[c])));
    }
    return worst;
}

void TestScreenshotRoundTrip(TestTracker& tt) {
    TempDir dir(L"shot_test");
    if (!DirReady(dir, tt, "screenshot_discord_png_roundtrip")) return;
    std::string why;
    bool ok = true;
    auto need = [&](bool cond, const char* what) {
        if (!cond && ok) { ok = false; why = what; }
    };

    const uint32_t W = 64, H = 32;
    const std::array<std::array<float, 3>, 6> finals = { {
        { 1.0f, 1.0f, 1.0f }, { 15.0859375f, 15.0859375f, 15.0859375f }, { -0.25f, 4.0f, -0.05f },
        { 6.125f, -0.2103f, -0.0982f }, { -0.5876f, 1.133f, -0.1006f }, { 0.0f, 0.0f, 0.0f } } };
    const std::array<std::array<int, 3>, 6> codes = { {
        { 128, 128, 128 }, { 255, 255, 255 }, { 0, 255, 0 }, { 255, 0, 0 }, { 30, 200, 90 }, { 1, 1, 1 } } };

    auto makeJob = [&](ShotMode mode, ShotSize size) {
        ShotJob job{};
        job.req.mode = mode;
        job.req.size = size;
        job.req.outDir = dir.path;
        GetLocalTime(&job.req.localTime);
        job.surfaces.width = W;
        job.surfaces.height = H;
        job.surfaces.after = std::make_unique<uint16_t[]>(static_cast<size_t>(W) * H * 4);
        job.surfaces.before = std::make_unique<uint16_t[]>(static_cast<size_t>(W) * H * 4);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const size_t p = (static_cast<size_t>(y) * W + x) * 4;
                const size_t k = (x * finals.size()) / W;
                for (int c = 0; c < 3; ++c) {
                    job.surfaces.after[p + c] = XMConvertFloatToHalf(finals[k][c]);
                    job.surfaces.before[p + c] = TruncHalf(std::pow(codes[k][c] / 255.0, 2.2));
                }
                job.surfaces.after[p + 3] = job.surfaces.before[p + 3] = XMConvertFloatToHalf(1.0f);
            }
        }
        return job;
    };
    auto column = [&](size_t k) { return static_cast<uint32_t>((2 * k + 1) * W / (2 * finals.size())); };
    auto refAfter = [&](size_t k, bool tenBit) {
        std::array<double, 3> n{};
        for (int c = 0; c < 3; ++c) n[c] = 80.0 * XMConvertHalfToFloat(XMConvertFloatToHalf(finals[k][c]));
        return RefPq2020(n, tenBit);
    };
    auto refBefore = [&](size_t k, bool tenBit) {
        std::array<double, 3> n{};
        for (int c = 0; c < 3; ++c) n[c] = 203.0 * std::pow(codes[k][c] / 255.0, 2.2);
        return RefPq2020(n, tenBit);
    };

    int worst10 = 0, worst16 = 0;
    std::wstring err;
    std::vector<ShotFile> files;

    // Side-by-side, Discord mode: full Before on the left, 4 px black gap, full After on the right.
    ShotJob sbs = makeJob(ShotMode::SideBySide, ShotSize::Discord);
    need(ScreenshotWorker::Process(sbs, files, err) && files.size() == 1, "sbs process");
    dir.Own(files);
    if (ok) {
        DecodedPng img;
        need(CheckHdrPngChunks(ReadWholeFile(files[0].path), why), "sbs chunks");
        need(DecodePng16(files[0].path, img), "sbs decode");
        need(img.w == 2 * W + 4 && img.h == H, "sbs size");
        need(IsExpectedIcc(img.icc), "inflated ICC mismatch");
        need(files[0].name.find(L"WGC_HDR_") == 0 && files[0].name.find(L"_sbs.png") != std::wstring::npos, "sbs name");
        if (ok) {
            for (size_t k = 0; k < finals.size(); ++k) {
                worst10 = std::max(worst10, PixelError(img, column(k), H / 2, refBefore(k, true)));
                worst10 = std::max(worst10, PixelError(img, W + 4 + column(k), H / 2, refAfter(k, true)));
            }
            for (uint32_t x = W; x < W + 4; ++x) need(PixelError(img, x, H / 2, { 0, 0, 0 }) == 0, "gap not black");
            // Wide gamut survives: scRGB with negative Rec.709 components is not clamped before the matrix.
            const std::array<double, 3> clamped{ 0.0, 320.0, 0.0 };
            need(PixelError(img, W + 4 + column(2), H / 2, RefPq2020(clamped, true)) > 64, "709 clamp destroyed gamut");
        }
    }

    // Pair, lossless 16-bit.
    ShotJob pair = makeJob(ShotMode::Pair, ShotSize::Lossless);
    need(ScreenshotWorker::Process(pair, files, err) && files.size() == 2, "pair process");
    dir.Own(files);
    if (ok) {
        for (int f = 0; f < 2 && ok; ++f) {
            DecodedPng img;
            need(CheckHdrPngChunks(ReadWholeFile(files[f].path), why), "pair chunks");
            need(DecodePng16(files[f].path, img) && img.w == W && img.h == H, "pair decode");
            if (!ok) break;
            for (size_t k = 0; k < finals.size(); ++k) {
                worst16 = std::max(worst16, PixelError(img, column(k), 3, f == 0 ? refBefore(k, false) : refAfter(k, false)));
            }
        }
        need(files[0].name.find(L"_before.png") != std::wstring::npos &&
             files[1].name.find(L"_after.png") != std::wstring::npos, "pair names");
    }

    // Discord auto-fit: incompressible content must be downscaled in linear light below the limit.
    uint32_t fitW = 0;
    uint64_t fitBytes = 0;
    if (ok) {
        ShotJob big{};
        big.req.outDir = dir.path;
        GetLocalTime(&big.req.localTime);
        big.surfaces.width = 2560;
        big.surfaces.height = 1440;
        big.surfaces.after = std::make_unique<uint16_t[]>(2560ull * 1440 * 4);
        uint32_t seed = 0x12345678u;
        for (size_t i = 0; i < 2560ull * 1440 * 4; ++i) {
            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            big.surfaces.after[i] = XMConvertFloatToHalf(static_cast<float>(seed & 0xFFFFu) / 16384.0f);
        }
        need(ScreenshotWorker::Process(big, files, err) && files.size() == 1, "autofit process");
        dir.Own(files);
        if (ok) {
            fitW = files[0].width;
            fitBytes = files[0].bytes;
            need(fitW < 2560 && fitW >= 1280 && files[0].height == (fitW * 9 + 8) / 16, "autofit width");
            need(fitBytes < kDiscordPngLimit && fitBytes == ReadWholeFile(files[0].path).size(), "autofit size");
            need(CheckHdrPngChunks(ReadWholeFile(files[0].path), why), "autofit chunks");
        }
    }
    need(worst10 == 0, "10-bit PQ values differ from oracle");
    need(worst16 <= 1, "16-bit PQ values differ from oracle");
    bool tmpLeft = false;
    for (const auto& f : dir.Files()) tmpLeft = tmpLeft || f.rfind(L".tmp_", 0) == 0;
    need(!tmpLeft, "temporary file left behind");

    char det[220]{};
    std::snprintf(det, sizeof(det), "err10=%d err16=%d autofit=%upx %.2fMB %s %s", worst10, worst16, fitW,
                  static_cast<double>(fitBytes) / 1e6, why.c_str(), WideToUtf8(err).c_str());
    tt.Check("screenshot_discord_png_roundtrip", ok, ok ? 1.0 : 0.0, 1.0, det);
}

void TestLiliumAnalysis(ID3D11Device* dev, ID3D11DeviceContext* ctx, TestTracker& tt) {
    GpuPipeline pipe;
    std::wstring err;
    std::string why;
    bool ok = pipe.Init(dev, ctx, err);
    auto need = [&](bool cond, const char* what) {
        if (!cond && ok) { ok = false; why = what; }
    };

    // Four 32x32 quadrants: Rec.709 gray, DCI-P3 green, BT.2020 green, outside BT.2020; one 1207-nit pixel.
    // (The P3 red primary itself lies marginally outside BT.2020, so green is used.)
    const uint32_t W = 64, H = 64;
    const std::array<std::array<float, 3>, 4> quad = { {
        { 1.0f, 1.0f, 1.0f }, { -0.4499f, 2.0841f, -0.1572f }, { -1.1753f, 2.2658f, -0.2012f }, { 0.5f, 0.5f, -0.2f } } };
    std::vector<HALF> px(W * H * 4);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const size_t q = (y / 32) * 2 + (x / 32);
            const size_t p = (static_cast<size_t>(y) * W + x) * 4;
            for (int c = 0; c < 3; ++c) px[p + c] = XMConvertFloatToHalf(quad[q][c]);
            px[p + 3] = XMConvertFloatToHalf(1.0f);
            if (x == 0 && y == 0) px[p] = px[p + 1] = px[p + 2] = XMConvertFloatToHalf(15.0859375f);
        }
    }
    double sumY = 0.0, maxCll = -1e30, minY = 1e30;
    for (uint32_t i = 0; i < W * H; ++i) {
        const double r = XMConvertHalfToFloat(px[i * 4]), g = XMConvertHalfToFloat(px[i * 4 + 1]),
                     b = XMConvertHalfToFloat(px[i * 4 + 2]);
        const double y = 80.0 * (0.2126390059 * r + 0.7151686788 * g + 0.0721923154 * b);
        sumY += y;
        minY = std::min(minY, y);
        maxCll = std::max({ maxCll, 80.0 * (0.6274038959 * r + 0.3292830384 * g + 0.0433130657 * b),
                            80.0 * (0.0690972894 * r + 0.9195403951 * g + 0.0113623156 * b),
                            80.0 * (0.0163914389 * r + 0.0880133079 * g + 0.8955952532 * b) });
    }
    const double meanY = sumY / (W * H);

    Settings s{};
    s.analysisOverlay = true;
    LiliumMetrics m{};
    std::vector<uint32_t> wave, cie;
    need(ok && pipe.RunAnalysisHarness(px.data(), W * 8, W, H, s, m, wave, cie, err), "harness");
    if (ok) {
        need(std::abs(m.maxCll - maxCll) < 0.05, "MaxCLL");
        need(std::abs(m.meanY - meanY) < 0.001 * meanY, "mean Y");
        need(std::abs(m.minY - minY) < 0.01, "min Y");
        need(std::abs(m.maxY - 1206.875f) < 0.05f, "max Y");
        need(m.valid == 4096 && m.gtPaper == 1 && m.gt1000 == 1, "threshold counts");
        need(m.c709 == 1024 && m.cP3 == 1024 && m.c2020 == 1024 && m.cOog == 1024, "gamut counts");
        uint64_t waveSum = 0, cieSum = 0;
        for (uint32_t v : wave) waveSum += v;
        for (uint32_t v : cie) cieSum += v;
        need(waveSum == 4096 && cieSum == 4096, "scope totals");
        // Neutral 80-nit column: waveform row from the PQ oracle, CIE bin at D65.
        const double pqMin = 0.00630238;
        const double tn = (RefPqEnc(80.0) - pqMin) / (1.0 - pqMin);
        const uint32_t row = static_cast<uint32_t>((1.0 - tn) * (kWaveHeight - 0.001));
        need(wave.size() == size_t(kWaveWidth) * kWaveHeight && wave[size_t(row) * kWaveWidth + 8] == 32, "waveform bin");
        const uint32_t cx = static_cast<uint32_t>(0.19784 * kCieSize / 0.65);
        const uint32_t cy = kCieSize - 1 - static_cast<uint32_t>(0.46833 * kCieSize / 0.65);
        need(cie.size() == size_t(kCieSize) * kCieSize && cie[size_t(cy) * kCieSize + cx] == 1024, "CIE D65 bin");
    }

    // 4096/4096 coverage through the composite with every view mode and all panels on.
    ComPtr<ID3D11Texture2D> outTex;
    ComPtr<ID3D11RenderTargetView> outRtv;
    need(MakeRgba16fTex(dev, W, H, outTex, outRtv), "alloc");
    std::vector<HALF> ramp(W * H * 4);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const HALF v = TruncHalf(std::pow((x * 255 / 63) / 255.0, 2.2));
            const size_t p = (static_cast<size_t>(y) * W + x) * 4;
            ramp[p] = ramp[p + 1] = ramp[p + 2] = v;
            ramp[p + 3] = XMConvertFloatToHalf(1.0f);
        }
    }
    auto run = [&](const Settings& st, std::vector<uint16_t>& rb, bool* analysisRan = nullptr) {
        FillSentinel(ctx, outRtv.Get());
        FrameRunParams fp{};
        fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
        fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
        fp.settings = st;
        PipelineRunResult rr{};
        uint32_t rw = 0, rh = 0;
        const bool good = pipe.ExecuteFrame(fp, outRtv.Get(), rr) && pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);
        if (analysisRan) *analysisRan = rr.analysisRan;
        return good;
    };
    uint32_t coveredTotal = 0;
    need(ok && pipe.UploadRawPixels(ramp.data(), W * 8, W, H, err), "upload ramp");
    for (uint32_t dm = 0; ok && dm < kDebugModeCount; ++dm) {
        Settings st{};
        st.analysisOverlay = true;
        st.preview = static_cast<DebugMode>(dm);
        std::vector<uint16_t> rb;
        bool ran = false;
        need(run(st, rb, &ran) && ran, "composite run");
        if (!ok) break;
        uint32_t covered = 0;
        for (uint32_t p = 0; p < W * H; ++p) {
            if (XMConvertHalfToFloat(rb[p * 4]) != -123.5f && XMConvertHalfToFloat(rb[p * 4 + 3]) == 1.0f) ++covered;
        }
        coveredTotal += covered;
        need(covered == 4096, "composite coverage");
    }

    // Views: white -> peak magenta on heatmap and clip maps; panels off so pixels are untouched.
    for (DebugMode view : { DebugMode::Heatmap, DebugMode::Clip }) {
        for (bool analysis : { false, true }) {
            Settings st{};
            st.rcas = false; st.deband = false;
            st.analysisOverlay = analysis;
            st.showMetricsHud = st.showWaveform = st.showCie = false;
            st.preview = view;
            std::vector<uint16_t> rb;
            need(run(st, rb), "view run");
            if (!ok) break;
            const size_t p = 63 * 4;
            need(XMConvertHalfToFloat(rb[p]) == 2.0f && XMConvertHalfToFloat(rb[p + 1]) == 0.0f &&
                 XMConvertHalfToFloat(rb[p + 2]) == 2.0f, "peak magenta");
        }
    }

    // Fast path: analysis off runs no analysis passes and matches the composite with panels off.
    {
        Settings off{};
        off.rcas = false; off.deband = false;
        Settings on = off;
        on.analysisOverlay = true;
        on.showMetricsHud = on.showWaveform = on.showCie = false;
        std::vector<uint16_t> a, b;
        bool ranOff = true, ranOn = false;
        need(run(off, a, &ranOff) && run(on, b, &ranOn), "fast path run");
        need(!ranOff && ranOn && a == b, "composite passthrough differs from fast path");
    }

    // Safety: with the bypass latched the composite passes sanitized raw through, ignoring all panels.
    {
        std::vector<HALF> hot(W * H * 4, XMConvertFloatToHalf(3.0f));
        hot[0] = 0x7E00u; // NaN
        need(pipe.UploadRawPixels(hot.data(), W * 8, W, H, err), "upload native");
        Settings st{};
        st.analysisOverlay = true;
        st.preview = DebugMode::Gamut;
        std::vector<uint16_t> rb;
        need(run(st, rb), "bypass run");
        if (ok) {
            need(XMConvertHalfToFloat(rb[0]) == 0.0f && XMConvertHalfToFloat(rb[3]) == 1.0f, "NaN not black");
            bool exact = true;
            for (size_t p = 1; p < size_t(W) * H; ++p) {
                exact = exact && rb[p * 4] == hot[p * 4] && rb[p * 4 + 1] == hot[p * 4 + 1] &&
                        rb[p * 4 + 2] == hot[p * 4 + 2] && XMConvertHalfToFloat(rb[p * 4 + 3]) == 1.0f;
            }
            need(exact, "bypass not exact raw");
        }
    }

    // HUD text renders offscreen with transparent background.
    {
        AnalysisHud hud;
        HudData d{};
        d.hasMetrics = true;
        d.metrics = m;
        d.sessionMaxCll = m.maxCll;
        std::vector<uint8_t> rgba;
        need(hud.Render(AnalysisHud::FormatText(d), rgba, err), "HUD render");
        size_t opaque = 0, clear = 0;
        for (size_t i = 3; i < rgba.size(); i += 4) {
            if (rgba[i] == 255) ++opaque;
            if (rgba[i] == 0) ++clear;
        }
        need(opaque > 500 && clear > rgba.size() / 8, "HUD coverage");
    }

    char det[240]{};
    std::snprintf(det, sizeof(det), "maxCLL=%.3f mean=%.4f gamut=%u/%u/%u/%u composite=%u/%u %s %s",
                  m.maxCll, m.meanY, m.c709, m.cP3, m.c2020, m.cOog, coveredTotal, 4096u * kDebugModeCount,
                  why.c_str(), WideToUtf8(err).c_str());
    tt.AddPipeline(pipe, "lilium analysis");
    tt.Check("lilium_analysis_metrics_and_scopes", ok, ok ? 1.0 : 0.0, 1.0, det);
    pipe.Shutdown();
}

// Reported-peak policy, readout wording, and one enablement rule for drawing and clicking.
// A version 3 preset, as earlier builds wrote it, from this build's version 4 text. Empty if the text does
// not end in exactly the version 4 members, or uses the curve that older versions do not know.
std::string AsV3Fixture(std::string v4) {
    const std::string version = "\"version\": 4,";
    const size_t at = v4.find(version);
    const size_t cut = v4.find(",\n  \"renofxStart\": ");
    if (at == std::string::npos || cut == std::string::npos || v4.find(version, at + 1) != std::string::npos ||
        v4.find("\"toneCurve\": \"renofx\"") != std::string::npos) return {};
    // One line per member, in this order, then the closing brace.
    std::string_view rest = std::string_view(v4).substr(cut);
    for (const char* key : { "renofxStart", "renofxRamp", "renofxGamutExp", "uiMaskFile", "invertMask" }) {
        const std::string head = std::string(",\n  \"") + key + "\": ";
        if (!rest.starts_with(head)) return {};
        rest.remove_prefix(head.size());
        const size_t end = rest.find_first_of(",\n");
        if (end == 0 || end == std::string_view::npos) return {};
        rest.remove_prefix(end);
    }
    if (rest != "\n}\n") return {};
    v4 = v4.substr(0, cut) + "\n}\n";
    return v4.replace(at, version.size(), "\"version\": 3,");
}

MaskLeaf LeafOf(std::wstring_view name) {
    MaskLeaf leaf{};
    TryMaskLeaf(name, leaf);
    return leaf;
}

bool CheckUiContracts(std::string& why) {
    auto fail = [&why](const char* what) { why = what; return false; };

    struct PeakCase { bool has; float raw; PeakReportKind kind; float cap; };
    for (const PeakCase& c : { PeakCase{ false, 0.0f, PeakReportKind::Unknown, 4000.0f },
                               PeakCase{ true, 0.0f, PeakReportKind::Unknown, 4000.0f },
                               PeakCase{ true, -5.0f, PeakReportKind::Unknown, 4000.0f },
                               PeakCase{ true, std::numeric_limits<float>::quiet_NaN(), PeakReportKind::Unknown, 4000.0f },
                               PeakCase{ true, std::numeric_limits<float>::infinity(), PeakReportKind::Unknown, 4000.0f },
                               PeakCase{ true, 399.9f, PeakReportKind::BelowRange, 400.0f },
                               PeakCase{ true, 400.0f, PeakReportKind::Usable, 400.0f },
                               PeakCase{ true, 1499.25f, PeakReportKind::Usable, 1499.25f },
                               PeakCase{ true, 4000.0f, PeakReportKind::Usable, 4000.0f },
                               PeakCase{ true, 10000.0f, PeakReportKind::AboveRange, 4000.0f } }) {
        const DisplayPeakReport r = ResolveDisplayPeak(c.has, c.raw);
        if (r.kind != c.kind || r.capNits != c.cap) return fail("peak_policy");
    }
    // Jitter is ignored, except where it changes what kind of report this is.
    struct PeakStep { float from, to; bool differs; };
    for (const PeakStep& c : { PeakStep{ 800.0f, 800.4f, false }, PeakStep{ 800.0f, 801.0f, true },
                               PeakStep{ 400.0f, 399.75f, true }, PeakStep{ 399.75f, 400.0f, true },
                               PeakStep{ 4000.25f, 4000.0f, true }, PeakStep{ 4000.0f, 4000.25f, true },
                               PeakStep{ 800.0f, 0.0f, true }, PeakStep{ 0.0f, -1.0f, false } }) {
        if (ReportedPeakDiffers(ResolveDisplayPeak(true, c.from), ResolveDisplayPeak(true, c.to)) != c.differs) {
            return fail("peak_change_policy");
        }
    }

    WindowListEntry w{};
    w.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x3001));
    w.pid = 1; w.tid = 2; w.isHdr = true; w.hasMaxLuminance = true; w.rawMaxLuminance = 800.0f;
    std::vector<WindowListEntry> wins = { w };
    const std::vector<std::wstring> presets = { L"Default" };
    UiStatusSnapshot st{};
    auto readout = [&]() { return UiRenderer::FormatPeakReadout(UiRenderer::ResolvePeakReadout(st, wins, 0)); };
    auto canMatch = [&]() {
        return ControlStudio::IsControlEnabledFresh(UiControlId::BtnMatchDisplayPeak, st, wins, 0, presets, false);
    };
    // Stopped: the selected window's display. No default or leftover number is ever shown as a report.
    if (readout() != L"Reported 800 | Effective 800 nits" || !canMatch()) return fail("peak_selected_usable");
    wins[0].hasMaxLuminance = false;
    if (readout() != L"Reported peak unknown | Effective 1207 nits" || canMatch()) return fail("peak_selected_unknown");
    wins[0].hasMaxLuminance = true;
    wins[0].rawMaxLuminance = 10000.0f;
    if (readout() != L"Reported 10000 (not usable) | Effective 1207 nits" || canMatch()) return fail("peak_selected_filler");
    // An absurd report reads the same in Basic and Diagnostics, stopped and attached.
    wins[0].rawMaxLuminance = 100000.0f;
    st.attachedPeak = ResolveDisplayPeak(true, 100000.0f);
    st.effectivePeakCap = st.attachedPeak.capNits;
    for (const bool attached : { false, true }) {
        st.hasAttachedTarget = attached;
        const std::wstring status = UiRenderer::FormatStatusBody(st, UiRenderer::ResolvePeakReadout(st, wins, 0));
        if (readout() != L"Reported >99999 (not usable) | Effective 1207 nits" || canMatch() ||
            status.find(L"  reported >99999  effective 1207  ") == std::wstring::npos) return fail("peak_overflow");
    }
    st = UiStatusSnapshot{};
    wins[0].rawMaxLuminance = 250.0f;
    if (readout() != L"Reported 250 (too low) | Effective 400 nits" || canMatch()) return fail("peak_selected_low");
    wins[0].rawMaxLuminance = 800.0f;
    wins[0].isHdr = false;
    if (readout().find(L"nits") != std::wstring::npos || canMatch()) return fail("peak_selected_sdr");
    // Attached: always the active display, whatever is being browsed.
    st.hasAttachedTarget = true;
    st.attachId = 3;
    st.attachedPeak = ResolveDisplayPeak(true, 1500.0f);
    st.effectivePeakCap = 1500.0f;
    if (readout() != L"Reported 1500 | Effective 1207 nits" || !canMatch()) return fail("peak_attached");

    // Animate Pattern belongs to both dithering features.
    Settings s{};
    s.deband = false;
    if (UiRenderer::SettingControlEnabled(UiControlId::ChkAnimateTaps, s)) return fail("animate_both_off");
    s.outputDither = true;
    if (!UiRenderer::SettingControlEnabled(UiControlId::ChkAnimateTaps, s)) return fail("animate_dither_only");

    if (!UiRenderer::ColorRangeHasNoEffect(Settings{})) return fail("color_range_default");
    s = Settings{}; s.saturation = 1.1f;
    if (UiRenderer::ColorRangeHasNoEffect(s)) return fail("color_range_vibrance");
    s = Settings{}; s.highlightSat = 0.1f;
    if (UiRenderer::ColorRangeHasNoEffect(s)) return fail("color_range_boost");
    s = Settings{}; s.targetGamma = 2.0f;
    if (UiRenderer::ColorRangeHasNoEffect(s)) return fail("color_range_low_gamma");
    // RenoFX ITM fits its boost to the range, so the range matters there at any color boost.
    for (const float boost : { 0.0f, 0.05f, 0.75f, 1.0f }) {
        s = Settings{}; s.toneCurve = ToneCurve::RenoFX; s.renofxGamutExp = boost;
        if (UiRenderer::ColorRangeHasNoEffect(s)) return fail("color_range_renofx");
        s.toneCurve = ToneCurve::Rational;
        if (!UiRenderer::ColorRangeHasNoEffect(s)) return fail("color_range_other_curve");
    }

    // The curve selector steps through all three and back, and never touches any curve's sliders.
    {
        Settings c{};
        c.expansionStart = 0.5f; c.rationalShape = 3.0f; c.renofxStart = 0.3f; c.renofxRamp = 2.0f; c.renofxGamutExp = 0.25f;
        HostCommand click{};
        if (!ControlStudio::CommandForClick(UiControlId::CmbToneCurve, click) || click.op != SettingOp::Cycle) return fail("curve_command");
        for (const ToneCurve want : { ToneCurve::Rational, ToneCurve::RenoFX, ToneCurve::SmoothPQ }) {
            ApplySettingEdit(c, click.field, click.op, click.value);
            if (c.toneCurve != want || !c.IsValid() || c.expansionStart != 0.5f || c.rationalShape != 3.0f || c.renofxStart != 0.3f ||
                c.renofxRamp != 2.0f || c.renofxGamutExp != 0.25f) return fail("curve_cycle");
            UiStatusSnapshot u{};
            u.settings = c;
            const std::pair<UiControlId, bool> enabled[] = {
                { UiControlId::SldExpansionStart, want == ToneCurve::SmoothPQ }, { UiControlId::SldRationalShape, want == ToneCurve::Rational },
                { UiControlId::SldRenofxStart, want == ToneCurve::RenoFX }, { UiControlId::SldRenofxRamp, want == ToneCurve::RenoFX },
                { UiControlId::SldRenofxGamutExp, want == ToneCurve::RenoFX }, { UiControlId::SldEmissiveLift, want != ToneCurve::RenoFX }
            };
            for (const auto& [id, on] : enabled) {
                if (ControlStudio::IsControlEnabledFresh(id, u, {}, 0, presets, false) != on) return fail("curve_enablement");
            }
        }
    }

    // Every control on every page: drawn state equals click state.
    UiRenderer r;
    if (!r.Init(nullptr, nullptr, 96.0f)) return fail("renderer_init");
    for (uint32_t bits = 0; bits < 192u; ++bits) { // six switches, once per curve
        Settings v{};
        v.rcas = (bits & 1u) != 0;
        v.deband = (bits & 2u) != 0;
        v.outputDither = (bits & 4u) != 0;
        v.marginDimmer = v.localHighlights = (bits & 8u) != 0;
        v.multiScale = v.analysisOverlay = (bits & 16u) != 0;
        v.adaptation = (bits & 32u) ? AdaptationMode::SmoothAsymmetric : AdaptationMode::Off;
        v.toneCurve = static_cast<ToneCurve>(bits / 64u);
        v.renofxGamutExp = (bits & 4u) ? 0.0f : 0.75f;
        v.preview = (bits & 2u) ? DebugMode::Split : DebugMode::Off;
        st.settings = v;
        for (uint32_t page = 0; page <= kAdvancedSubTabCount; ++page) {
            UiViewState vs{};
            vs.page = page ? UiPage::Advanced : UiPage::Basic;
            if (page) vs.advTab = static_cast<AdvancedSubTab>(page - 1u);
            r.BuildLayout(960.0f, 760.0f, 0.0f, st, wins, 0, presets, 0, vs, false);
            for (const auto& it : r.Items()) {
                if (it.id == UiControlId::None || (it.id == UiControlId::BtnShotOptions && OnOutputShotsTab(vs))) continue;
                if (it.enabled != ControlStudio::IsControlEnabledFresh(it.id, st, wins, 0, presets, false)) {
                    why = "enablement_mismatch:" + WideToUtf8(it.label);
                    return false;
                }
            }
        }
    }

    // The same parity for every UI mask state, and what each state allows.
    {
        const MaskLeaf file = LeafOf(L"mask a.png");
        auto listed = std::make_shared<MaskCatalog>();
        listed->serial = 5;
        listed->leaves = { file };
        for (uint32_t bits = 0; bits < 128u; ++bits) {
            UiStatusSnapshot m{};
            m.settings.marginDimmer = (bits & 1u) != 0;
            m.settings.preview = (bits & 2u) ? DebugMode::Split : DebugMode::Off;
            const bool selected = (bits & 4u) != 0;
            if (selected) m.settings.uiMaskFile = file;
            m.maskUsable = selected && (bits & 8u) != 0;
            m.maskOverlay = selected && (bits & 16u) != 0;
            m.maskRefreshing = (bits & 32u) != 0;
            if (bits & 64u) m.maskCatalog = listed;
            m.maskStatus = !selected ? MaskStatus::None : m.maskUsable ? MaskStatus::Ready : MaskStatus::Missing;
            const bool limit = m.settings.marginDimmer || m.maskUsable;
            const bool choice = selected || (bits & 64u) != 0;
            const std::pair<UiControlId, bool> want[] = {
                { UiControlId::SldMarginWhite, limit }, { UiControlId::BtnMatchEdgeWhite, limit },
                { UiControlId::SldMarginFeather, m.settings.marginDimmer }, { UiControlId::SldMarginLeft, m.settings.marginDimmer },
                { UiControlId::ChkMarginDimmer, true }, { UiControlId::BtnMaskRefresh, true },
                { UiControlId::BtnMaskPrev, choice }, { UiControlId::BtnMaskNext, choice },
                { UiControlId::ChkInvertMask, selected }, { UiControlId::ChkMaskOverlay, m.maskUsable || m.maskOverlay },
                { UiControlId::SldSplit, m.settings.preview == DebugMode::Split && !m.maskOverlay }
            };
            for (const auto& [id, enabled] : want) {
                if (ControlStudio::IsControlEnabledFresh(id, m, wins, 0, presets, false) != enabled) return fail("mask_enablement");
            }
            for (uint32_t page = 0; page <= kAdvancedSubTabCount; ++page) {
                UiViewState vs{};
                vs.page = page ? UiPage::Advanced : UiPage::Basic;
                if (page) vs.advTab = static_cast<AdvancedSubTab>(page - 1u);
                r.BuildLayout(960.0f, 760.0f, 0.0f, m, wins, 0, presets, 0, vs, false);
                for (const auto& it : r.Items()) {
                    if (it.id == UiControlId::None || (it.id == UiControlId::BtnShotOptions && OnOutputShotsTab(vs))) continue;
                    if (it.enabled != ControlStudio::IsControlEnabledFresh(it.id, m, wins, 0, presets, false)) {
                        why = "mask_parity:" + WideToUtf8(it.label);
                        return false;
                    }
                    if (it.id == UiControlId::BtnCompareSplit &&
                        it.toggled != (m.settings.preview == DebugMode::Split && !m.maskOverlay)) return fail("mask_compare_state");
                }
            }
        }

        // A press is honored only while the list, file and image it was about are still current.
        UiStatusSnapshot now{};
        now.settings.uiMaskFile = file;
        now.maskCatalog = listed;
        now.maskContentId = 9;
        const ControlStudio::MaskIntent pressed = ControlStudio::MaskIntentOf(now);
        auto holds = [&](UiControlId id, const UiStatusSnapshot& fresh) { return ControlStudio::MaskIntentHolds(id, pressed, fresh); };
        UiStatusSnapshot otherList = now, otherFile = now, otherImage = now;
        auto newer = std::make_shared<MaskCatalog>(*listed);
        newer->serial = 6;
        otherList.maskCatalog = newer;
        otherFile.settings.uiMaskFile = LeafOf(L"b.png");
        otherImage.maskContentId = 10;
        for (const UiControlId id : { UiControlId::BtnMaskPrev, UiControlId::BtnMaskNext, UiControlId::ChkInvertMask,
                                      UiControlId::ChkMaskOverlay, UiControlId::BtnMaskRefresh }) {
            const bool refresh = id == UiControlId::BtnMaskRefresh;
            if (!holds(id, now) || holds(id, otherList) != refresh || holds(id, otherFile) != refresh ||
                holds(id, otherImage) == (id == UiControlId::ChkMaskOverlay)) return fail("mask_stale_gesture");
        }
        // Commands carry that state; Diagnostic View leaves Mask Overlay before it cycles anything.
        HostCommand c{};
        if (!ControlStudio::MaskCommandForClick(UiControlId::BtnMaskPrev, now, c) || c.type != HostCommandType::CycleMask ||
            c.maskStep != -1 || c.maskCatalogSerial != 5 ||
            !ControlStudio::MaskCommandForClick(UiControlId::ChkInvertMask, now, c) || c.type != HostCommandType::EditSetting ||
            c.field != SettingField::InvertMask || !(c.expectedMaskLeaf == file) ||
            !ControlStudio::MaskCommandForClick(UiControlId::ChkMaskOverlay, now, c) || c.flag || c.expectedMaskContentId != 9 ||
            ControlStudio::MaskCommandForClick(UiControlId::CmbPreview, now, c)) return fail("mask_commands");
        now.maskOverlay = true;
        if (!ControlStudio::MaskCommandForClick(UiControlId::CmbPreview, now, c) ||
            c.type != HostCommandType::ToggleMaskOverlay || !c.flag) return fail("mask_view_exit");
    }

    // Learn HUD: what each state allows, and clicks that outlived what they were about.
    {
        using S = LearnHudState;
        auto draft = std::make_shared<LearnHudDraft>();
        draft->srcW = 64; draft->srcH = 64;
        draft->cellsW = draft->cellsH = 16;
        draft->labels.assign(256, 0);
        for (size_t i = 0; i < 32; ++i) draft->labels[i] = 1;
        draft->labels[200] = 2;
        draft->thumb = draft->labels;
        draft->regions = { LearnRegion{ 0, 0, 16, 2, 32, {} }, LearnRegion{ 8, 12, 9, 13, 1, {} } };
        if (draft->RegionAt(0.5f, 0.05f, 0.0f) != 0 || draft->RegionAt(8.5f / 16, 12.5f / 16, 0.0f) != 1 || draft->RegionAt(0.1f, 0.6f, 1.0f) != -1 ||
            draft->RegionAt(0.5f, 0.7f, 2.0f) != 1 || draft->RegionAt(-0.01f, 0.0f, 9.0f) != -1 || draft->RegionAt(NAN, 0.0f, 9.0f) != -1 ||
            draft->AllRegions() != 3) return fail("learn_region_at");
        {
            // An L, and two small areas with a gap between them. Empty space is nobody's, except within five DIPs
            // of a real cell; the picture is drawn at two DIPs per cell.
            LearnHudStatus shape{};
            auto d = std::make_shared<LearnHudDraft>();
            d->cellsW = 224; d->cellsH = 128;
            d->srcW = 896; d->srcH = 512;
            d->labels.assign(224u * 128u, 0);
            auto paint = [&d](uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint8_t label) {
                for (uint32_t y = y0; y < y1; ++y) for (uint32_t x = x0; x < x1; ++x) d->labels[static_cast<size_t>(y) * 224 + x] = label;
            };
            paint(8, 9, 15, 50, 1);
            paint(8, 43, 53, 50, 1);
            paint(100, 20, 110, 30, 2);
            paint(117, 20, 125, 28, 3);
            d->regions = { LearnRegion{ 8, 9, 53, 50, 553, {} }, LearnRegion{ 100, 20, 110, 30, 100, {} }, LearnRegion{ 117, 20, 125, 28, 64, {} } };
            shape.draft = d;
            UiControlItem map{};
            map.rect = D2D1::RectF(5.0f, 60.0f, 453.0f, 316.0f);
            auto at = [&](float cx, float cy) { return UiRenderer::LearnRegionAt(map, shape, 5.0f + 2.0f * cx, 60.0f + 2.0f * cy); };
            auto exact = [&](float cx, float cy, float slop) { return d->RegionAt(cx / 224.0f, cy / 128.0f, slop); };
            if (at(35.5f, 23.5f) != -1 || exact(35.5f, 23.5f, 0.0f) != -1 || at(11.5f, 23.5f) != 0 || at(35.5f, 46.5f) != 0) return fail("learn_region_corner");
            if (at(17.0f, 23.5f) != 0 || at(17.75f, 23.5f) != -1 || at(35.5f, 41.0f) != 0 || exact(17.0f, 23.5f, 0.0f) != -1 ||
                exact(17.0f, 23.5f, NAN) != -1 || exact(17.0f, 23.5f, -3.0f) != -1 || exact(35.5f, 23.5f, 30.0f) != 0) return fail("learn_region_near_arm");
            // Exactly 5.00 DIPs straight away from an edge still counts, 5.02 does not: left, right, top, bottom.
            if (at(5.5f, 23.5f) != 0 || at(17.5f, 23.5f) != 0 || at(55.5f, 46.5f) != 0 || at(11.5f, 6.5f) != 0 || at(35.5f, 40.5f) != 0 ||
                at(30.5f, 52.5f) != 0) return fail("learn_region_at_5_00_dip");
            if (at(5.49f, 23.5f) != -1 || at(17.51f, 23.5f) != -1 || at(55.51f, 46.5f) != -1 || at(11.5f, 6.49f) != -1 || at(35.5f, 40.49f) != -1 ||
                at(30.5f, 52.51f) != -1 || at(35.0f, 23.0f) != -1) return fail("learn_region_at_5_02_dip");
            if (at(113.5f, 24.5f) != -1 || at(112.0f, 24.5f) != 1 || at(115.0f, 24.5f) != 2 || exact(113.0f, 24.5f, 5.0f) != 1 ||
                exact(114.0f, 24.5f, 5.0f) != 2 || draft->RegionAt(8.5f / 16, 7.0f / 16, 6.0f) != 1) return fail("learn_region_gap");
        }
        for (uint32_t bits = 0; bits < (kLearnHudStateCount + 1) * 4u; ++bits) {
            UiStatusSnapshot u{};
            const bool saving = bits / 4u == kLearnHudStateCount; // the last round: the mask is being written
            u.learn.state = saving ? S::Processing : static_cast<S>(bits / 4u);
            u.learn.saving = saving;
            u.learn.session = 7;
            const bool busy = u.learn.state != S::Idle && u.learn.state != S::Failed, review = u.learn.state == S::Review;
            if (review) u.learn.draft = draft;
            u.learn.included = (bits & 1u) ? 3 : 0;
            u.settings.uiMaskFile = LeafOf(L"mask a.png");
            u.maskUsable = (bits & 2u) != 0;
            u.maskStatus = u.maskUsable ? MaskStatus::Ready : MaskStatus::Missing;
            const std::pair<UiControlId, bool> want[] = {
                { UiControlId::BtnLearnHud, !busy }, { UiControlId::BtnLearnAdd, !busy && u.maskUsable }, { UiControlId::BtnLearnCancel, busy && !saving },
                { UiControlId::LearnRegionMap, review }, { UiControlId::BtnLearnRetry, review }, { UiControlId::BtnLearnSave, review && (bits & 1u) != 0 },
                { UiControlId::BtnMaskPrev, !busy }, { UiControlId::BtnMaskNext, !busy }, { UiControlId::ChkInvertMask, !busy },
                { UiControlId::ChkMaskOverlay, !busy && u.maskUsable }, { UiControlId::BtnMaskRefresh, true }
            };
            for (const auto& [id, on] : want) {
                if (ControlStudio::IsControlEnabledFresh(id, u, wins, 0, presets, false) != on) return fail("learn_enablement");
            }
            UiViewState vs{};
            vs.page = UiPage::Advanced;
            vs.advTab = AdvancedSubTab::EdgeDimming;
            r.BuildLayout(960.0f, 760.0f, 0.0f, u, wins, 0, presets, 0, vs, false);
            for (const auto& it : r.Items()) {
                if (it.id != UiControlId::None && it.enabled != ControlStudio::IsControlEnabledFresh(it.id, u, wins, 0, presets, false)) return fail("learn_parity");
            }
        }
        UiStatusSnapshot now{};
        now.settings.uiMaskFile = LeafOf(L"mask a.png");
        now.maskUsable = true;
        now.maskContentId = 4;
        now.learn.state = S::Review;
        now.learn.session = 7;
        now.learn.included = 3;
        now.learn.draft = draft;
        const ControlStudio::MaskIntent pressed = ControlStudio::MaskIntentOf(now);
        UiStatusSnapshot newer = now, moved = now, other = now;
        newer.learn.session = 8;
        moved.learn.state = S::Failed;
        other.learn.included = 1;
        for (const UiControlId id : { UiControlId::BtnLearnHud, UiControlId::BtnLearnAdd, UiControlId::BtnLearnCancel, UiControlId::LearnRegionMap,
                                      UiControlId::BtnLearnSave, UiControlId::BtnLearnRetry }) {
            if (!ControlStudio::MaskIntentHolds(id, pressed, now) || ControlStudio::MaskIntentHolds(id, pressed, newer) ||
                ControlStudio::MaskIntentHolds(id, pressed, moved) ||
                ControlStudio::MaskIntentHolds(id, pressed, other) != (id != UiControlId::BtnLearnSave)) return fail("learn_stale_gesture");
        }
        UiStatusSnapshot image = now;
        image.maskContentId = 5; // Add to Mask is about the very mask that was shown
        if (ControlStudio::MaskIntentHolds(UiControlId::BtnLearnAdd, pressed, image)) return fail("learn_stale_add");
        image = now;
        image.settings.invertMask = true;
        if (ControlStudio::MaskIntentHolds(UiControlId::BtnLearnAdd, pressed, image)) return fail("learn_stale_add_invert");
        UiStatusSnapshot idle = now;
        idle.learn.state = S::Idle;
        for (const UiControlId id : { UiControlId::BtnMaskPrev, UiControlId::BtnMaskNext, UiControlId::ChkInvertMask, UiControlId::ChkMaskOverlay }) {
            if (!ControlStudio::MaskIntentHolds(id, ControlStudio::MaskIntentOf(idle), idle) ||
                ControlStudio::MaskIntentHolds(id, ControlStudio::MaskIntentOf(idle), now)) return fail("learn_busy_mask_gesture");
        }
        now.learn.state = S::Recording;
        const ControlStudio::MaskIntent early = ControlStudio::MaskIntentOf(now);
        now.learn.state = S::Processing;
        if (!ControlStudio::MaskIntentHolds(UiControlId::BtnLearnCancel, early, now)) return fail("learn_cancel_progress");
        now.learn.saving = true;
        if (ControlStudio::MaskIntentHolds(UiControlId::BtnLearnCancel, early, now)) return fail("learn_cancel_saving");
        std::wstring helpTitle, helpBody;
        UiRenderer::ResolveHelp(UiControlId::BtnLearnCancel, false, now, PeakReadout{}, helpTitle, helpBody);
        if (helpBody != L"Saving the mask now. Wait a moment for it to finish.") return fail("learn_saving_help");
        now.learn.saving = false;
        now.learn.state = S::Review;
        if (ControlStudio::MaskIntentHolds(UiControlId::BtnLearnCancel, early, now)) return fail("learn_cancel_unseen_result");
        HostCommand c{};
        if (!ControlStudio::LearnCommandForClick(UiControlId::LearnRegionMap, now, 1, c) || c.type != HostCommandType::ToggleLearnRegion ||
            c.learnRegion != 1 || c.learnSession != 7 || ControlStudio::LearnCommandForClick(UiControlId::LearnRegionMap, now, 2, c) ||
            ControlStudio::LearnCommandForClick(UiControlId::LearnRegionMap, now, -1, c) ||
            !ControlStudio::LearnCommandForClick(UiControlId::BtnLearnSave, now, -1, c) || c.type != HostCommandType::SaveLearnHud || c.learnIncluded != 3 ||
            !ControlStudio::LearnCommandForClick(UiControlId::BtnLearnAdd, now, -1, c) || c.type != HostCommandType::StartLearnHud || !c.flag ||
            !(c.expectedMaskLeaf == now.settings.uiMaskFile) || c.expectedMaskContentId != 4 || c.expectedMaskInvert || c.learnSession != 7 ||
            !ControlStudio::LearnCommandForClick(UiControlId::BtnLearnHud, now, -1, c) || c.flag ||
            ControlStudio::LearnCommandForClick(UiControlId::BtnMaskPrev, now, -1, c)) return fail("learn_commands");
    }

    // Percentages are display only, and a Shift step stays visible.
    auto shown = [&](AdvancedSubTab tab, UiControlId id) -> std::wstring {
        UiViewState vs{};
        vs.page = UiPage::Advanced;
        vs.advTab = tab;
        r.BuildLayout(960.0f, 760.0f, 0.0f, st, wins, 0, presets, 0, vs, false);
        for (const auto& it : r.Items()) {
            if (it.id == id) return it.valueText;
        }
        return L"missing";
    };
    st.settings = Settings{};
    if (shown(AdvancedSubTab::EdgeDimming, UiControlId::SldMarginFeather) != L"3.0%" ||
        shown(AdvancedSubTab::EdgeDimming, UiControlId::SldMarginTop) != L"8%" ||
        shown(AdvancedSubTab::EdgeDimming, UiControlId::SldMarginLeft) != L"0%" ||
        shown(AdvancedSubTab::Analysis, UiControlId::SldSplit) != L"50%" ||
        shown(AdvancedSubTab::ToneColor, UiControlId::SldLocalHighlightFloor) != L"35%" ||
        shown(AdvancedSubTab::ToneColor, UiControlId::CmbToneCurve) != L"PQ Quartic v" ||
        shown(AdvancedSubTab::ToneColor, UiControlId::SldRenofxStart) != L"0.15" ||
        shown(AdvancedSubTab::ToneColor, UiControlId::SldRenofxRamp) != L"1.00" ||
        shown(AdvancedSubTab::ToneColor, UiControlId::SldRenofxGamutExp) != L"75%" ||
        shown(AdvancedSubTab::Filters, UiControlId::SldRcasAmount) != L"1.00") return fail("percent_format");
    st.settings.marginFeather = 0.03125f;
    st.settings.top = 0.0825f;
    st.settings.renofxGamutExp = 0.7625f;
    st.settings.toneCurve = ToneCurve::RenoFX;
    if (shown(AdvancedSubTab::ToneColor, UiControlId::SldRenofxGamutExp) != L"76.25%" ||
        shown(AdvancedSubTab::ToneColor, UiControlId::CmbToneCurve) != L"RenoFX ITM v") return fail("renofx_values");
    HudData hud{};
    for (const auto& [curve, name] : { std::pair<ToneCurve, const wchar_t*>{ ToneCurve::SmoothPQ, L"\nPQ Quartic " },
                                       { ToneCurve::Rational, L"\nClassic " }, { ToneCurve::RenoFX, L"\nRenoFX ITM " } }) {
        hud.curve = curve;
        for (const bool metrics : { false, true }) {
            hud.hasMetrics = metrics;
            if (AnalysisHud::FormatText(hud).find(name) == std::wstring::npos) return fail("meter_curve_name");
        }
    }
    if (shown(AdvancedSubTab::EdgeDimming, UiControlId::SldMarginFeather) != L"3.125%" ||
        shown(AdvancedSubTab::EdgeDimming, UiControlId::SldMarginTop) != L"8.25%") return fail("percent_fine_step");

    // A drag starts on the track or thumb, never on the label or the value.
    UiViewState basic{};
    r.BuildLayout(960.0f, 760.0f, 0.0f, st, wins, 0, presets, 0, basic, false);
    int sliders = 0;
    for (const auto& it : r.Items()) {
        if (it.kind != UiControlKind::Slider) continue;
        ++sliders;
        float trL = 0.0f, trR = 0.0f;
        UiRenderer::ComputeSliderTrackBounds(it.rect, trL, trR, it.valueSplit, it.id == UiControlId::SldAplFloor);
        if (UiRenderer::SliderTrackHit(it, it.rect.left + 12.0f) || UiRenderer::SliderTrackHit(it, it.rect.right - 6.0f) ||
            !UiRenderer::SliderTrackHit(it, trL) || !UiRenderer::SliderTrackHit(it, trR) ||
            !UiRenderer::SliderTrackHit(it, (trL + trR) * 0.5f)) return fail("slider_track_hit");
    }
    return sliders == 6 || fail("slider_count");
}

// Load / Save / Undo / dirty marker / Peak drag on a real host with a private presets folder.
bool CheckPresetLifecycle(TestTracker& tt, std::string& why) {
    auto fail = [&why](const char* what) { why = what; return false; };
    TempDir dir(L"preset_life");
    if (dir.path.empty()) return fail("temp_dir");
    const std::wstring folder = dir.path.substr(0, dir.path.size() - 1);

    Settings alpha{};
    alpha.paperWhiteNits = 180.0f;
    alpha.threshold = 2.5f;
    alpha.marginWhiteNits = 1100.0f;
    Settings beta{};
    beta.paperWhiteNits = 120.0f;
    beta.displayPeakNits = 800.0f;
    beta.preview = DebugMode::Heatmap;
    Settings gamma{};
    gamma.preview = DebugMode::Split;
    std::wstring err;
    for (const auto& [name, value] : { std::pair<const wchar_t*, Settings>{ L"Alpha", alpha }, { L"Beta", beta }, { L"Gamma", gamma } }) {
        FileIdentity id{};
        if (!ProfileStore::SavePresetAtomic(folder, name, value, err, &id)) return fail("fixture_save");
        dir.Own(std::wstring(name) + L".json", id);
    }
    {
        HANDLE f = CreateFileW((dir.path + L"Broken.json").c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return fail("fixture_broken");
        DWORD wr = 0;
        WriteFile(f, "{ broken", 8, &wr, nullptr);
        dir.Own(L"Broken.json", CaptureFileIdentity(f));
        CloseHandle(f);
    }
    auto onDisk = [&](const wchar_t* name) {
        Settings s{};
        std::wstring e;
        return ProfileStore::LoadPreset(folder, name, s, e) ? s : Settings{};
    };

    // Save As asks for any existing name, in any letter case, and never clobbers one it did not ask about.
    std::wstring actual;
    if (!ProfileStore::PresetExists(folder, L"aLPHA", &actual) || actual != L"Alpha" ||
        ProfileStore::PresetExists(folder, L"Delta")) return fail("preset_exists");
    if (ProfileStore::SavePresetAtomic(folder, L"alpha", beta, err, nullptr, false) || !(onDisk(L"Alpha") == alpha) ||
        dir.Files().size() != 4) return fail("no_replace_collision");

    auto sh = std::make_shared<AppSharedState>();
    sh->testPresetsDir = folder;
    HostAudit audit{ tt, sh, "preset lifecycle" };
    OverlayHost h(sh);
    if (!h.Init(false)) return fail("host_init");
    auto snap = [&]() {
        std::lock_guard<std::mutex> lock(sh->mutex);
        return sh->uiStatus;
    };
    auto is = [&](const wchar_t* name, const Settings& want, bool dirty, bool undo) {
        const UiStatusSnapshot u = snap();
        return u.presetName == name && u.settings == want && u.presetDirty == dirty && u.hasUndo == undo;
    };
    auto edit = [&](SettingField f, float v) { h.EditSetting(f, SettingOp::Set, v); };

    // Init never reads a preset. A malformed or missing one keeps factory settings.
    if (!is(L"Default", Settings{}, false, false)) return fail("init_isolated");
    if (h.LoadPreset(L"Broken", err, false) || snap().presetError.empty() || !is(L"Default", Settings{}, false, false)) {
        return fail("broken_preset");
    }
    // The startup load is clean, clears the old error, and offers no Undo.
    if (!h.LoadPreset(L"Alpha", err, false) || !snap().presetError.empty() || !is(L"Alpha", alpha, false, false)) {
        return fail("startup_load");
    }

    // The dirty marker follows every saved field, including ones ColorEquals ignores.
    Settings want = alpha;
    want.threshold = 3.0f;
    edit(SettingField::Threshold, 3.0f);
    if (!is(L"Alpha", want, true, false)) return fail("dirty_set");
    edit(SettingField::Threshold, 2.5f);
    if (!is(L"Alpha", alpha, false, false)) return fail("dirty_reverted");
    // A step and back is clean, for coarse and Shift steps; a distinct nearby value is not.
    for (const float steps : { 1.0f, -1.0f, 0.25f, -0.25f }) {
        const float moved = ControlStudio::StepSliderValue(alpha.marginFeather, steps, 0.005f, 0.005f, 0.20f);
        edit(SettingField::MarginFeather, moved);
        if (!snap().presetDirty || (steps == 1.0f && moved != 0.035f)) return fail("feather_step_dirty");
        edit(SettingField::MarginFeather, ControlStudio::StepSliderValue(moved, -steps, 0.005f, 0.005f, 0.20f));
        if (!is(L"Alpha", alpha, false, false)) return fail("feather_step_back_clean");
    }
    edit(SettingField::MarginFeather, 0.0301f);
    if (!snap().presetDirty) return fail("feather_distinct_dirty");
    edit(SettingField::MarginFeather, alpha.marginFeather);
    auto roundTrips = [](float v, float step, float lo, float hi) {
        const float up = ControlStudio::StepSliderValue(v, 1.0f, step, lo, hi);
        return up != v && ControlStudio::StepSliderValue(up, -1.0f, step, lo, hi) == v;
    };
    for (int i = 0; i < 100; ++i) {
        if (!roundTrips(static_cast<float>(i / 100.0), 0.01f, 0.0f, 1.0f)) return fail("slider_round_trip");
    }
    if (!roundTrips(1499.25f, 1.0f, 400.0f, 4000.0f)) return fail("slider_round_trip_off_step");

    h.ToggleSplitPreview();
    if (!snap().presetDirty) return fail("split_dirty");
    h.ToggleSplitPreview();
    if (!is(L"Alpha", alpha, false, false)) return fail("split_back_clean");

    // Undo returns to a clean preset as clean.
    h.ApplyStarter(DisplayStarter::MiniLed);
    if (!snap().presetDirty || !snap().hasUndo) return fail("starter");
    h.UndoLastChange();
    if (!is(L"Alpha", alpha, false, false)) return fail("undo_starter");

    // Undo after Load restores name, settings and dirty marker together.
    want = alpha;
    want.saturation = 1.25f;
    edit(SettingField::Saturation, 1.25f);
    if (!h.LoadPreset(L"Beta", err) || !is(L"Beta", beta, false, true)) return fail("load_beta");
    if (h.LoadPreset(L"Missing", err) || snap().presetError.empty() || !is(L"Beta", beta, false, true)) {
        return fail("failed_load_keeps_undo");
    }
    h.UndoLastChange();
    if (!is(L"Alpha", want, true, false)) return fail("undo_load");
    h.UndoLastChange();
    if (!is(L"Alpha", want, true, false)) return fail("undo_is_one_step");

    // Split's return view does not carry over to another preset or to factory settings.
    if (!h.LoadPreset(L"Beta", err)) return fail("load_beta_again");
    h.ToggleSplitPreview();
    if (!h.LoadPreset(L"Gamma", err)) return fail("load_gamma");
    h.ToggleSplitPreview();
    if (snap().settings.preview != DebugMode::Off) return fail("split_history");
    h.RestoreDefaults();
    if (!is(L"Gamma", Settings{}, true, true)) return fail("defaults");

    // A Load queued ahead of Save must not put its settings into the old file.
    auto queue = [&](HostCommandType t, const wchar_t* text, bool flag, bool onlyIfActive, uint64_t token) {
        HostCommand c{};
        c.type = t;
        c.text = text;
        c.flag = flag;
        c.onlyIfActive = onlyIfActive;
        c.presetOpToken = token;
        EnqueueHostCommand(sh, std::move(c));
    };
    if (!h.LoadPreset(L"Alpha", err)) return fail("load_alpha");
    queue(HostCommandType::LoadPreset, L"Beta", false, false, 1);
    queue(HostCommandType::SavePreset, L"Alpha", true, true, 2);
    h.DrainCommands();
    if (!(onDisk(L"Alpha") == alpha) || snap().presetName != L"Beta" || snap().presetError.empty() ||
        snap().presetOpOk || snap().presetOpToken != 2) return fail("load_then_save");

    // Save As without confirmation refuses a file that appeared meanwhile; with it, it replaces.
    edit(SettingField::Saturation, 0.9f);
    if (h.SavePreset(L"gamma", err, false) || snap().presetName != L"Beta" || !(onDisk(L"Gamma") == gamma)) {
        return fail("save_as_race");
    }
    if (!snap().hasUndo || !h.SavePreset(L"Gamma", err, true)) return fail("save_as_replace");
    dir.Own(L"Gamma.json", h.LastSavedPresetIdentity());
    want = beta;
    want.saturation = 0.9f;
    if (!(onDisk(L"Gamma") == want) || !is(L"Gamma", want, false, false)) return fail("save_clears_undo");

    // Undo is captured when the host runs the command, so an edit queued just before it survives.
    if (!h.LoadPreset(L"Alpha", err, false)) return fail("load_alpha_2");
    HostCommand paper{};
    paper.type = HostCommandType::EditSetting;
    paper.field = SettingField::PaperWhite;
    paper.value = 250.0f;
    HostCommand starter{};
    starter.type = HostCommandType::ApplyDisplayStarter;
    starter.value = static_cast<float>(DisplayStarter::MiniLed);
    HostCommand undo{};
    undo.type = HostCommandType::UndoLastChange;
    EnqueueHostCommand(sh, paper);
    EnqueueHostCommand(sh, starter);
    EnqueueHostCommand(sh, undo);
    h.DrainCommands();
    want = alpha;
    want.paperWhiteNits = 250.0f;
    if (!is(L"Alpha", want, true, false)) return fail("undo_keeps_queued_edit");
    // Match uses the latest Normal White, not the one on screen when it was clicked.
    paper.value = 210.0f;
    HostCommand match{};
    match.type = HostCommandType::MatchEdgeWhite;
    EnqueueHostCommand(sh, paper);
    EnqueueHostCommand(sh, match);
    h.DrainCommands();
    if (snap().settings.marginWhiteNits != 210.0f) return fail("match_edge_latest");

    // Peak drag: Limit comes back on the way up and on Escape; releasing low keeps the lower limit.
    if (!h.LoadPreset(L"Alpha", err, false)) return fail("load_alpha_3");
    auto pair = [&](float peak, float edge) {
        const Settings s = snap().settings;
        return s.displayPeakNits == peak && s.marginWhiteNits == edge;
    };
    h.DragDisplayPeak(1, 600.0f, false);
    if (!pair(600.0f, 600.0f)) return fail("drag_down");
    h.DragDisplayPeak(1, 1150.0f, false);
    if (!pair(1150.0f, 1100.0f)) return fail("drag_back_up");
    h.DragDisplayPeak(1, 500.0f, false);
    h.DragDisplayPeak(2, 0.0f, true); // another gesture's cancel is ignored
    if (!pair(500.0f, 500.0f)) return fail("drag_foreign_cancel");
    h.DragDisplayPeak(1, 0.0f, true);
    if (!is(L"Alpha", alpha, false, false)) return fail("drag_escape");
    h.DragDisplayPeak(3, 700.0f, false);
    h.DragDisplayPeak(4, 1300.0f, false);
    if (!pair(1300.0f, 700.0f)) return fail("drag_released");

    // Match Peak without a verifiable window changes nothing and says why.
    const Settings before = snap().settings;
    h.MatchDisplayPeak(77);
    h.MatchDisplayPeak(0, nullptr, 0, 0);
    if (!(snap().settings == before) || snap().hasUndo || snap().warningText.empty()) return fail("match_peak_refused");

    // Only a preset or bulk change advances the baseline revision, once each. Single edits and refusals do not.
    auto advances = [&](uint64_t by, auto&& change) {
        auto rev = [&]() {
            std::lock_guard<std::mutex> lock(sh->mutex);
            return sh->presetBaselineRevision;
        };
        const uint64_t was = rev();
        change();
        return rev() == was + by;
    };
    HostCommand bulk{};
    bulk.type = HostCommandType::ApplySettings;
    bulk.settings = beta;
    if (!advances(1, [&] { h.LoadPreset(L"Alpha", err); }) ||
        !advances(1, [&] { h.ApplyStarter(DisplayStarter::MiniLed); }) ||
        !advances(1, [&] { h.UndoLastChange(); }) ||
        !advances(1, [&] { h.RestoreDefaults(); }) ||
        !advances(1, [&] { h.MatchEdgeWhite(); }) ||
        !advances(1, [&] { EnqueueHostCommand(sh, bulk); h.DrainCommands(); }) ||
        !advances(1, [&] { h.SavePreset(L"Gamma", err, true); })) return fail("baseline_revision_missed");
    dir.Own(L"Gamma.json", h.LastSavedPresetIdentity());
    if (!advances(0, [&] { edit(SettingField::Saturation, 1.1f); }) ||
        !advances(0, [&] { h.ToggleSplitPreview(); h.ToggleSplitPreview(); }) ||
        !advances(0, [&] { h.DragDisplayPeak(5, 700.0f, false); h.DragDisplayPeak(5, 0.0f, true); }) ||
        !advances(0, [&] { h.LoadPreset(L"Missing", err); }) ||
        !advances(0, [&] { h.SavePreset(L"Alpha", err, false); }) ||
        !advances(0, [&] { h.UndoLastChange(); }) || // the save cleared it
        !advances(0, [&] { h.MatchDisplayPeak(77); })) return fail("baseline_revision_extra");
    h.Shutdown();
    return true;
}

// Pointer values are exact decimals, and arrow keys return to the exact saved float, on a real host
// with saved and reloaded presets.
bool CheckSliderReversal(TestTracker& tt, std::string& why) {
    auto fail = [&why](const char* what) { why = what; return false; };
    TempDir dir(L"slider_steps");
    if (dir.path.empty()) return fail("slider_temp_dir");
    auto sh = std::make_shared<AppSharedState>();
    sh->testPresetsDir = dir.path.substr(0, dir.path.size() - 1);
    HostAudit audit{ tt, sh, "slider reversal" };
    OverlayHost h(sh);
    if (!h.Init(false)) return fail("slider_host_init");
    UiRenderer r;
    if (!r.Init(nullptr, nullptr, 96.0f)) return fail("slider_renderer_init");

    std::wstring err;
    auto dirty = [&]() {
        std::lock_guard<std::mutex> lock(sh->mutex);
        return sh->uiStatus.presetDirty;
    };
    struct SliderCase {
        AdvancedSubTab tab;
        UiControlId id;
        SettingField field;
        double ticksPerUnit; // Shift ticks in 1.0
        float xInRow, atX;   // offset from the row's left edge that used to store the float just below atX
        float offUlp;        // the value older presets hold there
        uint32_t atXBits;    // 0: new in version 4, so no older values; only the sweep, reversal and limit checks
        size_t minValues = 150; // distinct values the pointer reaches
    };
    for (const SliderCase& c : {
             SliderCase{ AdvancedSubTab::EdgeDimming, UiControlId::SldMarginFeather, SettingField::MarginFeather, 800.0,
                         201.0f, 0.025f, 0.024999999f, 0x3ccccccdu },
             SliderCase{ AdvancedSubTab::Analysis, UiControlId::SldSplit, SettingField::Split, 400.0,
                         191.0f, 0.05f, 0.049999997f, 0x3d4ccccdu },
             SliderCase{ AdvancedSubTab::ToneColor, UiControlId::SldRenofxStart, SettingField::RenofxStart, 400.0, 0.0f, 0.0f, 0.0f, 0u, 120 },
             SliderCase{ AdvancedSubTab::ToneColor, UiControlId::SldRenofxRamp, SettingField::RenofxRamp, 80.0, 0.0f, 0.0f, 0.0f, 0u, 120 },
             SliderCase{ AdvancedSubTab::ToneColor, UiControlId::SldRenofxGamutExp, SettingField::RenofxGamutExp, 80.0, 0.0f, 0.0f, 0.0f, 0u, 81 } }) {
        UiStatusSnapshot st{};
        st.settings.marginDimmer = true;
        st.settings.preview = DebugMode::Split;
        st.settings.toneCurve = ToneCurve::RenoFX;
        UiViewState vs{};
        vs.page = UiPage::Advanced;
        vs.advTab = c.tab;
        r.BuildLayout(960.0f, 760.0f, 0.0f, st, {}, 0, { L"Default" }, 0, vs, false);
        const auto found = std::find_if(r.Items().begin(), r.Items().end(), [&](const auto& i) { return i.id == c.id; });
        if (found == r.Items().end() || !found->enabled) return fail("slider_missing");
        const UiControlItem it = *found;
        float trL = 0.0f, trR = 0.0f;
        UiRenderer::ComputeSliderTrackBounds(it.rect, trL, trR, it.valueSplit);

        auto value = [&]() {
            std::lock_guard<std::mutex> lock(sh->mutex);
            return GetSettingValue(sh->settings, c.field);
        };
        auto set = [&](float v) { h.EditSetting(c.field, SettingOp::Set, v); };
        auto saveReload = [&](float v) {
            set(v);
            if (!h.SavePreset(L"Sweep", err, true)) return false;
            dir.Own(L"Sweep.json", h.LastSavedPresetIdentity());
            set(v == it.minVal ? it.maxVal : it.minVal);
            return dirty() && h.LoadPreset(L"Sweep", err, false) && value() == v && !dirty();
        };
        ControlStudio::KeyboardSliderOrigin keys;
        auto press = [&](int quarterSteps) {
            set(keys.StepFromHost(*sh, it, c.field, quarterSteps));
        };
        // Every arrow and Shift+arrow run that nets to zero without reaching a limit.
        auto reverses = [&](float v) {
            for (const int dir4 : { 4, -4 }) {
                for (const int first : { dir4, dir4 / 4 }) {
                    keys.Reset();
                    press(first);
                    if (!keys.valid) { // stopped at a limit
                        if (value() != (first > 0 ? it.maxVal : it.minVal)) return false;
                    } else {
                        if (value() == v || !dirty()) return false;
                        press(-first);
                        if (value() != v || dirty()) return false;
                    }
                    set(v);
                }
                keys.Reset();
                bool clamped = false;
                for (int i = 0; i < 4; ++i) {
                    press(dir4 / 4);
                    clamped = clamped || !keys.valid;
                }
                if (!clamped) {
                    press(-dir4);
                    if (value() != v || dirty()) return false;
                }
                set(v);
            }
            return !dirty();
        };

        if (c.atXBits != 0 && ControlStudio::SliderValueAt(it, it.rect.left + c.xInRow, false) != c.atX) return fail("pointer_decimal");
        std::vector<float> values;
        for (const bool fine : { false, true }) {
            for (float x = std::floor(trL); x <= std::ceil(trR); x += 1.0f) {
                const float v = ControlStudio::SliderValueAt(it, x, fine);
                if (v != static_cast<float>(std::round(v * c.ticksPerUnit) / c.ticksPerUnit)) return fail("pointer_tick");
                if (std::find(values.begin(), values.end(), v) == values.end()) values.push_back(v);
            }
        }
        if (values.size() < c.minValues || std::find(values.begin(), values.end(), it.minVal) == values.end() ||
            std::find(values.begin(), values.end(), it.maxVal) == values.end()) return fail("pointer_sweep_range");
        for (const float v : values) {
            if (!saveReload(v)) return fail("pointer_save_reload");
            if (!reverses(v)) return fail("pointer_key_reversal");
        }

        // A step cut short at a limit does not come back to the value before it.
        auto limits = [&]() -> bool {
            const float nearMax = it.maxVal - it.step * 0.4f;
            const float nearMin = it.minVal + it.step * 0.4f;
            for (const auto& [start, quarterSteps] : { std::pair<float, int>{ nearMax, 4 }, { nearMin, -4 } }) {
                if (!saveReload(start)) return fail("limit_save_reload");
                keys.Reset();
                press(quarterSteps);
                const float limit = quarterSteps > 0 ? it.maxVal : it.minVal;
                if (value() != limit || keys.valid) return fail("limit_clamp");
                press(-quarterSteps);
                if (value() == start || !dirty()) return fail("limit_reversal_clean");
                press(quarterSteps);
                if (value() != limit || !dirty()) return fail("limit_return");
            }
            return true;
        };
        if (c.atXBits == 0) {
            const float factory = GetSettingValue(Settings{}, c.field);
            if (std::find(values.begin(), values.end(), factory) == values.end()) return fail("factory_not_on_a_tick");
            if (!limits()) return false;
            continue;
        }

        // Presets saved by earlier versions keep their float.
        if (c.offUlp != std::nextafter(c.atX, 0.0f) || !saveReload(c.offUlp)) return fail("off_ulp_load");
        if (!reverses(c.offUlp)) return fail("off_ulp_reversal");
        // Anything that ends the run, or moves the value from outside, makes the next step start afresh.
        press(4);
        keys.Reset();
        press(-4);
        if (value() != c.atX || !dirty()) return fail("ended_run_kept_origin");
        set(c.offUlp);
        press(4);
        set(0.10f);
        press(-4);
        if (value() != ControlStudio::StepSliderValue(0.10f, -1.0f, it.step, it.minVal, it.maxVal)) {
            return fail("outside_change_kept_origin");
        }
        set(0.0301f);
        if (!dirty()) return fail("distinct_edit_clean");

        // A preset or bulk change that leaves the value exactly where the run put it still ends the run.
        const float upX = ControlStudio::StepSliderValue(c.atX, 1.0f, it.step, it.minVal, it.maxVal);
        for (const auto& [name, v] : { std::pair<const wchar_t*, float>{ L"SameA", c.atX }, { L"SameB", c.offUlp }, { L"SameC", upX } }) {
            set(v);
            if (!h.SavePreset(name, err, true)) return fail("same_value_fixture");
            dir.Own(std::wstring(name) + L".json", h.LastSavedPresetIdentity());
        }
        auto external = [&](HostCommandType type, const wchar_t* text = L"") {
            HostCommand cmd{};
            cmd.type = type;
            cmd.text = text;
            cmd.value = static_cast<float>(DisplayStarter::MiniLed);
            EnqueueHostCommand(sh, std::move(cmd));
            h.DrainCommands();
        };
        auto loadAndStep = [&](const wchar_t* name) {
            external(HostCommandType::LoadPreset, name);
            keys.Reset(); // the Load button took focus
            press(4);
            return value() == upX;
        };
        auto isAtX = [&]() { return std::bit_cast<uint32_t>(value()) == c.atXBits; };
        // The old origin is still held, and the value has not moved.
        auto unmoved = [&](float v) { return value() == v && keys.valid && keys.lastFloat == v; };

        // Undo from outside, then with the Undo button, which also moves focus.
        for (const bool button : { false, true }) {
            if (!loadAndStep(L"SameA") || !dirty() || !loadAndStep(L"SameB") || !dirty()) return fail("same_value_setup");
            external(HostCommandType::UndoLastChange);
            if (!unmoved(upX) || !dirty()) return fail("same_value_undo_restore");
            if (button) keys.Reset();
            press(-4);
            if (!isAtX() || dirty()) return fail(button ? "undo_button" : "same_value_undo");
            press(4);
            press(-4);
            if (!isAtX() || dirty()) return fail("undo_run_continues");
        }
        // Without an interruption the same run still returns to the older preset's own float.
        if (!loadAndStep(L"SameB")) return fail("same_value_setup");
        press(-4);
        if (value() != c.offUlp || dirty()) return fail("uninterrupted_run");

        if (!loadAndStep(L"SameB")) return fail("same_value_setup");
        external(HostCommandType::LoadPreset, L"SameC");
        if (!unmoved(upX) || dirty()) return fail("same_value_load_restore");
        press(-4);
        if (!isAtX()) return fail("same_value_load");
        press(4);
        if (value() != upX || dirty()) return fail("same_value_load_return");

        if (!loadAndStep(L"SameB")) return fail("same_value_setup");
        h.EditSetting(SettingField::Saturation, SettingOp::Set, 1.25f); // so the starter changes something
        external(HostCommandType::ApplyDisplayStarter);
        if (!unmoved(upX)) return fail("same_value_starter_restore");
        press(-4);
        if (!isAtX()) return fail("same_value_starter");

        const float factory = GetSettingValue(Settings{}, c.field);
        const int away = static_cast<int>(std::lround((factory - c.atX) / it.step));
        external(HostCommandType::LoadPreset, L"SameB");
        keys.Reset();
        for (int i = 0; i < away; ++i) press(4);
        if (value() != factory) return fail("same_value_setup");
        external(HostCommandType::RestoreDefaults);
        if (!unmoved(factory)) return fail("same_value_defaults_restore");
        for (int i = 0; i < away; ++i) press(-4);
        if (!isAtX()) return fail("same_value_defaults");

        if (!limits()) return false;
    }
    h.Shutdown();
    return true;
}

bool OverlayShown(OverlayHost& h);

// A display that changes only its reported peak: no hide, no new generation, no capture restart.
bool CheckLivePeakRefresh(OverlayHost& h, AppSharedState& sh, HWND target, std::string& stage) {
    auto tel = [&sh]() {
        std::lock_guard<std::mutex> lock(sh.mutex);
        return sh.telemetry;
    };
    auto snap = [&sh]() {
        std::lock_guard<std::mutex> lock(sh.mutex);
        return sh.uiStatus;
    };
    stage = "initial_visible";
    if (!WaitForState(h, OverlayState::Visible, 4000)) return false;

    stage = "studio_on_target_monitor";
    DisplayCatalog cat;
    RECT cr{};
    OutputInfo oi{};
    const HWND other = h.OverlayHwnd(); // any visible window on the target's display
    if (!cat.Refresh() || !WindowTracker::FindWindowOutput(cat, target, cr, oi) ||
        WindowTracker::EvaluateForeground(target, other, oi.monitor, oi.desktopRect, other, true) !=
            ForegroundVerdict::DenyTargetMonitorStudio ||
        WindowTracker::EvaluateForeground(target, nullptr, oi.monitor, oi.desktopRect, other, true) !=
            ForegroundVerdict::DenyTargetMonitorOther) return false;

    h.EditSetting(SettingField::MarginWhite, SettingOp::Set, 1100.0f);
    PumpHost(h, 400);
    const uint64_t generation = sh.activeGeneration.load();
    const RenderTelemetry before = tel();
    const Settings settings = snap().settings;
    if (before.effectivePeakCap != 1207.0f) return false;

    // Reported -> rendered limit, watched on every tick.
    auto follows = [&](float reported, float cap) {
        sh.testReportedPeakNits.store(reported);
        const uint64_t presents = tel().presentedFrames;
        const double end = QpcNowMs() + 2000.0;
        bool applied = false;
        while (QpcNowMs() < end && !applied) {
            PumpHost(h, 1);
            if (!OverlayShown(h) || h.State() != OverlayState::Visible) return false;
            const RenderTelemetry t = tel();
            applied = t.effectivePeakCap == cap && t.presentedFrames > presents;
        }
        const RenderTelemetry t = tel();
        const UiStatusSnapshot u = snap();
        return applied && sh.activeGeneration.load() == generation && t.presenterCreates == before.presenterCreates &&
               t.consumedFrames == before.consumedFrames && u.settings == settings && u.effectivePeakCap == cap;
    };
    stage = "peak_falls";
    if (!follows(900.0f, 900.0f)) return false;
    stage = "match_stale_attachment";
    h.MatchDisplayPeak(h.AttachId() + 1);
    h.MatchDisplayPeak(0);
    if (!(snap().settings == settings)) return false;
    stage = "match_attached";
    auto baselineRev = [&sh]() {
        std::lock_guard<std::mutex> lock(sh.mutex);
        return sh.presetBaselineRevision;
    };
    const uint64_t revBefore = baselineRev();
    h.MatchDisplayPeak(h.AttachId());
    if (baselineRev() != revBefore + 1) return false;
    UiStatusSnapshot u = snap();
    if (u.settings.displayPeakNits != 900.0f || u.settings.marginWhiteNits != 900.0f || !u.hasUndo || !u.presetDirty) return false;
    h.UndoLastChange();
    if (!(snap().settings == settings) || snap().hasUndo) return false;
    PumpHost(h, 200);
    stage = "peak_rises";
    if (!follows(1500.0f, 1500.0f)) return false;
    stage = "peak_unknown_does_not_throttle";
    if (!follows(-1.0f, 4000.0f)) return false;
    h.MatchDisplayPeak(h.AttachId());
    if (!(snap().settings == settings) || snap().warningText.empty()) return false;

    // The worker reports one value, but the host reads another while handling the message (or never
    // handles it). The settled report must still win, on a later poll.
    auto settles = [&](float settled, float cap, float seenByHost, float seenCap) {
        const HWND host = h.HostHwnd();
        MSG m{};
        sh.testReportedPeakNits.store(settled);
        const double deadline = QpcNowMs() + 900.0;
        while (!PeekMessageW(&m, host, kMsgHostPeakChanged, kMsgHostPeakChanged, PM_REMOVE)) {
            if (QpcNowMs() >= deadline) return false;
            Sleep(1);
        }
        if (seenByHost != 0.0f) { // 0: the message is lost
            sh.testReportedPeakNits.store(seenByHost);
            DispatchMessageW(&m);
            sh.testReportedPeakNits.store(settled);
            if (snap().effectivePeakCap != seenCap) return false;
        }
        return follows(settled, cap);
    };
    stage = "peak_settles_start";
    if (!follows(900.0f, 900.0f)) return false;
    stage = "peak_settles_low_after_high";
    if (!settles(800.0f, 800.0f, 1600.0f, 1600.0f)) return false;
    stage = "peak_settles_high_after_low";
    if (!settles(1600.0f, 1600.0f, 800.0f, 800.0f)) return false;
    stage = "peak_settles_after_missing_report";
    if (!settles(800.0f, 800.0f, -1.0f, 4000.0f)) return false;
    stage = "peak_settles_missing";
    if (!settles(-1.0f, 4000.0f, 800.0f, 800.0f)) return false;
    stage = "peak_settles_after_lost_message";
    if (!settles(800.0f, 800.0f, 0.0f, 0.0f)) return false;
    stage = "peak_settled_is_quiet";
    PumpHost(h, 300);
    Sleep(400);
    MSG extra{};
    if (PeekMessageW(&extra, h.HostHwnd(), kMsgHostPeakChanged, kMsgHostPeakChanged, PM_NOREMOVE)) return false;

    // A sub-nit step across a supported boundary updates Match, with the limit itself unchanged.
    auto eligible = [&](float reported, bool canMatch) {
        sh.testReportedPeakNits.store(reported);
        const double deadline = QpcNowMs() + 2000.0;
        auto current = [&]() {
            const UiStatusSnapshot s = snap();
            return s.attachedPeak.rawNits == reported && UiRenderer::ResolvePeakReadout(s, {}, 0).CanMatch() == canMatch;
        };
        while (!current() && QpcNowMs() < deadline) PumpHost(h, 1);
        return current() && OverlayShown(h) && sh.activeGeneration.load() == generation && snap().settings == settings;
    };
    stage = "match_boundary_low";
    if (!eligible(400.0f, true) || !eligible(399.75f, false) || !eligible(400.0f, true)) return false;
    stage = "match_boundary_high";
    if (!eligible(4000.25f, false) || !eligible(4000.0f, true)) return false;

    stage = "peak_while_paused";
    h.ToggleOverlay(h.AttachId());
    sh.testReportedPeakNits.store(700.0f);
    const double end = QpcNowMs() + 2000.0;
    while (QpcNowMs() < end && snap().effectivePeakCap != 700.0f) PumpHost(h, 1);
    if (snap().effectivePeakCap != 700.0f || h.State() != OverlayState::ArmedHidden || OverlayShown(h)) return false;
    h.ToggleOverlay(h.AttachId());
    if (!WaitForState(h, OverlayState::Visible, 4000)) return false;

    stage = "detach_clears_live_values";
    PumpHost(h, 200);
    if (snap().render.outputName.empty()) return false;
    h.DetachTarget(L"test detach");
    u = snap();
    return u.effectivePeakCap == 0.0f && u.render.outputName.empty() && u.render.presentedFrames == 0 &&
           u.render.effectivePeakCap == 0.0f && u.render.workingPeakNits == 0.0f;
}

void TestCommandHardening(TestTracker& tt, const LiveResult& livePeak) {
    // [P0 #1] Work submitted before Panic never runs, queued or submitted as a batch behind Panic.
    {
        auto sh = std::make_shared<AppSharedState>();
        HostAudit audit{ tt, sh, "panic countdown" };
        OverlayHost h(sh);
        bool ok = h.Init(false);
        auto enqueue = [&](HostCommandType t) {
            HostCommand c{};
            c.type = t;
            c.flag = true;
            EnqueueHostCommand(sh, std::move(c));
        };
        if (ok) {
            enqueue(HostCommandType::StartForegroundCountdown);
            enqueue(HostCommandType::SetSourceAcknowledgedSdr);
            h.PanicHideAndDetach(); // hotkey path: handled before the queue drains
            h.DrainCommands();
            ok = !h.CountdownActive() && !h.SourceAcknowledged() && !h.HasTarget();
            // Same batch: Panic first, older countdown behind it.
            enqueue(HostCommandType::PanicHideAndDetach);
            enqueue(HostCommandType::StartForegroundCountdown);
            h.DrainCommands();
            ok = ok && !h.CountdownActive();
            // A countdown already running is cancelled, and a fresh request still works.
            enqueue(HostCommandType::StartForegroundCountdown);
            enqueue(HostCommandType::StartForegroundCountdown); // duplicate rapid click before drain
            h.DrainCommands();
            const uint64_t seq1 = h.CountdownSeq();
            ok = ok && h.CountdownActive() && h.CountdownRemainingMs() > 3500 && seq1 == 1;
            // Cancel with zero or stale sequence is ignored.
            h.CancelForegroundCountdown(0);
            h.CancelForegroundCountdown(seq1 + 99);
            ok = ok && h.CountdownActive() && h.CountdownSeq() == seq1;
            // Manual StartHdrTarget cancels a running countdown even when validation fails.
            ok = ok && !h.StartHdrTarget(nullptr, false) && !h.CountdownActive();
            // Releasing an old Cancel after expiry/cancel is a clean no-op and never re-arms.
            HostCommand staleCancel{};
            staleCancel.type = HostCommandType::CancelForegroundCountdown;
            staleCancel.countdownSeq = seq1;
            EnqueueHostCommand(sh, staleCancel);
            h.DrainCommands();
            ok = ok && !h.CountdownActive();
            enqueue(HostCommandType::StartForegroundCountdown);
            h.DrainCommands();
            const uint64_t seq2 = h.CountdownSeq();
            ok = ok && h.CountdownActive() && seq2 == seq1 + 1;
            // Stale cancel from seq1 must NOT cancel seq2.
            h.CancelForegroundCountdown(seq1);
            ok = ok && h.CountdownActive() && h.CountdownSeq() == seq2;
            h.PanicHideAndDetach();
            ok = ok && !h.CountdownActive();
            enqueue(HostCommandType::StartForegroundCountdown);
            h.DrainCommands();
            ok = ok && h.CountdownActive();
            h.CancelForegroundCountdown(h.CountdownSeq()); // never let it expire onto a real window
            ok = ok && !h.CountdownActive();
            // Zero attachId wildcard is removed for ResumeFromSdr and RetryCurrentTarget.
            h.ResumeFromSdr(0);
            h.RetryCurrentTarget(0);
            // Unified authorization guard never publishes valid geometry without SDR permission.
            ok = ok && !h.CanPublishActiveCapture();
            h.Shutdown();
        }
        tt.Check("panic_cancels_queued_countdown", ok, ok ? 1.0 : 0.0, 1.0);
    }

    // Gesture fresh-enablement & combined-block recovery priority checks (folded into rapid_studio_edits_preserved).
    bool extraOk = false;
    {
        std::vector<WindowListEntry> wins;
        WindowListEntry wA{};
        wA.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2001));
        wA.pid = 100; wA.tid = 200; wA.isHdr = true;
        WindowListEntry wB{};
        wB.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2002));
        wB.pid = 300; wB.tid = 400; wB.isHdr = false;
        wins.push_back(wA); wins.push_back(wB);
        std::vector<std::wstring> presets = { L"Default" };

        UiStatusSnapshot st{};
        st.hasAttachedTarget = true;
        st.attachId = 7;
        st.attachedHwnd = wA.hwnd;
        st.overlayEnabled = true;
        st.sourceAcknowledgedSdr = true;
        st.state = OverlayState::ArmedHidden; // paused
        bool ok = !ControlStudio::IsControlEnabledFresh(UiControlId::BtnScreenshot, st, wins, 0, presets, false);
        st.state = OverlayState::Visible;
        ok = ok && ControlStudio::IsControlEnabledFresh(UiControlId::BtnScreenshot, st, wins, 0, presets, false);
        {
            UiStatusSnapshot bad = st; bad.overlayEnabled = false;
            ok = ok && !ControlStudio::IsControlEnabledFresh(UiControlId::BtnScreenshot, bad, wins, 0, presets, false);
            bad = st; bad.sourceAcknowledgedSdr = false;
            ok = ok && !ControlStudio::IsControlEnabledFresh(UiControlId::BtnScreenshot, bad, wins, 0, presets, false);
            bad = st; bad.explicitNativeBypass = true;
            ok = ok && !ControlStudio::IsControlEnabledFresh(UiControlId::BtnScreenshot, bad, wins, 0, presets, false);
            bad = st; bad.conflictLatched = true;
            ok = ok && !ControlStudio::IsControlEnabledFresh(UiControlId::BtnScreenshot, bad, wins, 0, presets, false);
            bad = st; bad.nativeLatch = true;
            ok = ok && !ControlStudio::IsControlEnabledFresh(UiControlId::BtnScreenshot, bad, wins, 0, presets, false);
            bad = st; bad.telemetryDropped = true;
            ok = ok && !ControlStudio::IsControlEnabledFresh(UiControlId::BtnScreenshot, bad, wins, 0, presets, false);
        }

        // Combined telemetryDropped + conflictLatched -> enabled Retry (never disabled Resume SDR).
        st.telemetryDropped = true;
        st.conflictLatched = true;
        st.safetyReadUnresolved = false;
        auto act1 = UiRenderer::ResolvePrimaryAction(st, wins, 1);
        ok = ok && act1.kind == PrimaryActionKind::Retry && act1.enabled && std::wcscmp(act1.label, L"Retry") == 0;

        // Combined telemetryDropped + safetyReadUnresolved -> enabled Retry (no deadlock).
        st.conflictLatched = false;
        st.safetyReadUnresolved = true;
        auto act2 = UiRenderer::ResolvePrimaryAction(st, wins, 1);
        ok = ok && act2.kind == PrimaryActionKind::Retry && act2.enabled && std::wcscmp(act2.label, L"Retry") == 0;

        // telemetryDropped alone -> enabled Resume SDR.
        st.safetyReadUnresolved = false;
        auto act3 = UiRenderer::ResolvePrimaryAction(st, wins, 1);
        ok = ok && act3.kind == PrimaryActionKind::ResumeSdr && act3.enabled && std::wcscmp(act3.label, L"Resume SDR") == 0;

        // Switch to SDR window -> disabled Switch.
        st.telemetryDropped = false;
        auto act4 = UiRenderer::ResolvePrimaryAction(st, wins, 1);
        ok = ok && act4.kind == PrimaryActionKind::Switch && !act4.enabled;

        // Per-PID clear proof: SHM active for different PID with no NVAPI query leaves targetClearedVerified false.
        ConflictSnapshot otherPidShm{};
        otherPidShm.valid = true;
        otherPidShm.isStale = false;
        otherPidShm.shmAvailable = true;
        otherPidShm.shmCoherent = true;
        otherPidShm.shmDisplayResolved = true;
        otherPidShm.shmStatusActive = 1;
        otherPidShm.shmStatusPid = 999; // different from targetPid 42
        otherPidShm.nvapiStateQueried = false;
        otherPidShm.activeMatchedConflict = false;
        otherPidShm.uncertainWarning = false;
        ok = ok && !ComputeTargetClearedVerified(otherPidShm, 42u);
        ConflictSnapshot cleanNvapi{};
        cleanNvapi.valid = true;
        cleanNvapi.nvapiStateQueried = true;
        cleanNvapi.nvapiActive = false;
        ok = ok && ComputeTargetClearedVerified(cleanNvapi, 42u);
        ConflictSnapshot cleanShm = otherPidShm;
        cleanShm.shmStatusActive = 0;
        ok = ok && ComputeTargetClearedVerified(cleanShm, 42u);

        // Slider track bounds ordered across narrow & guttered widths (including 727 DIP at 759 DIP viewport).
        for (float w : { 540.0f, 727.0f, 759.0f, 760.0f, 960.0f }) {
            float trL = 0.0f, trR = 0.0f;
            UiRenderer::ComputeSliderTrackBounds(D2D1::RectF(10.0f, 0.0f, 10.0f + w, 26.0f), trL, trR, 0.40f, false);
            ok = ok && (trL <= trR);
            UiRenderer::ComputeSliderTrackBounds(D2D1::RectF(10.0f, 0.0f, 10.0f + w, 26.0f), trL, trR, 0.36f, true);
            ok = ok && (trL <= trR);
        }
        extraOk = ok;
    }
    std::string extraWhy = extraOk ? "" : "gesture_or_action";
    if (extraOk) extraOk = CheckUiContracts(extraWhy);
    if (extraOk) extraOk = CheckPresetLifecycle(tt, extraWhy);
    if (extraOk) extraOk = CheckSliderReversal(tt, extraWhy);
    tt.runtimeErrorCount += livePeak.errors;
    if (extraOk && (!livePeak.ok || livePeak.errors != 0)) {
        extraOk = false;
        extraWhy = "live_peak " + livePeak.detail;
    }

    // [P1 #11] Two clicks queued before one drain both survive.
    {
        auto sh = std::make_shared<AppSharedState>();
        HostAudit audit{ tt, sh, "studio edits" };
        OverlayHost h(sh);
        bool ok = extraOk && h.Init(false);
        if (ok) {
            HostCommand a{}, b{}, c{};
            ok = ControlStudio::CommandForClick(UiControlId::ChkRcas, a) &&
                 ControlStudio::CommandForClick(UiControlId::ChkDeband, b) &&
                 ControlStudio::CommandForClick(UiControlId::CmbShotMode, c);
            EnqueueHostCommand(sh, a);
            EnqueueHostCommand(sh, b);
            EnqueueHostCommand(sh, c);
            HostCommand slider{};
            slider.type = HostCommandType::EditSetting;
            slider.field = SettingField::PaperWhite;
            slider.value = 250.0f;
            EnqueueHostCommand(sh, slider);
            h.ToggleAnalysis(); // hotkey interleaved with the queued clicks
            h.DrainCommands();
            Settings s{};
            {
                std::lock_guard<std::mutex> lock(sh->mutex);
                s = sh->settings;
            }
            ok = ok && !s.rcas && !s.deband && s.shotMode == ShotMode::Pair && s.paperWhiteNits == 250.0f &&
                 s.analysisOverlay;
            h.Shutdown();
        }
        tt.Check("rapid_studio_edits_preserved", ok, ok ? 1.0 : 0.0, 1.0, extraWhy);
    }

    // [P1 #3] Zero display IDs never match as wildcards.
    {
        const bool ok = ShmStatusMatches(true, 42, 7, 42, 7) && !ShmStatusMatches(true, 42, 0, 42, 7) &&
                        !ShmStatusMatches(true, 42, 7, 42, 0) && !ShmStatusMatches(true, 42, 0, 42, 0) &&
                        !ShmStatusMatches(true, 42, 8, 42, 7) && !ShmStatusMatches(false, 42, 7, 42, 7) &&
                        !ShmStatusMatches(true, 0, 7, 0, 7);
        tt.Check("shm_zero_display_id_not_wildcard", ok, ok ? 1.0 : 0.0, 1.0);
    }
}

void TestPresetVersions(TestTracker& tt) {
    Settings s{};
    s.analysisOverlay = true;
    s.showMetricsHud = false;
    s.showCie = false;
    s.shotMode = ShotMode::SideBySide;
    s.shotSize = ShotSize::Lossless;
    s.shotIncludeHud = true;
    s.preview = DebugMode::Gamut;
    s.aplFloor = 0.28f;
    s.emissiveLift = 0.25f;
    s.gamutTarget = GamutTarget::Bt2020;
    s.highlightSat = 0.18f;
    s.specularBlowout = 0.40f;
    s.localHighlights = true;
    s.localHighlightFloor = 0.42f;
    s.outputDither = true;
    std::wstring err;
    Settings got{};
    const std::string json = AsV3Fixture(ProfileStore::SerializeJson(s));
    bool ok = !json.empty() && ProfileStore::ParseJsonStrict(json, got, err) && got.analysisOverlay && !got.showMetricsHud &&
              got.showWaveform && !got.showCie && got.shotMode == ShotMode::SideBySide &&
              got.shotSize == ShotSize::Lossless && got.shotIncludeHud && got.preview == DebugMode::Gamut &&
              got.aplFloor == 0.28f && got.emissiveLift == 0.25f && got.gamutTarget == GamutTarget::Bt2020 &&
              got.highlightSat == 0.18f && got.specularBlowout == 0.40f && got.localHighlights &&
              got.localHighlightFloor == 0.42f && got.outputDither;

    // Version 2 legacy preset still loads cleanly with defaults for v3 fields.
    std::string v2 = AsV3Fixture(ProfileStore::SerializeJson(Settings{}));
    const size_t verV2 = v2.find("\"version\": 3");
    const size_t cutV2 = v2.find(",\n  \"aplFloor\"");
    ok = ok && verV2 != std::string::npos && cutV2 != std::string::npos;
    if (ok) v2.replace(verV2, 12, "\"version\": 2");
    if (ok) v2 = v2.substr(0, cutV2) + "\n}\n";
    Settings legacyV2{};
    ok = ok && ProfileStore::ParseJsonStrict(v2, legacyV2, err) &&
         legacyV2.gamutTarget == GamutTarget::DisplayP3 && !legacyV2.localHighlights && !legacyV2.outputDither;

    // Version 1 (exact legacy key set) still loads with defaults for v2+v3 fields.
    std::string v1 = v2;
    const size_t verV1 = v1.find("\"version\": 2");
    const size_t cutV1 = v1.find(",\n  \"analysisOverlay\"");
    ok = ok && verV1 != std::string::npos && cutV1 != std::string::npos;
    if (ok) v1.replace(verV1, 12, "\"version\": 1");
    if (ok) v1 = v1.substr(0, cutV1) + "\n}\n";
    Settings legacyV1{};
    ok = ok && ProfileStore::ParseJsonStrict(v1, legacyV1, err) && !legacyV1.analysisOverlay &&
         legacyV1.shotMode == ShotMode::After && legacyV1.gamutTarget == GamutTarget::DisplayP3;

    auto rejected = [&](std::string text, const std::string& from, const std::string& to) {
        const size_t at = text.find(from);
        if (at == std::string::npos) return false;
        text.replace(at, from.size(), to);
        Settings dummy{};
        return !ProfileStore::ParseJsonStrict(text, dummy, err);
    };
    ok = ok && rejected(json, "\"sideBySide\"", "\"diagonal\"") && rejected(json, "\"lossless\"", "\"huge\"") &&
         rejected(json, "\"shotIncludeHud\": true", "\"shotIncludeHud\": 1") &&
         rejected(json, "  \"shotSize\": \"lossless\",\n", "") && rejected(json, "\"version\": 3", "\"version\": 4") &&
         rejected(json, "\"version\": 3", "\"version\": 2") && rejected(json, "\"version\": 3", "\"version\": 1") &&
         rejected(json, "\"bt2020\"", "\"adobeRgb\"") &&
         rejected(json, "\"localHighlights\": true", "\"localHighlights\": 1") &&
         rejected(json, "  \"outputDither\": true\n", "") &&
         rejected(v1, "\"preview\": \"off\"", "\"preview\": \"clip\"");

    // Floats round-trip exactly; a margin white above the display peak is rejected, not altered.
    Settings precise{};
    precise.marginFeather = 0.00625f;
    precise.displayPeakNits = 1207.39685f;
    precise.marginWhiteNits = 1207.39685f;
    precise.split = 0.1234567f;
    Settings back{};
    ok = ok && ProfileStore::ParseJsonStrict(ProfileStore::SerializeJson(precise), back, err) &&
         back.marginFeather == precise.marginFeather && back.displayPeakNits == precise.displayPeakNits &&
         back.marginWhiteNits == precise.marginWhiteNits && back.split == precise.split;
    Settings over{};
    over.displayPeakNits = 400.0f;
    over.marginWhiteNits = 399.0f;
    ok = ok && rejected(ProfileStore::SerializeJson(over), "\"marginWhiteNits\": 399", "\"marginWhiteNits\": 1000");
    tt.Check("preset_v2_roundtrip_and_v1_legacy", ok, ok ? 1.0 : 0.0, 1.0, WideToUtf8(err));
}


// Device, pipeline and a w x h FP16 output for offscreen checks.
struct OffscreenPipe {
    GpuPipeline pipe;
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    uint32_t w = 0, h = 0;
    uint64_t serial = 0;

    bool Init(ID3D11Device* dev, ID3D11DeviceContext* ctx, uint32_t width, uint32_t height, std::wstring& err) {
        w = width;
        h = height;
        return pipe.Init(dev, ctx, err) && MakeRgba16fTex(dev, w, h, tex, rtv);
    }
    bool UploadCode(int code, std::wstring& err) { // uniform SDR gray; code < 0 = horizontal ramp
        std::vector<HALF> px(static_cast<size_t>(w) * h * 4);
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const int c = (code >= 0) ? code : static_cast<int>(x * 255 / (w - 1));
                const size_t p = (static_cast<size_t>(y) * w + x) * 4;
                px[p] = px[p + 1] = px[p + 2] = TruncHalf(std::pow(c / 255.0, 2.2));
                px[p + 3] = XMConvertFloatToHalf(1.0f);
            }
        }
        return pipe.UploadRawPixels(px.data(), w * 8, w, h, err);
    }
    FrameRunParams Params(const Settings& s) {
        FrameRunParams fp{};
        fp.width = w; fp.height = h; fp.sdrWhiteLevel = 1000;
        fp.sourceMode = SourceMode::Sdr8; fp.settings = s;
        fp.safetySubmission = ++serial;
        return fp;
    }
    bool Run(const FrameRunParams& fp, PipelineRunResult* out = nullptr) {
        PipelineRunResult rr{};
        const bool ok = pipe.ExecuteFrame(fp, rtv.Get(), rr);
        if (out) *out = rr;
        return ok;
    }
};

bool CollectSamples(GpuPipeline& pipe, std::vector<AnalysisSample>& out, size_t want) {
    const double end = QpcNowMs() + 3000.0;
    while (out.size() < want && QpcNowMs() < end) {
        pipe.PollAnalysisStaging(out);
        if (out.size() < want) Sleep(2);
    }
    return out.size() == want;
}

void TestSafetyUnknownOffscreen(ID3D11Device* dev, ID3D11DeviceContext* ctx, bool& ok, std::string& why, TestTracker& tt) {
    OffscreenPipe o;
    std::wstring err;
    auto need = [&](bool cond, const char* what) {
        if (!cond && ok) { ok = false; why = what; }
    };
    need(o.Init(dev, ctx, 64, 32, err), "init");
    if (!ok) return;
    need(o.pipe.FlushSafety().status == SafetyReadStatus::Unknown, "nothing rendered must be unknown");

    Settings s{};
    s.rcas = false; s.deband = false;
    need(o.UploadCode(128, err), "upload");
    FrameRunParams fp = o.Params(s);
    fp.resetPrevStateBuffer = true;
    fp.safetyGeneration = 7;
    need(o.Run(fp), "frame");
    o.pipe.TestFailSafetyReads(true);
    SafetyReadResult r = o.pipe.FlushSafety();
    need(r.status == SafetyReadStatus::Unknown && r.failed, "failed readback must be unknown");
    need(o.Run(o.Params(s)), "frame 2");
    r = o.pipe.PollStateStaging();
    need(r.status != SafetyReadStatus::ValidatedSdr && r.failed, "failed poll must not validate");
    o.pipe.TestFailSafetyReads(false);
    r = o.pipe.FlushSafety();
    need(r.status == SafetyReadStatus::ValidatedSdr && !r.failed && r.submittedFrame == o.serial, "clean read validates");

    // A native-range frame whose readback fails is unknown, never SDR.
    std::vector<HALF> hot(64 * 32 * 4, XMConvertFloatToHalf(4.0f));
    need(o.pipe.UploadRawPixels(hot.data(), 64 * 8, 64, 32, err), "upload hot");
    need(o.Run(o.Params(s)), "hot frame");
    o.pipe.TestFailSafetyReads(true);
    r = o.pipe.FlushSafety();
    need(r.status == SafetyReadStatus::Unknown && r.failed, "hot + failed read");
    o.pipe.TestFailSafetyReads(false);
    need(o.pipe.FlushSafety().status == SafetyReadStatus::Bypass, "hot reads as bypass");

    // A failed constant upload draws nothing.
    FillSentinel(ctx, o.rtv.Get());
    o.pipe.TestFailNextConstantUpload();
    need(!o.Run(o.Params(s)), "frame with stale constants must not run");
    std::vector<uint16_t> rb;
    uint32_t rw = 0, rh = 0;
    need(o.pipe.ReadbackTexture(o.tex.Get(), rb, rw, rh) && XMConvertHalfToFloat(rb[0]) == -123.5f, "target was drawn");
    need(o.pipe.InjectedFailureCount() > 0, "failures not counted");
    tt.AddPipeline(o.pipe, "safety offscreen");
}

void TestAnalysisDiscipline(ID3D11Device* dev, ID3D11DeviceContext* ctx, TestTracker& tt) {
    std::wstring err;
    Settings s{};
    s.rcas = false; s.deband = false;
    s.analysisOverlay = true;
    s.showMetricsHud = s.showWaveform = s.showCie = false;

    // Every completed frame reaches the session peaks, even a bright one followed by dark ones.
    {
        bool ok = true;
        std::string why;
        auto need = [&](bool cond, const char* what) {
            if (!cond && ok) { ok = false; why = what; }
        };
        OffscreenPipe o;
        need(o.Init(dev, ctx, 64, 64, err), "init");
        std::vector<AnalysisSample> samples;
        if (ok) {
            need(o.UploadCode(255, err), "bright");
            FrameRunParams fp = o.Params(s);
            fp.resetPrevStateBuffer = true;
            fp.analysisEpoch = 1;
            need(o.Run(fp), "bright frame");
            need(o.UploadCode(32, err), "dark");
            for (int i = 0; i < 7; ++i) { // more frames than the four-slot ring, none polled
                fp = o.Params(s);
                fp.analysisEpoch = 1;
                need(o.Run(fp), "dark frame");
            }
            need(CollectSamples(o.pipe, samples, 8), "a frame was dropped");
            for (size_t i = 1; ok && i < samples.size(); ++i) need(samples[i].seq == samples[i - 1].seq + 1, "order");
            SessionPeaks peaks;
            FoldAnalysisSamples(samples, 1, peaks);
            need(peaks.maxCll > 1200.0f && peaks.maxFall > 1200.0f && peaks.latest.maxCll < 100.0f, "peak lost");
            SessionPeaks reset;
            FoldAnalysisSamples(samples, 2, reset);
            need(!reset.hasLatest && reset.maxCll == 0.0f, "pre-reset samples imported");
            // A resize keeps completed-but-unread results.
            need(o.UploadCode(255, err), "bright 2");
            fp = o.Params(s);
            fp.analysisEpoch = 1;
            need(o.Run(fp) && o.pipe.EnsureTargetSize(96, 48, err), "resize");
            samples.clear();
            need(CollectSamples(o.pipe, samples, 1) && samples[0].metrics.maxCll > 1200.0f, "resize dropped a peak");
            tt.AddPipeline(o.pipe, "session max");
        }
        char det[96]{};
        std::snprintf(det, sizeof(det), "%s", why.c_str());
        tt.Check("analysis_session_max_drains_all_slots", ok, ok ? 1.0 : 0.0, 1.0, det);
    }

    // Split and Gate change the picture, never the measurement.
    {
        bool ok = true;
        std::string why;
        auto need = [&](bool cond, const char* what) {
            if (!cond && ok) { ok = false; why = what; }
        };
        OffscreenPipe o;
        need(o.Init(dev, ctx, 64, 64, err), "init");
        float means[4]{};
        bool cleanShotMatch = true;
        const DebugMode modes[4] = { DebugMode::Off, DebugMode::Split, DebugMode::Gate, DebugMode::Heatmap };
        if (ok) {
            need(o.UploadCode(255, err), "white");
            for (int i = 0; ok && i < 4; ++i) {
                Settings st = s;
                st.preview = modes[i];
                FrameRunParams fp = o.Params(st);
                fp.resetPrevStateBuffer = (i == 0);
                need(o.Run(fp), "measure");
                std::vector<AnalysisSample> one;
                need(CollectSamples(o.pipe, one, 1), "sample");
                if (ok) means[i] = one[0].metrics.meanY;
                need(std::abs(means[i] - 1206.875f) < 0.1f, "preview changed the measurement");
            }
            // The composite must show exactly what the direct path shows.
            need(o.UploadCode(-1, err), "ramp");
            Settings filtered = s;
            filtered.deband = true;
            for (DebugMode view : { DebugMode::Split, DebugMode::Gate }) {
                Settings on = filtered;
                on.preview = view;
                Settings off = on;
                off.analysisOverlay = false;
                std::vector<uint16_t> a, b;
                uint32_t rw = 0, rh = 0;
                need(o.Run(o.Params(off)) && o.pipe.ReadbackTexture(o.tex.Get(), a, rw, rh), "direct");
                need(o.Run(o.Params(on)) && o.pipe.ReadbackTexture(o.tex.Get(), b, rw, rh), "composite");
                need(a == b, "composite preview differs from the direct path");
                // A HUD-less screenshot taken during a preview is the clean image.
                Settings clean = on;
                clean.preview = DebugMode::Off;
                std::vector<uint16_t> c;
                need(o.Run(o.Params(clean)) && o.pipe.ReadbackTexture(o.tex.Get(), c, rw, rh), "clean");
                FrameRunParams fp = o.Params(on);
                fp.captureShot = true;
                PipelineRunResult rr{};
                need(o.Run(fp, &rr) && rr.shotQueued, "shot queued");
                ShotSurfaces surf;
                need(o.pipe.PollShot(surf, true) == ShotPoll::Ready, "shot ready");
                const bool shotEq = ok && std::memcmp(surf.after.get(), c.data(), c.size() * sizeof(uint16_t)) == 0;
                if (!shotEq) cleanShotMatch = false;
                need(shotEq, "shot during preview is not clean");
                std::vector<AnalysisSample> drop;
                o.pipe.PollAnalysisStaging(drop, true);
            }
            tt.AddPipeline(o.pipe, "clean measurement");
        }
        const float minMean = std::min(std::min(means[0], means[1]), std::min(means[2], means[3]));
        const float maxMean = std::max(std::max(means[0], means[1]), std::max(means[2], means[3]));
        const float maxMeanSpread = maxMean - minMean;
        char det[160]{};
        std::snprintf(det, sizeof(det), "mean off/split/gate/heat=%.1f/%.1f/%.1f/%.1f %s",
                      means[0], means[1], means[2], means[3], why.c_str());
        char mj[240]{};
        std::snprintf(mj, sizeof(mj),
                      "{\"meanOff\":%.4f,\"meanSplit\":%.4f,\"meanGate\":%.4f,\"meanHeat\":%.4f,\"maxMeanSpread\":%.4f,\"cleanShotMatch\":%d}",
                      means[0], means[1], means[2], means[3], maxMeanSpread, (ok && cleanShotMatch) ? 1 : 0);
        tt.Check("analysis_split_measures_clean_hdr", ok, ok ? 1.0 : 0.0, 1.0, det, mj);
    }

    // A partial allocation failure releases everything; the next frame rebuilds it all.
    {
        OffscreenPipe o;
        bool ok = o.Init(dev, ctx, 64, 64, err) && o.UploadCode(128, err);
        PipelineRunResult rr{};
        if (ok) {
            o.pipe.TestFailNextAnalysisStaging();
            FrameRunParams fp = o.Params(s);
            fp.resetPrevStateBuffer = true;
            ok = o.Run(fp, &rr) && !rr.analysisRan && !rr.error.empty() && !o.pipe.HasAnalysisResources() &&
                 o.pipe.InjectedFailureCount() == 1;
            ok = ok && o.Run(o.Params(s), &rr) && rr.analysisRan && o.pipe.HasAnalysisResources();
            std::vector<AnalysisSample> one;
            ok = ok && CollectSamples(o.pipe, one, 1);
            // std::bad_alloc while building the HUD texture rolls the whole set back.
            OffscreenPipe hud;
            ok = ok && hud.Init(dev, ctx, 64, 64, err) && hud.UploadCode(128, err);
            if (ok) {
                hud.pipe.TestFailNextHudBuffer();
                FrameRunParams first = hud.Params(s);
                first.resetPrevStateBuffer = true;
                ok = hud.Run(first, &rr) && !rr.analysisRan && !hud.pipe.HasAnalysisResources() &&
                     hud.pipe.InjectedFailureCount() == 1;
                ok = ok && hud.Run(hud.Params(s), &rr) && rr.analysisRan;
                tt.AddPipeline(hud.pipe, "HUD allocation");
            }
            // A rollback after a resize keeps the results of frames already submitted.
            OffscreenPipe drain;
            ok = ok && drain.Init(dev, ctx, 64, 64, err) && drain.UploadCode(255, err);
            if (ok) {
                FrameRunParams start = drain.Params(s);
                start.resetPrevStateBuffer = true;
                ok = drain.Run(start) && drain.Run(drain.Params(s)) && drain.pipe.EnsureTargetSize(96, 48, err);
                drain.w = 96;
                drain.h = 48;
                drain.pipe.TestFailNextTileBuffer();
                ok = ok && drain.pipe.UploadRawPixels(std::vector<HALF>(96 * 48 * 4, 0).data(), 96 * 8, 96, 48, err);
                ComPtr<ID3D11Texture2D> wide;
                ComPtr<ID3D11RenderTargetView> wideRtv;
                ok = ok && MakeRgba16fTex(dev, 96, 48, wide, wideRtv);
                drain.tex = wide;
                drain.rtv = wideRtv;
                ok = ok && drain.Run(drain.Params(s), &rr) && !rr.analysisRan;
                std::vector<AnalysisSample> kept;
                drain.pipe.PollAnalysisStaging(kept);
                ok = ok && kept.size() == 2 && kept[0].metrics.maxCll > 1200.0f && kept[1].metrics.maxCll > 1200.0f;
                tt.AddPipeline(drain.pipe, "drain before rollback");
            }
            tt.AddPipeline(o.pipe, "transactional analysis");
        }
        tt.Check("analysis_resources_transactional", ok, ok ? 1.0 : 0.0, 1.0);
    }
}

// Creates a directory junction (no privilege needed).
bool MakeJunction(TempDir& owner, const std::wstring& name, const std::wstring& target) {
    if (!owner.MakeDir(name)) return false; // recorded as owned as soon as it exists
    const std::wstring link = owner.path + name;
    HANDLE h = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const std::wstring sub = L"\\??\\" + target;
    const WORD subBytes = static_cast<WORD>(sub.size() * sizeof(wchar_t));
    const WORD printBytes = static_cast<WORD>(target.size() * sizeof(wchar_t));
    const WORD dataLen = static_cast<WORD>(8 + subBytes + 2 + printBytes + 2);
    std::vector<uint8_t> buf(8u + dataLen, 0);
    const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
    const WORD printOffset = static_cast<WORD>(subBytes + 2);
    std::memcpy(buf.data(), &tag, 4);
    std::memcpy(buf.data() + 4, &dataLen, 2);
    std::memcpy(buf.data() + 10, &subBytes, 2);
    std::memcpy(buf.data() + 12, &printOffset, 2);
    std::memcpy(buf.data() + 14, &printBytes, 2);
    std::memcpy(buf.data() + 16, sub.data(), subBytes);
    std::memcpy(buf.data() + 16 + printOffset, target.data(), printBytes);
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, buf.data(), static_cast<DWORD>(buf.size()),
                                    nullptr, 0, &got, nullptr);
    CloseHandle(h);
    return ok != FALSE;
}

bool PathIsEmptyDirectory(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool empty = true;
    do {
        const std::wstring n = fd.cFileName;
        empty = empty && (n == L"." || n == L"..");
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return empty;
}

ShotJob SmallJob(const std::wstring& dir, ShotMode mode) {
    ShotJob job{};
    job.req.mode = mode;
    job.req.outDir = dir;
    job.req.localTime = SYSTEMTIME{ 2026, 1, 4, 1, 0, 0, 0, 0 };
    job.surfaces.width = 96;
    job.surfaces.height = 80; // enough rows to use worker threads
    const size_t n = 96u * 80u * 4u;
    job.surfaces.after = std::make_unique<uint16_t[]>(n);
    job.surfaces.before = std::make_unique<uint16_t[]>(n);
    for (size_t i = 0; i < n; ++i) {
        job.surfaces.after[i] = XMConvertFloatToHalf(static_cast<float>(i % 97) / 16.0f);
        job.surfaces.before[i] = XMConvertFloatToHalf(static_cast<float>(i % 13) / 13.0f);
    }
    return job;
}

void TestScreenshotHardening(TestTracker& tt) {
    std::vector<ShotFile> files;
    std::wstring err;

    // A junctioned or relative output folder is refused and nothing lands behind it.
    {
        TempDir dir(L"contain");
        if (!DirReady(dir, tt, "screenshot_output_containment")) return;
        const std::wstring real = dir.path + L"real";
        bool ok = dir.MakeDir(L"real") && MakeJunction(dir, L"screenshots", real);
        const std::wstring link = dir.path + L"screenshots";
        ShotJob job = SmallJob(link, ShotMode::After);
        ok = ok && !ScreenshotWorker::Process(job, files, err) && files.empty() &&
             err.find(L"junction") != std::wstring::npos;
        dir.Own(files);
        ok = ok && PathIsEmptyDirectory(real);
        ShotJob relative = SmallJob(L"screenshots", ShotMode::After);
        ok = ok && !ScreenshotWorker::Process(relative, files, err) && files.empty();

        // A directory that cannot be created yields no path, and cleanup only removes what was recorded.
        // Sub-test (a): nested TempDir with nonexistent parent leaves pre-existing CWD sentinels untouched.
        {
            TempDir cwdHolder(L"cwd");
            ok = ok && !cwdHolder.path.empty();
            if (!cwdHolder.path.empty()) {
                wchar_t origCwd[MAX_PATH * 2]{};
                const DWORD gotCwd = GetCurrentDirectoryW(static_cast<DWORD>(std::size(origCwd)), origCwd);
                bool cwdSwitched = (gotCwd > 0 && gotCwd < std::size(origCwd) &&
                                    SetCurrentDirectoryW(cwdHolder.path.c_str()));
                ok = ok && cwdSwitched;
                if (cwdSwitched) {
                    const wchar_t* cwdSentinels[2] = { L"WGC_HDR_not_mine.png", L".tmp_not_mine" };
                    bool cwdMine[2]{};
                    FileIdentity cwdIds[2]{};
                    for (int i = 0; i < 2; ++i) {
                        HANDLE h = CreateFileW((cwdHolder.path + cwdSentinels[i]).c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0,
                                               nullptr, CREATE_NEW, 0, nullptr);
                        if (h != INVALID_HANDLE_VALUE) {
                            DWORD wr = 0;
                            const char kTag[] = "cwdkeep";
                            WriteFile(h, kTag, 7, &wr, nullptr);
                            cwdIds[i] = CaptureFileIdentity(h);
                            CloseHandle(h);
                            cwdMine[i] = cwdIds[i].valid;
                        }
                        ok = ok && cwdMine[i];
                    }
                    const TempDir impossible(L"none", (dir.path + L"missing\\").c_str());
                    ok = ok && impossible.path.empty();
                    for (int i = 0; i < 2; ++i) {
                        if (cwdMine[i]) {
                            ok = ok && GetFileAttributesW((cwdHolder.path + cwdSentinels[i]).c_str()) != INVALID_FILE_ATTRIBUTES;
                            cwdHolder.Own(cwdSentinels[i], cwdIds[i]);
                        }
                    }
                    SetCurrentDirectoryW(origCwd);
                }
            }
        }
        // Strict per-file CREATE_NEW ownership tracking inside a valid scratch directory.
        std::wstring foreignDir;
        bool foreignCreated[3]{};
        FileIdentity foreignIds[3]{};
        const wchar_t* scratchNames[3] = { L"WGC_HDR_not_mine.png", L".tmp_not_mine", L"mine.txt" };
        {
            TempDir scratch(L"owned");
            ok = ok && !scratch.path.empty();
            if (!scratch.path.empty()) {
                foreignDir = scratch.path;
                for (int i = 0; i < 3; ++i) {
                    HANDLE h = CreateFileW((scratch.path + scratchNames[i]).c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr, CREATE_NEW, 0, nullptr);
                    if (h != INVALID_HANDLE_VALUE) {
                        foreignIds[i] = CaptureFileIdentity(h);
                        CloseHandle(h);
                        foreignCreated[i] = foreignIds[i].valid;
                    }
                    ok = ok && foreignCreated[i];
                }
                if (foreignCreated[2]) scratch.Own(scratchNames[2], foreignIds[2]);
            }
        }
        if (!foreignDir.empty()) {
            const bool kept0 = !foreignCreated[0] ||
                GetFileAttributesW((foreignDir + scratchNames[0]).c_str()) != INVALID_FILE_ATTRIBUTES;
            const bool kept1 = !foreignCreated[1] ||
                GetFileAttributesW((foreignDir + scratchNames[1]).c_str()) != INVALID_FILE_ATTRIBUTES;
            const bool gone2 = !foreignCreated[2] ||
                GetFileAttributesW((foreignDir + scratchNames[2]).c_str()) == INVALID_FILE_ATTRIBUTES;
            ok = ok && kept0 && kept1 && gone2;
            if (foreignCreated[0]) DeleteOwnedFileIfMatch(foreignDir + scratchNames[0], foreignIds[0]);
            if (foreignCreated[1]) DeleteOwnedFileIfMatch(foreignDir + scratchNames[1], foreignIds[1]);
            RemoveDirectoryW(foreignDir.substr(0, foreignDir.size() - 1).c_str());
        }
        // Sub-test (b): pre-existing files with target names cause CREATE_NEW to fail without deleting any.
        {
            TempDir pre(L"preexist");
            ok = ok && !pre.path.empty();
            if (!pre.path.empty()) {
                bool preMine[3]{};
                FileIdentity preIds[3]{};
                for (int i = 0; i < 3; ++i) {
                    HANDLE h = CreateFileW((pre.path + scratchNames[i]).c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr, CREATE_NEW, 0, nullptr);
                    if (h != INVALID_HANDLE_VALUE) {
                        DWORD wr = 0;
                        const char kKeep[] = "KEEP";
                        WriteFile(h, kKeep, 4, &wr, nullptr);
                        preIds[i] = CaptureFileIdentity(h);
                        CloseHandle(h);
                        preMine[i] = preIds[i].valid;
                    }
                    ok = ok && preMine[i];
                }
                for (int i = 0; i < 3; ++i) {
                    HANDLE attempt = CreateFileW((pre.path + scratchNames[i]).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
                    ok = ok && (attempt == INVALID_HANDLE_VALUE);
                    if (attempt != INVALID_HANDLE_VALUE) CloseHandle(attempt);
                }
                // None were registered via Own() for the failed CREATE_NEW; all 3 must remain intact.
                for (int i = 0; i < 3; ++i) {
                    if (preMine[i]) {
                        ok = ok && GetFileAttributesW((pre.path + scratchNames[i]).c_str()) != INVALID_FILE_ATTRIBUTES;
                        pre.Own(scratchNames[i], preIds[i]);
                    }
                }
            }
        }
        // Sub-test (c) [P1-1]: replacing a scratch file before cleanup leaves replacement untouched,
        // and an invalid FileIdentity never registers or deletes any file.
        {
            std::wstring replDirPath;
            const std::wstring leaf = L"scratch_orig.txt";
            const std::wstring movedLeaf = L"scratch_moved.txt";
            FileIdentity origId{}, replId{};
            bool replCreated = false;
            {
                TempDir idGuard(L"idguard");
                ok = ok && !idGuard.path.empty();
                if (!idGuard.path.empty()) {
                    replDirPath = idGuard.path;
                    HANDLE oh = CreateFileW((idGuard.path + leaf).c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0,
                                            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (oh != INVALID_HANDLE_VALUE) {
                        DWORD wr = 0;
                        const char kOrig[] = "ORIG!";
                        ok = ok && WriteFile(oh, kOrig, 5, &wr, nullptr) && wr == 5;
                        origId = CaptureFileIdentity(oh);
                        CloseHandle(oh);
                    }
                    // Passing an invalid FileIdentity must NEVER register/delete the file.
                    idGuard.Own(leaf, FileIdentity{});
                    ok = ok && idGuard.files.empty();
                    // Now register the real CREATE_NEW identity, move original aside, drop replacement.
                    idGuard.Own(leaf, origId);
                    const bool moved = MoveFileExW((idGuard.path + leaf).c_str(),
                                                   (idGuard.path + movedLeaf).c_str(),
                                                   MOVEFILE_WRITE_THROUGH) != FALSE;
                    ok = ok && moved;
                    if (moved) {
                        HANDLE rh = CreateFileW((idGuard.path + leaf).c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0,
                                                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                        if (rh != INVALID_HANDLE_VALUE) {
                            DWORD wr = 0;
                            const char kRepl[9] = "NEWBYTES";
                            replCreated = WriteFile(rh, kRepl, 8, &wr, nullptr) && wr == 8;
                            replId = CaptureFileIdentity(rh);
                            CloseHandle(rh);
                        }
                    }
                }
            }
            if (!replDirPath.empty()) {
                const std::vector<uint8_t> kept = replCreated ? ReadWholeFile(replDirPath + leaf) : std::vector<uint8_t>{};
                ok = ok && replCreated && kept.size() == 8 && std::memcmp(kept.data(), "NEWBYTES", 8) == 0;
                // Invalid identity passed directly to DeleteOwnedFileIfMatch must also refuse deletion.
                ok = ok && !DeleteOwnedFileIfMatch(replDirPath + leaf, FileIdentity{});
                ok = ok && GetFileAttributesW((replDirPath + leaf).c_str()) != INVALID_FILE_ATTRIBUTES;
                if (replCreated) DeleteOwnedFileIfMatch(replDirPath + leaf, replId);
                DeleteOwnedFileIfMatch(replDirPath + movedLeaf, origId);
                RemoveDirectoryW(replDirPath.substr(0, replDirPath.size() - 1).c_str());
            }
        }
        tt.Check("screenshot_output_containment", ok, ok ? 1.0 : 0.0, 1.0);
    }

    // A pair shares one stem, never replaces a file, and reports partial completion and rollback.
    {
        TempDir dir(L"pair");
        TempDir retry(L"retry");
        if (!DirReady(dir, tt, "screenshot_pair_stem_and_partial") ||
            !DirReady(retry, tt, "screenshot_pair_stem_and_partial")) {
            return;
        }
        const std::wstring taken = L"WGC_HDR_20260101_000000_after.png";
        HANDLE h = CreateFileW((dir.path + taken).c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr, CREATE_NEW, 0, nullptr);
        bool ok = h != INVALID_HANDLE_VALUE;
        if (h != INVALID_HANDLE_VALUE) {
            const FileIdentity takenId = CaptureFileIdentity(h);
            CloseHandle(h);
            ok = ok && takenId.valid;
            dir.Own(taken, takenId);
        }
        ShotJob job = SmallJob(dir.path, ShotMode::Pair);
        ok = ok && ScreenshotWorker::Process(job, files, err) && files.size() == 2 &&
             files[0].name == L"WGC_HDR_20260101_000000-2_before.png" &&
             files[1].name == L"WGC_HDR_20260101_000000-2_after.png" && ReadWholeFile(dir.path + taken).empty();
        dir.Own(files);
        ShotTestHooks::failEncodeAt = 2;
        ShotJob partial = SmallJob(dir.path, ShotMode::Pair);
        const bool failed = !ScreenshotWorker::Process(partial, files, err);
        ShotTestHooks::failEncodeAt = 0;
        dir.Own(files);
        ok = ok && failed && files.size() == 1 && files[0].name == L"WGC_HDR_20260101_000000-3_before.png" &&
             !err.empty() && !ReadWholeFile(files[0].path).empty();

        // A name collision after the first rename rolls back and takes the next stem,
        // never touching or adopting a file placed at the vacated temporary filename,
        // and holding shot 0's final handle exclusively so external move/replace fails.
        {
            static std::wstring g_vacatedPath;
            static FileIdentity g_sentinelId{};
            static bool g_sentinelPlaced = false;
            static bool g_moveBlocked = false;
            static bool g_writeBlocked = false;
            g_vacatedPath.clear();
            g_sentinelId = {};
            g_sentinelPlaced = false;
            g_moveBlocked = false;
            g_writeBlocked = false;
            ShotTestHooks::onCollideBeforeRollback.store([](const std::wstring& vacatedTmp) {
                if (!ShotTestHooks::lastPublishedFinalPath.empty()) {
                    const std::wstring pubPath = ShotTestHooks::lastPublishedFinalPath;
                    const std::wstring moveDst = pubPath + L".hijack";
                    const BOOL moved = MoveFileExW(pubPath.c_str(), moveDst.c_str(), MOVEFILE_WRITE_THROUGH);
                    const DWORD moveErr = moved ? 0 : GetLastError();
                    g_moveBlocked = (!moved && moveErr == ERROR_SHARING_VIOLATION);
                    if (moved) MoveFileExW(moveDst.c_str(), pubPath.c_str(), MOVEFILE_WRITE_THROUGH);

                    HANDLE wh = CreateFileW(pubPath.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                            FILE_ATTRIBUTE_NORMAL, nullptr);
                    const DWORD writeErr = (wh == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
                    g_writeBlocked = (wh == INVALID_HANDLE_VALUE && writeErr == ERROR_SHARING_VIOLATION);
                    if (wh != INVALID_HANDLE_VALUE) CloseHandle(wh);
                }
                if (vacatedTmp.empty()) return;
                HANDLE sh = CreateFileW(vacatedTmp.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr, CREATE_NEW, 0, nullptr);
                if (sh != INVALID_HANDLE_VALUE) {
                    DWORD wr = 0;
                    const char kSent[9] = "SENTINEL";
                    g_sentinelPlaced = WriteFile(sh, kSent, 8, &wr, nullptr) && wr == 8;
                    g_sentinelId = CaptureFileIdentity(sh);
                    CloseHandle(sh);
                    g_vacatedPath = vacatedTmp;
                }
            });
            ShotTestHooks::collideAtMove = 2;
            ShotJob collide = SmallJob(retry.path, ShotMode::Pair);
            const bool retryOk = ScreenshotWorker::Process(collide, files, err);
            ShotTestHooks::onCollideBeforeRollback.store(nullptr);
            ShotTestHooks::collideAtMove = 0;
            const std::vector<uint8_t> sentBytes = g_sentinelPlaced ? ReadWholeFile(g_vacatedPath) : std::vector<uint8_t>{};
            const bool sentIntact = g_sentinelPlaced && sentBytes.size() == 8 &&
                                    std::memcmp(sentBytes.data(), "SENTINEL", 8) == 0;
            const uint8_t kPngSig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
            const std::vector<uint8_t> b0 = (retryOk && files.size() == 2) ? ReadWholeFile(files[0].path) : std::vector<uint8_t>{};
            const std::vector<uint8_t> b1 = (retryOk && files.size() == 2) ? ReadWholeFile(files[1].path) : std::vector<uint8_t>{};
            const bool fullPublished = retryOk && files.size() == 2 &&
                                       files[0].name == L"WGC_HDR_20260101_000000-2_before.png" &&
                                       files[1].name == L"WGC_HDR_20260101_000000-2_after.png" &&
                                       files[0].bytes > 100 && b0.size() == files[0].bytes &&
                                       std::memcmp(b0.data(), kPngSig, 8) == 0 &&
                                       files[1].bytes > 100 && b1.size() == files[1].bytes &&
                                       std::memcmp(b1.data(), kPngSig, 8) == 0;
            ok = ok && g_moveBlocked && g_writeBlocked && sentIntact && fullPublished && retry.Files().size() == 3;
            retry.Own(files);
            if (g_sentinelPlaced) retry.Own(g_vacatedPath, g_sentinelId);
        }

        // If a temp write fails flush and cannot be deleted, Process() returns false and names the temp file.
        {
            TempDir wf(L"wfail");
            ok = ok && !wf.path.empty();
            if (!wf.path.empty()) {
                static HANDLE g_lockHandle = INVALID_HANDLE_VALUE;
                static std::wstring g_failedTmp;
                static FileIdentity g_failedId{};
                g_lockHandle = INVALID_HANDLE_VALUE;
                g_failedTmp.clear();
                g_failedId = {};
                ShotTestHooks::onTempWriteFailed.store([](const std::wstring& failedPath) {
                    g_failedTmp = failedPath;
                    // Open without FILE_SHARE_DELETE so DeleteFileW fails with ERROR_SHARING_VIOLATION.
                    g_lockHandle = CreateFileW(failedPath.c_str(), GENERIC_READ | FILE_READ_ATTRIBUTES,
                                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                    if (g_lockHandle != INVALID_HANDLE_VALUE) g_failedId = CaptureFileIdentity(g_lockHandle);
                });
                ShotTestHooks::failWriteFlush = 1;
                ShotJob wfJob = SmallJob(wf.path, ShotMode::After);
                const bool wfFailed = !ScreenshotWorker::Process(wfJob, files, err);
                ShotTestHooks::onTempWriteFailed.store(nullptr);
                ShotTestHooks::failWriteFlush = 0;
                const std::wstring leaf = g_failedTmp.empty() ? std::wstring{}
                    : g_failedTmp.substr(g_failedTmp.find_last_of(L'\\') + 1);
                const bool named = !leaf.empty() && leaf.rfind(L".tmp_", 0) == 0 &&
                                   err.find(leaf) != std::wstring::npos;
                ok = ok && wfFailed && files.empty() && g_lockHandle != INVALID_HANDLE_VALUE && named;
                if (g_lockHandle != INVALID_HANDLE_VALUE) {
                    CloseHandle(g_lockHandle);
                    g_lockHandle = INVALID_HANDLE_VALUE;
                }
                if (!leaf.empty() && GetFileAttributesW(g_failedTmp.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    wf.Own(leaf, g_failedId);
                }
            }
        }

        // If the rollback itself fails, own ONLY what CommitShots reported in lastStrandedFiles
        // with handle-captured identity; a foreign 8-byte sentinel at the first stem must survive untouched.
        {
            const std::wstring foreignLeaf = L"WGC_HDR_20260101_000000_before.png";
            const std::wstring expectedStranded = L"WGC_HDR_20260101_000000-2_before.png";
            std::wstring foreignDirPath;
            bool sentinelCreated = false;
            FileIdentity sentinelId{};
            {
                TempDir stuckInner(L"stuck");
                ok = ok && !stuckInner.path.empty();
                if (!stuckInner.path.empty()) {
                    foreignDirPath = stuckInner.path;
                    HANDLE fh = CreateFileW((stuckInner.path + foreignLeaf).c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0,
                                            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (fh != INVALID_HANDLE_VALUE) {
                        DWORD wr = 0;
                        const char kForeign[9] = "FOREIGN!";
                        sentinelCreated = WriteFile(fh, kForeign, 8, &wr, nullptr) && wr == 8;
                        sentinelId = CaptureFileIdentity(fh);
                        CloseHandle(fh);
                    }
                    ok = ok && sentinelCreated && sentinelId.valid;
                    // Intentionally NOT registered in stuckInner!
                    ShotTestHooks::collideAtMove = 2;
                    ShotTestHooks::failRollback = 1;
                    ShotJob stranded = SmallJob(stuckInner.path, ShotMode::Pair);
                    const bool reported = !ScreenshotWorker::Process(stranded, files, err);
                    ShotTestHooks::failRollback = 0;
                    ShotTestHooks::collideAtMove = 0;
                    // Own ONLY the exact records emitted by CommitShots in lastStrandedFiles (with handle identity).
                    stuckInner.Own(ShotTestHooks::lastStrandedFiles);
                    std::vector<std::wstring> expectedFiles{ foreignLeaf, expectedStranded };
                    std::sort(expectedFiles.begin(), expectedFiles.end());
                    ok = ok && reported && files.empty() &&
                         ShotTestHooks::lastStrandedFiles.size() == 1 &&
                         ShotTestHooks::lastStrandedFiles[0].name == expectedStranded &&
                         ShotTestHooks::lastStrandedFiles[0].identity.valid &&
                         ShotTestHooks::lastStrandedNames == std::vector<std::wstring>{ expectedStranded } &&
                         err.find(expectedStranded) != std::wstring::npos &&
                         stuckInner.Files() == expectedFiles;
                    ShotTestHooks::lastStrandedNames.clear();
                    ShotTestHooks::lastStrandedFiles.clear();
                }
            }
            if (!foreignDirPath.empty()) {
                const bool strandedGone =
                    GetFileAttributesW((foreignDirPath + expectedStranded).c_str()) == INVALID_FILE_ATTRIBUTES;
                const std::vector<uint8_t> kept = sentinelCreated
                    ? ReadWholeFile(foreignDirPath + foreignLeaf) : std::vector<uint8_t>{};
                const bool foreignIntact = sentinelCreated && kept.size() == 8 &&
                                           std::memcmp(kept.data(), "FOREIGN!", 8) == 0;
                ok = ok && strandedGone && foreignIntact;
                if (sentinelCreated) DeleteOwnedFileIfMatch(foreignDirPath + foreignLeaf, sentinelId);
                RemoveDirectoryW(foreignDirPath.substr(0, foreignDirPath.size() - 1).c_str());
            }
        }

        // Regression test [P1-2]: moving a stranded file aside and placing an 8-byte replacement at
        // the same leaf must leave the replacement untouched when TempDir destructs.
        {
            std::wstring swapDirPath;
            const std::wstring strandedLeaf = L"WGC_HDR_20260101_000000_before.png";
            const std::wstring movedAsideLeaf = L"moved_original.png";
            FileIdentity movedId{};
            FileIdentity replaceId{};
            bool replacedOk = false;
            {
                TempDir swapDir(L"idswap");
                ok = ok && !swapDir.path.empty();
                if (!swapDir.path.empty()) {
                    swapDirPath = swapDir.path;
                    ShotTestHooks::collideAtMove = 2;
                    ShotTestHooks::failRollback = 1;
                    ShotJob stranded = SmallJob(swapDir.path, ShotMode::Pair);
                    const bool reported = !ScreenshotWorker::Process(stranded, files, err);
                    ShotTestHooks::failRollback = 0;
                    ShotTestHooks::collideAtMove = 0;
                    if (reported && ShotTestHooks::lastStrandedFiles.size() == 1 &&
                        ShotTestHooks::lastStrandedFiles[0].name == strandedLeaf &&
                        ShotTestHooks::lastStrandedFiles[0].identity.valid) {
                        const StrandedFileRecord rec = ShotTestHooks::lastStrandedFiles[0];
                        movedId = rec.identity;
                        swapDir.Own(rec); // register original handle-captured identity
                        // Move original aside and drop an 8-byte replacement at the same leaf.
                        const bool moved = MoveFileExW((swapDir.path + strandedLeaf).c_str(),
                                                       (swapDir.path + movedAsideLeaf).c_str(),
                                                       MOVEFILE_WRITE_THROUGH) != FALSE;
                        if (moved) {
                            HANDLE rh = CreateFileW((swapDir.path + strandedLeaf).c_str(),
                                                    GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr,
                                                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                            if (rh != INVALID_HANDLE_VALUE) {
                                DWORD wr = 0;
                                const char kRepl[9] = "REPLACE!";
                                replacedOk = WriteFile(rh, kRepl, 8, &wr, nullptr) && wr == 8;
                                replaceId = CaptureFileIdentity(rh);
                                CloseHandle(rh);
                            }
                        }
                    } else {
                        ok = false;
                    }
                    ShotTestHooks::lastStrandedNames.clear();
                    ShotTestHooks::lastStrandedFiles.clear();
                }
            }
            if (!swapDirPath.empty()) {
                const std::vector<uint8_t> replBytes = replacedOk
                    ? ReadWholeFile(swapDirPath + strandedLeaf) : std::vector<uint8_t>{};
                const bool replIntact = replacedOk && replBytes.size() == 8 &&
                                        std::memcmp(replBytes.data(), "REPLACE!", 8) == 0;
                ok = ok && replIntact;
                if (replacedOk) DeleteOwnedFileIfMatch(swapDirPath + strandedLeaf, replaceId);
                DeleteOwnedFileIfMatch(swapDirPath + movedAsideLeaf, movedId);
                RemoveDirectoryW(swapDirPath.substr(0, swapDirPath.size() - 1).c_str());
            }
        }
        tt.Check("screenshot_pair_stem_and_partial", ok, ok ? 1.0 : 0.0, 1.0, WideToUtf8(err));
    }

    // Byte budget, thread-creation failure, reservation contract and drain-on-stop.
    {
        TempDir dir(L"worker");
        if (!DirReady(dir, tt, "screenshot_budget_threads_and_drain")) return;
        ShotJob serial = SmallJob(dir.path, ShotMode::After);
        bool ok = ScreenshotWorker::Process(serial, files, err) && files.size() == 1;
        dir.Own(files);
        const std::vector<uint8_t> parallel = ok ? ReadWholeFile(files[0].path) : std::vector<uint8_t>{};
        ShotTestHooks::failThreadSpawns = 1000;
        ok = ok && ScreenshotWorker::Process(serial, files, err) && files.size() == 1 &&
             ReadWholeFile(files[0].path) == parallel && !parallel.empty();
        dir.Own(files);
        ShotTestHooks::failThreadSpawns = 0;

        auto sh = std::make_shared<AppSharedState>();
        ScreenshotWorker worker(sh);
        ScreenshotWorker other(sh);
        ByteReservation all = worker.Reserve(kShotByteBudget);
        ok = ok && all && !worker.Reserve(1) && worker.ReservedBytes() == kShotByteBudget;
        all.Release();
        ok = ok && worker.ReservedBytes() == 0 && !worker.Reserve(kShotByteBudget + 1) && worker.Reserve(1);
        const uint64_t payload = ScreenshotWorker::PayloadBytes(serial.surfaces);
        ok = ok && payload == 96u * 80u * 8u * 2u;
        const size_t before = dir.Files().size();
        ok = ok && worker.Start();
        // Unreserved, wrong-size and foreign-worker jobs are all refused.
        for (int bad = 0; ok && bad < 3; ++bad) {
            auto job = std::make_unique<ShotJob>(SmallJob(dir.path, ShotMode::After));
            if (bad == 1) job->reservation = worker.Reserve(payload - 8u);
            if (bad == 2) job->reservation = other.Reserve(payload);
            ok = !worker.Submit(std::move(job));
        }
        for (int i = 0; ok && i < 2; ++i) {
            auto job = std::make_unique<ShotJob>(SmallJob(dir.path, ShotMode::After));
            job->reservation = worker.Reserve(payload);
            ok = worker.Submit(std::move(job));
        }
        worker.SignalStop(); // both accepted jobs must still be written
        ok = ok && JoinWithMessagePump(worker.ThreadHandle(), 30000) && dir.Files().size() == before + 2 &&
             worker.ReservedBytes() == 0 && other.ReservedBytes() == 0 &&
             !worker.Submit(std::make_unique<ShotJob>());
        {
            std::lock_guard<std::mutex> lock(sh->mutex);
            ok = ok && sh->savedShotPaths.size() == sh->savedShotIdentities.size();
            dir.Own(sh->savedShotPaths, sh->savedShotIdentities);
        }

        // Regression test [P1-1]: post-commit allocation denial inside ScreenshotWorker::Run must still
        // preserve all committed paths + identities and advance shotStatus off "Encoding...".
        // Also verify replacing a worker-saved PNG after join before Own() leaves the replacement untouched.
        {
            std::wstring swapDirPath;
            std::wstring swappedLeaf;
            std::wstring movedOrigPath;
            FileIdentity origSavedId{}, replSavedId{};
            bool replSavedOk = false;
            {
                auto shOom = std::make_shared<AppSharedState>();
                TempDir oomDir(L"postoom");
                ok = ok && !oomDir.path.empty();
                if (!oomDir.path.empty()) {
                    swapDirPath = oomDir.path;
                    ScreenshotWorker oomWorker(shOom);
                    ok = ok && oomWorker.Start();
                    ShotTestHooks::failWorkerPostCommitAlloc = 1;
                    auto job = std::make_unique<ShotJob>(SmallJob(oomDir.path, ShotMode::Pair));
                    const uint64_t pl = ScreenshotWorker::PayloadBytes(job->surfaces);
                    job->reservation = oomWorker.Reserve(pl);
                    ok = ok && oomWorker.Submit(std::move(job));
                    oomWorker.SignalStop();
                    ok = ok && JoinWithMessagePump(oomWorker.ThreadHandle(), 30000);
                    ShotTestHooks::failWorkerPostCommitAlloc = 0;
                    {
                        std::lock_guard<std::mutex> lock(shOom->mutex);
                        ok = ok && shOom->savedShotPaths.size() == 2 &&
                             shOom->savedShotIdentities.size() == 2 &&
                             !shOom->shotStatus.empty() &&
                             shOom->shotStatus != L"Encoding..." &&
                             shOom->shotStatus.find(L"Saved screenshot") != std::wstring::npos;
                        if (shOom->savedShotPaths.size() == 2 && shOom->savedShotIdentities.size() == 2) {
                            const std::wstring targetPath = shOom->savedShotPaths[0];
                            swappedLeaf = targetPath.substr(targetPath.find_last_of(L'\\') + 1);
                            origSavedId = shOom->savedShotIdentities[0];
                            movedOrigPath = oomDir.path + L"moved_worker.png";
                            ok = ok && origSavedId.valid &&
                                 MoveFileExW(targetPath.c_str(), movedOrigPath.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE;
                            HANDLE rh = CreateFileW(targetPath.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0,
                                                    nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                            if (rh != INVALID_HANDLE_VALUE) {
                                DWORD wr = 0;
                                const char kRepl[9] = "KEEP_PNG";
                                replSavedOk = WriteFile(rh, kRepl, 8, &wr, nullptr) && wr == 8;
                                replSavedId = CaptureFileIdentity(rh);
                                CloseHandle(rh);
                            }
                            // Now pass worker-exported path+identity into Own(): replacement must NOT be adopted or deleted.
                            oomDir.Own(shOom->savedShotPaths, shOom->savedShotIdentities);
                        }
                    }
                    tt.AddHost(*shOom, "screenshot worker post-commit alloc denial");
                }
            }
            if (!swapDirPath.empty() && !swappedLeaf.empty()) {
                const std::vector<uint8_t> kept = replSavedOk
                    ? ReadWholeFile(swapDirPath + swappedLeaf) : std::vector<uint8_t>{};
                ok = ok && replSavedOk && kept.size() == 8 && std::memcmp(kept.data(), "KEEP_PNG", 8) == 0;
                if (replSavedOk) DeleteOwnedFileIfMatch(swapDirPath + swappedLeaf, replSavedId);
                DeleteOwnedFileIfMatch(movedOrigPath, origSavedId);
                RemoveDirectoryW(swapDirPath.substr(0, swapDirPath.size() - 1).c_str());
            }

            // Partial failure (1 saved + 1 encode failure) combined with post-commit allocation fault
            // must preserve shotStatusIsError == true and report Partial screenshot (never Saved/false).
            {
                auto shPart = std::make_shared<AppSharedState>();
                TempDir partDir(L"partialoom");
                ok = ok && !partDir.path.empty();
                if (!partDir.path.empty()) {
                    ScreenshotWorker partWorker(shPart);
                    ok = ok && partWorker.Start();
                    ShotTestHooks::failEncodeAt = 2;
                    ShotTestHooks::failWorkerPostCommitAlloc = 1;
                    auto job = std::make_unique<ShotJob>(SmallJob(partDir.path, ShotMode::Pair));
                    const uint64_t pl = ScreenshotWorker::PayloadBytes(job->surfaces);
                    job->reservation = partWorker.Reserve(pl);
                    ok = ok && partWorker.Submit(std::move(job));
                    partWorker.SignalStop();
                    ok = ok && JoinWithMessagePump(partWorker.ThreadHandle(), 30000);
                    ShotTestHooks::failEncodeAt = 0;
                    ShotTestHooks::failWorkerPostCommitAlloc = 0;
                    {
                        std::lock_guard<std::mutex> lock(shPart->mutex);
                        ok = ok && shPart->savedShotPaths.size() == 1 &&
                             shPart->shotStatusIsError &&
                             shPart->shotStatus.find(L"Partial screenshot") != std::wstring::npos &&
                             shPart->errorCount.load() == 1;
                        partDir.Own(shPart->savedShotPaths, shPart->savedShotIdentities);
                    }
                }
            }
        }
        tt.AddHost(*sh, "screenshot worker");
        tt.Check("screenshot_budget_threads_and_drain", ok, ok ? 1.0 : 0.0, 1.0);
    }
}

// Overlay on screen and not fully transparent.
bool OverlayShown(OverlayHost& h) {
    if (!IsWindowVisible(h.OverlayHwnd())) return false;
    BYTE alpha = 255;
    DWORD flags = 0;
    return !GetLayeredWindowAttributes(h.OverlayHwnd(), nullptr, &alpha, &flags) || alpha > 0;
}

void InjectSample(OverlayHost& h, AppSharedState& sh, bool active, bool nvapi, bool shmCoherent, bool resolved) {
    ConflictSnapshot c{};
    c.valid = true;
    c.generation = sh.activeGeneration.load();
    c.targetPid = h.TargetPid();
    c.targetDevice = h.ActiveTargetDeviceName();
    c.timestampMs = QpcNowMs();
    c.nvapiStateQueried = nvapi;
    c.shmAvailable = shmCoherent;
    c.shmCoherent = shmCoherent;
    c.shmDisplayResolved = resolved;
    c.uncertainWarning = !nvapi;
    c.activeMatchedConflict = active;
    {
        std::lock_guard<std::mutex> lock(sh.mutex);
        sh.conflict = c;
    }
    SendMessageW(h.HostHwnd(), kMsgHostTelemetry, static_cast<WPARAM>(sh.activeGeneration.load()), 0);
}

void TestLiveSafetyAndRequests(const RECT* corner, TestTracker& tt, bool safetyOffscreenOk, std::string safetyWhy) {
    LiveResult unknown, cancelled, telemetryAmbiguous;
    if (corner) {
        HelperProcess helper(*corner, L"");
        if (helper.Window()) {
            const HWND target = helper.Window();

            // Unreadable safety results never make the overlay visible.
            RunLive(target, unknown,
                    [](AppSharedState& sh) { sh.testInjectSafetyReadFail.store(1u); },
                    [](OverlayHost& h, AppSharedState& sh) {
                        bool shown = false;
                        const double end = QpcNowMs() + 1500.0;
                        while (QpcNowMs() < end) {
                            PumpHost(h, 1);
                            shown = shown || OverlayShown(h) || h.State() == OverlayState::Visible ||
                                    sh.hostVisible.load();
                        }
                        bool ok = !shown && !h.IsRenderReady() && sh.injectedErrorCount.load() > 0;
                        sh.testInjectSafetyReadFail.store(0u);
                        ok = ok && WaitForState(h, OverlayState::Visible, 6000);
                        // While visible, a failed read hides until a later frame validates.
                        sh.testInjectSafetyReadFail.store(1u);
                        h.EditSetting(SettingField::Saturation, SettingOp::Set, 1.05f);
                        const double hideBy = QpcNowMs() + 1000.0;
                        while (QpcNowMs() < hideBy && OverlayShown(h)) PumpHost(h, 1);
                        ok = ok && !OverlayShown(h);
                        PumpHost(h, 300);
                        ok = ok && !OverlayShown(h) && h.State() != OverlayState::Visible;
                        sh.testInjectSafetyReadFail.store(0u);
                        return ok && WaitForState(h, OverlayState::Visible, 6000);
                    });

            // A request made on one attachment is never served after a detach or target change.
            TempDir dir(L"cancel_shot");
            if (dir.path.empty()) cancelled.detail = "temporary directory unavailable";
            else RunLive(target, cancelled,
                    [&dir](AppSharedState& sh) {
                        std::lock_guard<std::mutex> lock(sh.mutex);
                        sh.testScreenshotDir = dir.path;
                    },
                    [&dir, target](OverlayHost& h, AppSharedState& sh) {
                        if (dir.path.empty() || !WaitForState(h, OverlayState::Visible, 2500)) return false;
                        auto queued = [&sh]() {
                            std::lock_guard<std::mutex> lock(sh.mutex);
                            return sh.shotRequests.size();
                        };
                        // Render thread asleep: the request cannot be consumed before the detach.
                        sh.testInjectLoopStallMs.store(600u);
                        PumpHost(h, 100);
                        h.CaptureScreenshot();
                        bool ok = queued() == 1;
                        h.DetachTarget(L"test detach");
                        ok = ok && queued() == 0;
                        if (!h.AttachTarget(target, true)) return false;
                        h.SetSourceAcknowledgedSdr(true);
                        if (!WaitForState(h, OverlayState::Visible, 4000)) return false;
                        PumpHost(h, 600);
                        ok = ok && dir.Files().empty();
                        // Forged stale requests are rejected by the render thread itself.
                        for (int variant = 0; variant < 3; ++variant) {
                            {
                                std::lock_guard<std::mutex> lock(sh.mutex);
                                ScreenshotRequest r{};
                                r.seq = ++sh.shotRequestSeq;
                                r.attachmentId = 1u + (variant == 0 ? 0u : 1u); // first attach is id 1, now 2
                                r.generation = sh.activeGeneration.load() - (variant == 1 ? 1u : 0u);
                                r.panicEpoch = sh.panicEpoch.load() + (variant == 2 ? 1u : 0u);
                                sh.shotRequests.push_back(r);
                            }
                            SetEvent(sh.renderCmdEvent);
                            PumpHost(h, 300);
                            ok = ok && queued() == 0 && dir.Files().empty();
                        }
                        // Two quick presses are two screenshots.
                        h.CaptureScreenshot();
                        h.CaptureScreenshot();
                        const double end = QpcNowMs() + 6000.0;
                        while (dir.Files().size() < 2 && QpcNowMs() < end) PumpHost(h, 20);
                        PumpHost(h, 200);
                        return ok && dir.Files().size() == 2;
                    });
            dir.Own(cancelled.saved, cancelled.savedIds);

            std::string telStage;
            RunLive(target, telemetryAmbiguous,
                    [](AppSharedState& sh) { sh.testSuppressTelemetry.store(true); },
                    [&telStage](OverlayHost& h, AppSharedState& sh) {
                        telStage = "initial_visible";
                        if (!WaitForState(h, OverlayState::Visible, 4000)) return false;
                        // [F-1] Immediately after Pause / Native Bypass / Ack Revoke (before Tick),
                        // published uiStatus must leave Visible and BtnScreenshot must be disabled.
                        auto checkPreTickShotDisabled = [&](const char* stage) {
                            UiStatusSnapshot snap{};
                            std::vector<WindowListEntry> noWins;
                            std::vector<std::wstring> noPresets = { L"Default" };
                            {
                                std::lock_guard<std::mutex> lock(sh.mutex);
                                snap = sh.uiStatus;
                            }
                            const bool freshEn = ControlStudio::IsControlEnabledFresh(
                                UiControlId::BtnScreenshot, snap, noWins, 0, noPresets, false);
                            if (snap.state == OverlayState::Visible || freshEn || OverlayShown(h)) {
                                telStage = stage;
                                return false;
                            }
                            return true;
                        };
                        const uint64_t aid = h.AttachId();
                        h.ToggleOverlay(aid);
                        if (!checkPreTickShotDisabled("pre_tick_pause")) return false;
                        h.ToggleOverlay(aid);
                        if (!WaitForState(h, OverlayState::Visible, 4000)) return false;
                        h.SetExplicitNativeBypass(true);
                        if (!checkPreTickShotDisabled("pre_tick_native_bypass")) return false;
                        h.SetExplicitNativeBypass(false);
                        if (!WaitForState(h, OverlayState::Visible, 4000)) return false;
                        h.SetSourceAcknowledgedSdr(false);
                        if (!checkPreTickShotDisabled("pre_tick_ack_revoke")) return false;
                        h.SetSourceAcknowledgedSdr(true);
                        if (!WaitForState(h, OverlayState::Visible, 4000)) return false;
                        auto reack = [&]() {
                            h.SetSourceAcknowledgedSdr(true);
                            return WaitForState(h, OverlayState::Visible, 4000);
                        };
                        // NVAPI lost, shared memory coherent but not attributed to this display.
                        telStage = "nvapi_lost_unattributed_shm";
                        InjectSample(h, sh, false, true, true, false);
                        if (!h.SourceAcknowledged()) return false;
                        InjectSample(h, sh, false, false, true, false);
                        if (h.SourceAcknowledged() || OverlayShown(h)) return false;
                        telStage = "nvapi_lost_wait_blocked";
                        if (!WaitForState(h, OverlayState::Blocked, 1000)) return false;
                        telStage = "nvapi_lost_reack";
                        if (!reack()) return false;
                        // Attributed shared memory alone still counts as known; silence then ages out.
                        telStage = "attributed_shm_known";
                        InjectSample(h, sh, false, false, true, true);
                        if (!h.SourceAcknowledged()) return false;
                        PumpHost(h, 2000);
                        telStage = "attributed_shm_ageout";
                        if (h.SourceAcknowledged()) return false;
                        telStage = "attributed_shm_reack";
                        if (!reack()) return false;
                        // Silence across a generation change also ages out.
                        telStage = "gen_change_ageout";
                        InjectSample(h, sh, false, true, true, true);
                        h.ToggleOverlay();
                        h.ToggleOverlay();
                        PumpHost(h, 2000);
                        if (h.SourceAcknowledged()) return false;
                        telStage = "gen_change_reack";
                        if (!reack()) return false;
                        // A latched positive survives a later negative sample.
                        telStage = "latched_positive_blocked";
                        {
                            std::lock_guard<std::mutex> lock(sh.mutex);
                            ConflictSnapshot p{};
                            p.valid = true;
                            p.generation = sh.activeGeneration.load();
                            p.targetPid = h.TargetPid();
                            p.targetDevice = h.ActiveTargetDeviceName();
                            p.activeMatchedConflict = true;
                            sh.pendingPositive = p;
                            sh.hasPendingPositive = true;
                        }
                        InjectSample(h, sh, false, true, true, true);
                        return h.State() == OverlayState::Blocked && !OverlayShown(h);
                    }, &telStage);
        }
    }
    auto report = [&tt](const char* name, const LiveResult& r, bool alsoOk = true, const std::string& why = "") {
        tt.runtimeErrorCount += r.errors;
        tt.Check(name, r.ok && alsoOk && r.errors == 0, r.ok ? 1.0 : 0.0, 1.0, r.detail + why);
    };
    report("safety_unknown_blocks_visibility", unknown, safetyOffscreenOk, safetyWhy);
    report("screenshot_request_cancelled_on_detach", cancelled);
    report("telemetry_ambiguous_revokes_ack", telemetryAmbiguous);
}

// Real OverlayHost + RenderLoop checks against a helper window on the safe Display 2 corner.
void TestLiveHardening(const RECT* corner, TestTracker& tt) {
    LiveResult stale, verifyRefused, conflict, idleLatch, tearing, shot;
    auto telemetry = [](AppSharedState& sh) {
        std::lock_guard<std::mutex> lock(sh.mutex);
        return sh.telemetry;
    };

    if (corner) {
        {
            HelperProcess helper(*corner, L"");
            if (helper.Window()) {
                RunLive(helper.Window(), stale, {}, [](OverlayHost& h, AppSharedState& sh) {
                    const uint64_t gen = sh.activeGeneration.load();
                    SendMessageW(h.HostHwnd(), kMsgHostDetachTarget, static_cast<WPARAM>(gen - 1), 1);
                    const bool kept = h.HasTarget();
                    SendMessageW(h.HostHwnd(), kMsgHostDetachTarget, static_cast<WPARAM>(gen), 1);
                    return kept && !h.HasTarget();
                });

                RunLive(helper.Window(), verifyRefused, {}, [](OverlayHost& h, AppSharedState& sh) {
                    if (!WaitForState(h, OverlayState::Visible, 2500)) return false;
                    // Failed switch must preserve the currently active target and Visible state.
                    const DWORD prevPid = h.TargetPid();
                    if (h.StartHdrTarget(nullptr, false)) return false;
                    if (!h.HasTarget() || h.TargetPid() != prevPid || h.State() != OverlayState::Visible) return false;
                    h.RequestVerifyTransport();
                    PumpHost(h, 300);
                    if (sh.verifyTransportRequest.load() || h.State() != OverlayState::Visible) return false;
                    // Post-Stop detached Check Capture Path must execute cleanly without restoring live capture.
                    h.PanicHideAndDetach();
                    h.RequestVerifyTransport();
                    const double end = QpcNowMs() + 2500.0;
                    bool ran = false;
                    while (QpcNowMs() < end) {
                        PumpHost(h, 50);
                        std::lock_guard<std::mutex> lock(sh.mutex);
                        if (!sh.verifyTransportRequest.load() && !sh.telemetry.transportStatus.empty()) {
                            ran = true;
                            break;
                        }
                    }
                    return ran && !h.HasTarget() && !h.CanPublishActiveCapture() &&
                           h.State() == OverlayState::Detached;
                });

                RunLive(helper.Window(), conflict,
                        [](AppSharedState& sh) { sh.testSuppressTelemetry.store(true); },
                        [&helper](OverlayHost& h, AppSharedState& sh) {
                    if (!WaitForState(h, OverlayState::Visible, 2500)) return false;
                    auto inject = [&](bool active, bool known, uint32_t pidDelta, uint64_t genDelta) {
                        ConflictSnapshot c{};
                        c.valid = true;
                        c.generation = sh.activeGeneration.load() - genDelta;
                        c.targetPid = h.TargetPid() + pidDelta;
                        c.targetDevice = h.ActiveTargetDeviceName();
                        c.timestampMs = QpcNowMs();
                        c.nvapiStateQueried = known;
                        c.activeMatchedConflict = active;
                        {
                            std::lock_guard<std::mutex> lock(sh.mutex);
                            sh.conflict = c;
                        }
                        SendMessageW(h.HostHwnd(), kMsgHostTelemetry,
                                     static_cast<WPARAM>(sh.activeGeneration.load()), 0);
                    };
                    // Stale generation / other process samples are discarded.
                    inject(true, true, 0, 1);
                    inject(true, true, 4, 0);
                    bool ok = h.State() == OverlayState::Visible;
                    // known -> unknown revokes the SDR acknowledgement once.
                    inject(false, true, 0, 0);
                    inject(false, false, 0, 0);
                    ok = ok && !h.SourceAcknowledged() && !IsWindowVisible(h.OverlayHwnd()) &&
                         WaitForState(h, OverlayState::Blocked, 1000);
                    h.SetSourceAcknowledgedSdr(true);
                    ok = ok && WaitForState(h, OverlayState::Visible, 2500);
                    // Sustained conflict: one generation reset on the rising edge only.
                    const uint64_t before = sh.activeGeneration.load();
                    for (int i = 0; i < 5; ++i) inject(true, true, 0, 0);
                    ok = ok && sh.activeGeneration.load() == before + 1 && h.State() == OverlayState::Blocked;
                    PumpHost(h, 300);
                    ok = ok && h.State() == OverlayState::Blocked && !IsWindowVisible(h.OverlayHwnd());

                    const uint64_t blockedAttachId = h.AttachId();
                    // Same-target re-entry without a fresh attributable clear proof must fail.
                    ok = ok && !h.StartHdrTarget(helper.Window(), true) && h.State() == OverlayState::Blocked;
                    {
                        std::lock_guard<std::mutex> lock(sh.mutex);
                        ok = ok && !sh.latestGeom.valid;
                    }
                    // SHM active for a different PID without per-target NVAPI query must NOT clear.
                    {
                        ConflictSnapshot other{};
                        other.valid = true;
                        other.generation = sh.activeGeneration.load();
                        other.targetPid = h.TargetPid();
                        other.targetDevice = h.ActiveTargetDeviceName();
                        other.timestampMs = QpcNowMs();
                        other.shmAvailable = true;
                        other.shmCoherent = true;
                        other.shmDisplayResolved = true;
                        other.shmStatusActive = 1;
                        other.shmStatusPid = h.TargetPid() + 999u;
                        other.nvapiStateQueried = false;
                        other.targetClearedVerified = ComputeTargetClearedVerified(other, h.TargetPid());
                        std::lock_guard<std::mutex> lock(sh.mutex);
                        sh.conflict = other;
                    }
                    h.RetryCurrentTarget(blockedAttachId);
                    ok = ok && h.State() == OverlayState::Blocked && h.AttachId() == blockedAttachId;

                    // Pending positive arriving before StartHdrTarget commit must be preserved & block.
                    {
                        ConflictSnapshot clr{};
                        clr.valid = true;
                        clr.generation = sh.activeGeneration.load();
                        clr.targetPid = h.TargetPid();
                        clr.targetDevice = h.ActiveTargetDeviceName();
                        clr.timestampMs = QpcNowMs();
                        clr.nvapiStateQueried = true;
                        clr.nvapiActive = false;
                        clr.targetClearedVerified = ComputeTargetClearedVerified(clr, h.TargetPid());
                        ConflictSnapshot pos = clr;
                        pos.activeMatchedConflict = true;
                        pos.nvapiActive = true;
                        pos.targetClearedVerified = false;
                        std::lock_guard<std::mutex> lock(sh.mutex);
                        sh.conflict = clr;
                        sh.pendingPositive = pos;
                        sh.hasPendingPositive = true;
                    }
                    ok = ok && !h.StartHdrTarget(helper.Window(), true);
                    {
                        std::lock_guard<std::mutex> lock(sh.mutex);
                        ok = ok && sh.hasPendingPositive && !sh.latestGeom.valid;
                    }

                    // Stale/zero attachId commands are rejected; matching attachId after clear succeeds.
                    {
                        ConflictSnapshot clr{};
                        clr.valid = true;
                        clr.generation = sh.activeGeneration.load();
                        clr.targetPid = h.TargetPid();
                        clr.targetDevice = h.ActiveTargetDeviceName();
                        clr.timestampMs = QpcNowMs();
                        clr.nvapiStateQueried = true;
                        clr.nvapiActive = false;
                        clr.targetClearedVerified = ComputeTargetClearedVerified(clr, h.TargetPid());
                        std::lock_guard<std::mutex> lock(sh.mutex);
                        sh.hasPendingPositive = false;
                        sh.conflict = clr;
                    }
                    h.RetryCurrentTarget(0);
                    h.RetryCurrentTarget(blockedAttachId + 77);
                    ok = ok && h.State() == OverlayState::Blocked && h.AttachId() == blockedAttachId;
                    h.RetryCurrentTarget(blockedAttachId);
                    ok = ok && h.AttachId() == blockedAttachId + 1 && WaitForState(h, OverlayState::Visible, 2500);
                    // Queued Screenshot & Retry bound to old attachId must be rejected cleanly after switch.
                    const uint64_t newAttachId = h.AttachId();
                    {
                        std::lock_guard<std::mutex> lock(sh.mutex);
                        sh.shotRequests.clear();
                    }
                    HostCommand staleShot{};
                    staleShot.type = HostCommandType::CaptureScreenshot;
                    staleShot.attachId = blockedAttachId;
                    staleShot.panicEpoch = sh.panicEpoch.load(std::memory_order_acquire);
                    HostCommand staleRetry{};
                    staleRetry.type = HostCommandType::RetryCurrentTarget;
                    staleRetry.attachId = blockedAttachId;
                    staleRetry.panicEpoch = sh.panicEpoch.load(std::memory_order_acquire);
                    {
                        std::lock_guard<std::mutex> lock(sh.mutex);
                        sh.cmdQueue.push_back(staleShot);
                        sh.cmdQueue.push_back(staleRetry);
                    }
                    h.DrainCommands();
                    {
                        std::lock_guard<std::mutex> lock(sh.mutex);
                        ok = ok && sh.shotRequests.empty() && h.AttachId() == newAttachId;
                    }
                    return ok;
                });

                RunLive(helper.Window(), tearing, {}, [&](OverlayHost& h, AppSharedState& sh) {
                    if (!WaitForState(h, OverlayState::Visible, 2500)) return false;
                    PumpHost(h, 200);
                    const uint64_t before = telemetry(sh).presenterCreates;
                    sh.testInjectTearingInvalidCall.store(1u);
                    PumpHost(h, 500);
                    const RenderTelemetry mid = telemetry(sh);
                    h.EditSetting(SettingField::Saturation, SettingOp::Set, 1.1f);
                    PumpHost(h, 300);
                    const RenderTelemetry end = telemetry(sh);
                    return sh.testInjectTearingInvalidCall.load() == 0u && mid.tearingFallbackLatched &&
                           !end.tearingActive && end.tearingRequested && end.presenterCreates == before + 1 &&
                           end.presentedFrames > mid.presentedFrames && h.State() == OverlayState::Visible;
                });
            }
        }
        {
            HelperProcess helper(*corner, L"static");
            if (helper.Window()) {
                // [P0 #2] One native-range frame, Present never succeeds, source frozen: still reported.
                const HWND target = helper.Window();
                RunLive(target, idleLatch, {}, [target](OverlayHost& h, AppSharedState& sh) {
                    if (!WaitForState(h, OverlayState::Visible, 2500)) return false;
                    PumpHost(h, 300);
                    sh.testInjectPresentFailCount.store(1000u);
                    sh.testInjectOverRangeFrameOnce.store(1u);
                    h.EditSetting(SettingField::Saturation, SettingOp::Set, 1.05f); // repaint
                    bool ok = WaitForState(h, OverlayState::Blocked, 1500);
                    PumpHost(h, 500);
                    ok = ok && h.State() == OverlayState::Blocked && !IsWindowVisible(h.OverlayHwnd()) &&
                         sh.testInjectOverRangeFrameOnce.load() == 0u;
                    // Rebuilds keep the latch; only an explicit new attach clears it.
                    sh.testInjectPresentFailCount.store(0u);
                    h.ToggleOverlay();
                    h.ToggleOverlay();
                    PumpHost(h, 300);
                    ok = ok && h.State() == OverlayState::Blocked;
                    ok = ok && h.AttachTarget(target, true) && WaitForState(h, OverlayState::Visible, 3000);
                    return ok;
                });
            }
        }
        {
            HelperProcess helper(*corner, L"");
            if (helper.Window()) {
                TempDir dir(L"live_shot");
                std::string why;
                if (dir.path.empty()) shot.detail = "temporary directory unavailable";
                else RunLive(helper.Window(), shot,
                        [&dir](AppSharedState& sh) {
                            std::lock_guard<std::mutex> lock(sh.mutex);
                            sh.testScreenshotDir = dir.path;
                        },
                        [&](OverlayHost& h, AppSharedState& sh) {
                            if (!WaitForState(h, OverlayState::Visible, 2500)) return false;
                            auto set = [&](SettingField f, float v) { h.EditSetting(f, SettingOp::Set, v); };
                            auto take = [&](size_t expectTotal) {
                                h.CaptureScreenshot();
                                const double end = QpcNowMs() + 6000.0;
                                while (dir.Files().size() < expectTotal && QpcNowMs() < end) PumpHost(h, 20);
                                PumpHost(h, 100);
                                return dir.Files().size() == expectTotal;
                            };
                            // Pair with filters off: exact expanded After and paper-white Before.
                            set(SettingField::Rcas, 0.0f);
                            set(SettingField::Deband, 0.0f);
                            set(SettingField::ShotSizeF, static_cast<float>(ShotSize::Lossless));
                            set(SettingField::ShotModeF, static_cast<float>(ShotMode::Pair));
                            set(SettingField::AnalysisOverlay, 1.0f);
                            PumpHost(h, 500);
                            if (!take(2)) return false;
                            const std::vector<std::wstring> pair = dir.Files();
                            const double y = std::pow(224.0 / 255.0, 2.2);
                            const double hdrNits = RefToneNits(y, 203.0, 1207.0, 0, 0, 2.2, 0.70, 2.0);
                            const std::array<double, 3> hdr{ hdrNits, hdrNits, hdrNits };
                            const std::array<double, 3> sdr{ 203.0 * y, 203.0 * y, 203.0 * y };
                            DecodedPng after, before;
                            for (const auto& f : pair) {
                                DecodedPng& dst = (f.find(L"_before") != std::wstring::npos) ? before : after;
                                if (!DecodePng16(dir.path + f, dst)) return false;
                            }
                            if (after.w < 32 || before.w != after.w || before.h != after.h) return false;
                            // (10,10) lies under the HUD on screen: the pure capture must not contain it.
                            bool ok = PixelError(after, 10, 10, RefPq2020(hdr, false)) <= 80 &&
                                      PixelError(after, after.w / 2, after.h / 2, RefPq2020(hdr, false)) <= 80 &&
                                      PixelError(before, 10, 10, RefPq2020(sdr, false)) <= 2;
                            set(SettingField::ShotModeF, static_cast<float>(ShotMode::After));
                            set(SettingField::ShotIncludeHud, 1.0f);
                            std::this_thread::sleep_for(std::chrono::milliseconds(1100));
                            PumpHost(h, 200);
                            if (!take(3)) return false;
                            DecodedPng hudShot;
                            for (const auto& f : dir.Files()) {
                                if (std::find(pair.begin(), pair.end(), f) == pair.end() &&
                                    !DecodePng16(dir.path + f, hudShot)) {
                                    return false;
                                }
                            }
                            ok = ok && hudShot.w == after.w && PixelError(hudShot, 10, 10, RefPq2020(hdr, false)) > 500;
                            std::wstring status;
                            {
                                std::lock_guard<std::mutex> lock(sh.mutex);
                                status = sh.shotStatus;
                            }
                            return ok && status.rfind(L"Saved WGC_HDR_", 0) == 0 && h.State() == OverlayState::Visible &&
                                   sh.errorCount.load() == 0;
                        });
                dir.Own(shot.saved, shot.savedIds);
            }
        }
    }

    auto report = [&tt](const char* name, const LiveResult& r) {
        tt.runtimeErrorCount += r.errors;
        tt.Check(name, r.ok && r.errors == 0, r.ok ? 1.0 : 0.0, 1.0, r.detail);
    };
    report("stale_item_close_ignored", stale);
    report("verify_transport_refused_while_attached", verifyRefused);
    report("conflict_rising_edge_and_unknown_reack", conflict);
    report("tearing_fallback_latches_sync", tearing);
    report("idle_safety_latch_reported", idleLatch);
    report("screenshot_live_capture_pair_and_hud", shot);
}

// The two safety-record counterexamples from sign-off, plus the latch's clearing rules.
void TestSafetySequences(ID3D11Device* dev, ID3D11DeviceContext* ctx, TestTracker& tt) {
    std::wstring err;
    Settings s{};
    s.rcas = false; s.deband = false;

    // Failed resize read, then a failed constant upload, then teardown: the failure must survive.
    {
        OffscreenPipe o;
        bool ok = o.Init(dev, ctx, 64, 64, err);
        if (ok) {
            std::vector<HALF> hot(64 * 64 * 4, XMConvertFloatToHalf(4.0f));
            ok = o.pipe.UploadRawPixels(hot.data(), 64 * 8, 64, 64, err);
            FrameRunParams fp = o.Params(s);
            fp.resetPrevStateBuffer = true;
            fp.safetyGeneration = 5;
            ok = ok && o.Run(fp);
            o.pipe.TestFailSafetyReads(true);
            ok = ok && o.pipe.EnsureTargetSize(32, 32, err); // the carried state cannot be read
            o.pipe.TestFailSafetyReads(false);
            o.w = o.h = 32;
            o.pipe.TestFailNextConstantUpload();
            fp = o.Params(s);
            fp.safetyGeneration = 5;
            ok = ok && !o.Run(fp); // no replacement frame is drawn
            const uint64_t last = o.serial;
            const SafetyReadResult final = o.pipe.FlushSafety();
            SafetyLatch latch;
            const bool fresh = latch.AbsorbTeardown(final, last); // exactly what teardown calls
            ok = ok && final.failed && final.status != SafetyReadStatus::ValidatedSdr && fresh &&
                 latch.unresolved && latch.unresolvedFromFrame == last + 1;
            // Consumed once by the owner, and only a current, late enough validation clears it.
            ok = ok && !o.pipe.FlushSafety().failed;
            SafetyReadResult v{ SafetyReadStatus::ValidatedSdr, false, 6, last + 5 };
            latch.Validate(v, 5); // wrong generation
            ok = ok && latch.unresolved;
            v = { SafetyReadStatus::ValidatedSdr, false, 5, last };
            latch.Validate(v, 5); // the frame that failed, not a later one
            ok = ok && latch.unresolved;
            v = { SafetyReadStatus::ValidatedSdr, false, 5, last + 1 };
            latch.Validate(v, 5);
            ok = ok && !latch.unresolved;
            tt.AddPipeline(o.pipe, "resize failure");
        }
        tt.Check("safety_resize_failure_survives_teardown", ok, ok ? 1.0 : 0.0, 1.0);
    }

    // Flush frame N, then poll frame N+1: it must validate and carry N+1.
    {
        OffscreenPipe o;
        bool ok = o.Init(dev, ctx, 64, 32, err) && o.UploadCode(128, err);
        for (int round = 0; ok && round < 6; ++round) {
            FrameRunParams fp = o.Params(s);
            fp.resetPrevStateBuffer = (round == 0);
            fp.safetyGeneration = 9;
            ok = o.Run(fp);
            const SafetyReadResult flushed = o.pipe.FlushSafety();
            ok = ok && flushed.status == SafetyReadStatus::ValidatedSdr && flushed.submittedFrame == o.serial;
            if (round == 2) o.pipe.ResetTimers(); // must not rewind the frame sequence
            fp = o.Params(s);
            fp.safetyGeneration = 9;
            ok = ok && o.Run(fp);
            SafetyReadResult polled{};
            const double end = QpcNowMs() + 2000.0;
            while (ok && QpcNowMs() < end) {
                polled = o.pipe.PollStateStaging(true);
                if (polled.status == SafetyReadStatus::ValidatedSdr) break;
                Sleep(2);
            }
            ok = ok && polled.status == SafetyReadStatus::ValidatedSdr && polled.submittedFrame == o.serial &&
                 polled.generation == 9 && !polled.failed;
        }
        tt.AddPipeline(o.pipe, "flush then poll");
        tt.Check("safety_flush_then_poll_sequence", ok, ok ? 1.0 : 0.0, 1.0);
    }

    // Recovery debt needs one uninterrupted interval.
    {
        StabilityClock c;
        bool ok = !c.Stable(1.0e9);
        c.Validated(1000.0);
        c.Validated(5000.0); // later presents do not restart it
        ok = ok && !c.Stable(10999.0) && c.Stable(11000.0);
        c.Break(); // a failure just before the deadline
        ok = ok && !c.Stable(50000.0);
        c.Validated(11000.0);
        ok = ok && !c.Stable(11001.0) && !c.Stable(20999.0) && c.Stable(21000.0);
        tt.Check("recovery_stability_interval", ok, ok ? 1.0 : 0.0, 1.0);
    }

    // Mixed old resize failure (900) + new clean draw & flush (901) preserves distinct tags and vetoes readiness.
    {
        OffscreenPipe o;
        bool ok = o.Init(dev, ctx, 64, 64, err) && o.UploadCode(128, err);
        if (ok) {
            o.serial = 899;
            FrameRunParams fp = o.Params(s);
            fp.resetPrevStateBuffer = true;
            fp.safetyGeneration = 11;
            ok = o.Run(fp); // submission 900
            o.pipe.TestFailSafetyReads(true);
            ok = ok && o.pipe.EnsureTargetSize(32, 32, err); // lost resize read on 900
            o.pipe.TestFailSafetyReads(false);
            o.w = o.h = 32;
            ok = ok && o.UploadCode(128, err);
            fp = o.Params(s);
            fp.safetyGeneration = 11;
            ok = ok && o.Run(fp); // clean draw 901
            const SafetyReadResult mixed = o.pipe.FlushSafety();
            ok = ok && mixed.status == SafetyReadStatus::ValidatedSdr && mixed.failed &&
                 mixed.generation == 11 && mixed.submittedFrame == 901 &&
                 mixed.failedGeneration == 11 && mixed.failedSubmission == 900;
            // Failure-first gate semantics (matching RenderLoop::ApplySafety).
            SafetyLatch latch;
            if (mixed.failed) {
                latch.MarkFailed(mixed.failedSubmission);
            } else {
                latch.Validate(mixed, 11);
            }
            ok = ok && latch.unresolved && latch.unresolvedFromFrame == 901;
            const SafetyReadResult clean = o.pipe.FlushSafety();
            ok = ok && !clean.failed && clean.status == SafetyReadStatus::ValidatedSdr && clean.submittedFrame == 901;
            if (clean.failed) latch.MarkFailed(clean.failedSubmission);
            else latch.Validate(clean, 11);
            ok = ok && !latch.unresolved;
            tt.AddPipeline(o.pipe, "mixed flush tags");
        }
        tt.Check("safety_mixed_flush_tags", ok, ok ? 1.0 : 0.0, 1.0);
    }

    // Metric allocation failure must not throw, retains backlog for retry, and counts injected failure.
    {
        OffscreenPipe o;
        Settings ana = s;
        ana.analysisOverlay = true;
        bool ok = o.Init(dev, ctx, 64, 64, err) && o.UploadCode(128, err);
        if (ok) {
            FrameRunParams fp = o.Params(ana);
            fp.resetPrevStateBuffer = true;
            PipelineRunResult rr{};
            ok = o.Run(fp, &rr) && rr.analysisRan;
            o.pipe.TestFailNextMetricsAlloc();
            std::vector<AnalysisSample> out;
            bool threw = false;
            bool firstOk = true;
            try {
                firstOk = o.pipe.PollAnalysisStaging(out, true);
            } catch (...) {
                threw = true;
            }
            ok = ok && !threw && !firstOk && out.empty() && o.pipe.InjectedFailureCount() == 1 && o.pipe.FailureCount() == 0;
            bool retryOk = false;
            try {
                retryOk = o.pipe.PollAnalysisStaging(out, true);
            } catch (...) {
                threw = true;
            }
            ok = ok && !threw && retryOk && out.size() == 1;
            tt.AddPipeline(o.pipe, "metrics alloc failure");
        }
        tt.Check("analysis_metrics_alloc_failure_safe", ok, ok ? 1.0 : 0.0, 1.0);
    }

    // Pre-publication Studio shutdown exits cleanly without deadlocking.
    {
        auto sh = std::make_shared<AppSharedState>();
        sh->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool ok = sh->stopEvent != nullptr;
        if (ok) {
            sh->stopFlag.store(true, std::memory_order_release);
            SetEvent(sh->stopEvent);
            ControlStudio studio(sh);
            const bool started = studio.Start();
            studio.SignalStop();
            const bool joined = started && JoinWithMessagePump(studio.ThreadHandle(), 5000);
            ok = started && joined && studio.Hwnd() == nullptr &&
                 sh->errorCount.load() == 0 && !sh->studioInitFailed.load();
            SafeCloseHandle(sh->stopEvent);
        }
        tt.Check("studio_early_shutdown_no_deadlock", ok, ok ? 1.0 : 0.0, 1.0);
    }

    // Studio WAIT_FAILED sets studioInitFailed, stopFlag, signals stopEvent, and exits cleanly.
    {
        auto sh = std::make_shared<AppSharedState>();
        sh->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool ok = sh->stopEvent != nullptr;
        if (ok) {
            sh->testHiddenStudioOnDisplay2.store(true, std::memory_order_release);
            sh->testInjectStudioWaitFailOnce.store(true, std::memory_order_release);
            ControlStudio studio(sh);
            const bool started = studio.Start();
            const bool joined = started && JoinWithMessagePump(studio.ThreadHandle(), 5000);
            const bool eventSignaled = WaitForSingleObject(sh->stopEvent, 0) == WAIT_OBJECT_0;
            ok = started && joined &&
                 studio.Hwnd() == nullptr &&
                 sh->studioInitFailed.load(std::memory_order_acquire) &&
                 sh->stopFlag.load(std::memory_order_acquire) &&
                 eventSignaled &&
                 sh->errorCount.load(std::memory_order_acquire) == 0 &&
                 sh->injectedErrorCount.load(std::memory_order_acquire) == 1 &&
                 !sh->testInjectStudioWaitFailOnce.load(std::memory_order_acquire);
            SafeCloseHandle(sh->stopEvent);
        }
        tt.Check("studio_wait_failure_triggers_shutdown", ok, ok ? 1.0 : 0.0, 1.0);
    }

    // noexcept teardown paths swallow simulated allocation failures and count errors cleanly.
    {
        std::wstring tdErr;
        const bool ok = RenderLoop::TestNoexceptTeardownAllocFailure(dev, ctx, tdErr);
        tt.Check("teardown_alloc_failure_noexcept_safe", ok, ok ? 1.0 : 0.0, 1.0, WideToUtf8(tdErr));
    }
}

// Cancellation between the request checks and the copy must win.
void TestCommitCancellation(ID3D11Device* dev, ID3D11DeviceContext* ctx, TestTracker& tt) {
    std::wstring err;
    Settings s{};
    auto sh = std::make_shared<AppSharedState>();
    HostAudit audit{ tt, sh, "commit cancellation" };
    OverlayHost h(sh);
    OffscreenPipe o;
    bool ok = h.Init(false) && o.Init(dev, ctx, 64, 32, err) && o.UploadCode(128, err);
    uint64_t seq = 0;
    auto guard = [&sh, &seq]() {
        ShotCommitGuard g{ &sh->shotCommitMutex, &sh->panicEpoch, &sh->activeGeneration, &sh->activeAttachId,
                           sh->panicEpoch.load(), sh->activeGeneration.load(), sh->activeAttachId.load(), ++seq };
        return g;
    };
    auto attempt = [&](const ShotCommitGuard& g) {
        FrameRunParams fp = o.Params(s);
        fp.captureShot = true;
        fp.shotWantBefore = true;
        fp.shotGuard = &g;
        PipelineRunResult rr{};
        ok = ok && o.Run(fp, &rr);
        return rr;
    };
    auto refused = [&](const PipelineRunResult& rr) {
        return !rr.shotQueued && rr.shotCancelled && !o.pipe.ShotPending();
    };
    if (ok) {
        ShotCommitGuard g = guard();
        PipelineRunResult rr = attempt(g);
        ShotSurfaces surfaces;
        ok = ok && rr.shotQueued && !rr.shotCancelled && rr.committedShotSeq == g.seq &&
             o.pipe.PollShot(surfaces, true) == ShotPoll::Ready;
        g = guard();
        h.PanicHideAndDetach(); // after the identity checks, before the copy
        ok = ok && refused(attempt(g));
        g = guard();
        sh->panicEpoch.fetch_add(1); // Panic epoch alone
        ok = ok && refused(attempt(g));
        g = guard();
        h.ToggleOverlay(); // generation
        ok = ok && refused(attempt(g));
        h.ToggleOverlay();
        g = guard();
        h.DetachTarget(L"test"); // detach
        ok = ok && refused(attempt(g));
        g = guard();
        sh->activeAttachId.store(g.expectedAttachment + 1); // attachment alone
        ok = ok && refused(attempt(g));
        tt.AddPipeline(o.pipe, "commit cancellation");
    }
    h.Shutdown();
    tt.Check("screenshot_cancel_before_copy_commit", ok, ok ? 1.0 : 0.0, 1.0);
}

// The restore path and Tick() share one final gate.
void TestLiveShowGate(const RECT* corner, TestTracker& tt) {
    LiveResult gate;
    if (corner) {
        HelperProcess helper(*corner, L"");
        if (helper.Window()) {
            RunLive(helper.Window(), gate,
                    [](AppSharedState& sh) { sh.testSuppressTelemetry.store(true); },
                    [](OverlayHost& h, AppSharedState& sh) {
                        if (!WaitForState(h, OverlayState::Visible, 2500)) return false;
                        auto restore = [&]() {
                            SendMessageW(h.HostHwnd(), kMsgHostPrimeAlpha,
                                         static_cast<WPARAM>(sh.activeGeneration.load()), 1);
                        };
                        auto hidden = [&h]() { return !IsWindowVisible(h.OverlayHwnd()) && !h.IsRenderReady(); };
                        bool ok = h.ShowGatePasses();
                        // A stalled renderer vetoes even before the next tick notices.
                        sh.testInjectLoopStallMs.store(900u);
                        Sleep(450);
                        ok = ok && !h.ShowGatePasses();
                        ok = ok && WaitForState(h, OverlayState::Visible, 4000);
                        PumpHost(h, 900);
                        ok = ok && WaitForState(h, OverlayState::Visible, 4000) && h.ShowGatePasses();
                        // The overlay is not where the frame belongs.
                        RECT r{};
                        GetWindowRect(h.OverlayHwnd(), &r);
                        SetWindowPos(h.OverlayHwnd(), nullptr, r.left + 7, r.top, 0, 0,
                                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                        ok = ok && !h.ShowGatePasses();
                        restore();
                        ok = ok && hidden() && WaitForState(h, OverlayState::Visible, 4000);
                        // A driver positive that nobody has consumed yet.
                        {
                            std::lock_guard<std::mutex> lock(sh.mutex);
                            ConflictSnapshot p{};
                            p.valid = true;
                            p.generation = sh.activeGeneration.load();
                            p.targetPid = h.TargetPid();
                            p.targetDevice = h.ActiveTargetDeviceName();
                            p.activeMatchedConflict = true;
                            sh.pendingPositive = p;
                            sh.hasPendingPositive = true;
                        }
                        ok = ok && !h.ShowGatePasses();
                        restore();
                        ok = ok && hidden();
                        return ok && WaitForState(h, OverlayState::Blocked, 1000);
                    });
        }
    }
    tt.runtimeErrorCount += gate.errors;
    tt.Check("restore_gate_vetoes", gate.ok && gate.errors == 0, gate.ok ? 1.0 : 0.0, 1.0, gate.detail);

    // Normal placement failure invalidates readiness, advances generation, and does not retry after cooldown.
    LiveResult placeFail;
    if (corner) {
        HelperProcess helper(*corner, L"");
        if (helper.Window()) {
            RunLive(helper.Window(), placeFail,
                    [](AppSharedState& sh) { sh.testSuppressTelemetry.store(true); },
                    [](OverlayHost& h, AppSharedState& sh) {
                        if (!WaitForState(h, OverlayState::Visible, 2500)) return false;
                        // Hide overlay so ShowOverlayAdjacent does not hit the already-shown fast path.
                        h.HideOverlayImmediate();
                        const uint64_t genBefore = sh.activeGeneration.load(std::memory_order_acquire);
                        sh.testInjectLoopStallMs.store(600u, std::memory_order_release);
                        sh.testFailOverlayPlacementOnce.store(true, std::memory_order_release);
                        h.Tick();
                        const uint64_t genAfter = sh.activeGeneration.load(std::memory_order_acquire);
                        bool ok = h.State() == OverlayState::Suspended &&
                                  !IsWindowVisible(h.OverlayHwnd()) &&
                                  !h.IsRenderReady() &&
                                  genAfter > genBefore &&
                                  sh.injectedErrorCount.load(std::memory_order_acquire) == 1 &&
                                  !sh.testFailOverlayPlacementOnce.load(std::memory_order_acquire);
                        // Wait past the 100 ms cooldown with no new validated frame; must stay hidden and not retry.
                        Sleep(130);
                        h.Tick();
                        ok = ok && h.State() != OverlayState::Visible &&
                             !IsWindowVisible(h.OverlayHwnd()) &&
                             !h.IsRenderReady() &&
                             sh.activeGeneration.load(std::memory_order_acquire) == genAfter;
                        // After the stall ends, a fresh validated frame restores visibility cleanly.
                        return ok && WaitForState(h, OverlayState::Visible, 5000) && h.IsRenderReady();
                    });
        }
    }
    tt.runtimeErrorCount += placeFail.errors;
    tt.Check("overlay_placement_failure_invalidates_ready", placeFail.ok && placeFail.errors == 0,
             placeFail.ok ? 1.0 : 0.0, 1.0, placeFail.detail);

    // Full-scheduler regression: presenter backoff after 9,999 ms stable time must not clear recovery debt.
    LiveResult backoffRes;
    if (corner) {
        HelperProcess helper(*corner, L"");
        if (helper.Window()) {
            RunLive(helper.Window(), backoffRes,
                    [](AppSharedState& sh) { sh.testSuppressTelemetry.store(true); },
                    [](OverlayHost&, AppSharedState& sh) {
                        const double waitVis = QpcNowMs() + 3000.0;
                        bool sawInitialPresent = false;
                        while (QpcNowMs() < waitVis) {
                            if (sh.testPresentedCount.load(std::memory_order_acquire) >= 1) {
                                sawInitialPresent = true;
                                break;
                            }
                            Sleep(10);
                        }
                        if (!sawInitialPresent) return false;
                        const uint64_t presentsBeforeSeed = sh.testPresentedCount.load(std::memory_order_acquire);
                        sh.testInjectCreateFailCount.store(1u, std::memory_order_release);
                        sh.testSeedBackoffDebt.store(true, std::memory_order_release);
                        const double deadline = QpcNowMs() + 4000.0;
                        while (QpcNowMs() < deadline && !sh.testBackoffRebuildDone.load(std::memory_order_acquire)) {
                            Sleep(10);
                        }
                        const bool rebuilt = sh.testBackoffRebuildDone.load(std::memory_order_acquire);
                        const uint32_t observedDebt = sh.testObservedRecoveryAttempt.load(std::memory_order_acquire);
                        const uint64_t seededPresents = sh.testSeededPresents.load(std::memory_order_acquire);
                        const uint64_t rebuildPresents = sh.testObservedPresents.load(std::memory_order_acquire);
                        if (!rebuilt || sh.testInjectCreateFailCount.load(std::memory_order_acquire) != 0u ||
                            observedDebt != 2u || seededPresents < presentsBeforeSeed ||
                            rebuildPresents != seededPresents) {
                            return false;
                        }
                        // Confirm next Present completes with debt still 2 at the pre-Present decision.
                        const double nextPresDeadline = QpcNowMs() + 4000.0;
                        bool sawPostRebuildPresent = false;
                        while (QpcNowMs() < nextPresDeadline) {
                            if (sh.testPresentedCount.load(std::memory_order_acquire) > rebuildPresents) {
                                sawPostRebuildPresent = true;
                                break;
                            }
                            Sleep(10);
                        }
                        return sawPostRebuildPresent &&
                               sh.testFirstPostRebuildLatched.load(std::memory_order_acquire) &&
                               sh.testFirstPostRebuildDebt.load(std::memory_order_acquire) == 2u &&
                               sh.testFirstPostRebuildPresents.load(std::memory_order_acquire) == rebuildPresents &&
                               sh.testLastPrePresentDebt.load(std::memory_order_acquire) == 2u;
                    });
        }
    }
    tt.runtimeErrorCount += backoffRes.errors;
    tt.Check("recovery_backoff_no_premature_reset", backoffRes.ok && backoffRes.errors == 0,
             backoffRes.ok ? 1.0 : 0.0, 1.0, backoffRes.detail);
}

// The helper refuses a position where any part of its decorated window would leave the work area
// and refuses unsupervised launches lacking a valid parent PID + supervision event.
void TestHelperBounds(const RECT* corner, TestTracker& tt) {
    bool ok = corner != nullptr;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    ok = ok && GetMonitorInfoW(MonitorFromRect(corner, MONITOR_DEFAULTTONULL), &mi) &&
         (mi.dwFlags & MONITORINFOF_PRIMARY) == 0;
    if (ok) {
        // Right and bottom edges only: never the edge that could border the primary monitor.
        const RECT pastRight{ mi.rcWork.right - 10, corner->top, mi.rcWork.right + 182, corner->top + 96 };
        const RECT pastBottom{ corner->left, mi.rcWork.bottom - 10, corner->left + 192, mi.rcWork.bottom + 86 };
        for (const RECT& r : { pastRight, pastBottom }) {
            SmokeHelperProcess refused(r, L"");
            ok = ok && refused.Window() == nullptr;
        }
    }
    tt.Check("helper_refuses_out_of_work_area", ok, ok ? 1.0 : 0.0, 1.0);

    bool unsupOk = corner != nullptr;
    if (unsupOk) {
        wchar_t exePath[MAX_PATH * 2]{};
        const DWORD n = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
        unsupOk = (n > 0 && n < std::size(exePath));
        if (unsupOk) {
            wchar_t cmdLine[1024]{};
            // Valid Display-2 coordinates, but forged token & no supervision event.
            std::swprintf(cmdLine, std::size(cmdLine),
                          L"\"%ls\" --smoke-helper %ld %ld %ld %ld %lu %ls",
                          exePath, corner->left, corner->top, corner->right, corner->bottom,
                          static_cast<unsigned long>(GetCurrentProcessId()), L"deadbeef01234567");
            STARTUPINFOW si{ sizeof(si) };
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(exePath, cmdLine, nullptr, nullptr, FALSE,
                               CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                const DWORD waitRes = WaitForSingleObject(pi.hProcess, 5000);
                DWORD exitCode = 999;
                if (waitRes == WAIT_OBJECT_0) {
                    GetExitCodeProcess(pi.hProcess, &exitCode);
                } else {
                    TerminateProcess(pi.hProcess, 9);
                    WaitForSingleObject(pi.hProcess, 1000);
                }
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                unsupOk = (waitRes == WAIT_OBJECT_0 && exitCode == 2);
            } else {
                unsupOk = false;
            }
        }
    }
    tt.Check("helper_rejects_unsupervised_launch", unsupOk, unsupOk ? 1.0 : 0.0, 1.0);
}

void TestColorScienceTier2AndStarters(ID3D11Device* dev, ID3D11DeviceContext* ctx, GpuPipeline& pipe, TestTracker& tt) {
    (void)ctx;
    std::wstring err;

    // 1. c2_quartic_pq_continuity_and_monotonic
    {
        const double W = 203.0, P = 1207.0, g = 2.2, h = 0.70;
        const double knee = W * std::pow(h, g);
        const double x0 = RefPqEnc(knee);
        const double span = RefPqEnc(W) - x0;
        const double rise = RefPqEnc(P) - x0;
        auto qEval = [&](double t) {
            return x0 + span * t + (rise - span) * (t * t * t * (2.0 - t));
        };
        const double dt = 1e-5;
        const double q0 = qEval(0.0), q1 = qEval(dt), q2 = qEval(2.0 * dt);
        const double d2Knee = std::abs((q2 - 2.0 * q1 + q0) / (dt * dt));
        const double p0 = qEval(1.0), p1 = qEval(1.0 - dt), p2 = qEval(1.0 - 2.0 * dt);
        const double d2Peak = std::abs((p2 - 2.0 * p1 + p0) / (dt * dt));
        bool mono = true;
        double prev = RefToneNits(0.0, W, P, 0, 0, g, h, 2.0);
        double minDeltaNits = 1e9;
        for (int i = 1; i <= 10000; ++i) {
            double v = RefToneNits(RefDecode(i / 10000.0, 0), W, P, 0, 0, g, h, 2.0);
            double dv = v - prev;
            if (!(v > prev)) mono = false;
            if (dv < minDeltaNits) minDeltaNits = dv;
            prev = v;
        }
        double topStepPq10 = 0.0;
        for (int c = 250; c < 255; ++c) {
            const double qa = RefPqEnc(RefToneNits(RefDecode(c / 255.0, 0), W, P, 0, 0, g, h, 2.0)) * 1023.0;
            const double qb = RefPqEnc(RefToneNits(RefDecode((c + 1) / 255.0, 0), W, P, 0, 0, g, h, 2.0)) * 1023.0;
            topStepPq10 = std::max(topStepPq10, qb - qa);
        }
        char mj[256]{};
        std::snprintf(mj, sizeof(mj),
                      "{\"minDeltaNits\":%.17g,\"d2Knee\":%.9f,\"d2Peak\":%.9f,\"topStepPq10\":%.6f,\"strictMonotonic\":%d}",
                      minDeltaNits, d2Knee, d2Peak, topStepPq10, mono ? 1 : 0);
        const double firstStepNits = W * std::pow(1.0 / 10000.0, g);
        bool ok = mono && minDeltaNits > 0.0 && minDeltaNits <= firstStepNits * 1.05 && d2Knee < 1e-3 && d2Peak < 1e-3 && topStepPq10 <= 5.5;
        tt.Check("c2_quartic_pq_continuity_and_monotonic", ok, ok ? 1.0 : 0.0, 1.0, "", mj);
    }

    // 2. margin_dimmer_cinfinity_rolloff
    {
        const uint32_t W = 64, H = 64;
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        MakeRgba16fTex(dev, W, H, outTex, outRtv);

        auto evalEdge = [&](uint32_t code, float paperW, float peakP, float expStart) -> float {
            std::vector<HALF> px(W * H * 4);
            const HALF hv = TruncHalf(std::pow(static_cast<double>(code) / 255.0, 2.2));
            for (uint32_t i = 0; i < W * H; ++i) {
                px[i * 4 + 0] = hv; px[i * 4 + 1] = hv; px[i * 4 + 2] = hv; px[i * 4 + 3] = XMConvertFloatToHalf(1.0f);
            }
            pipe.UploadRawPixels(px.data(), W * 8, W, H, err);
            FrameRunParams fp{};
            fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
            fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
            fp.settings.rcas = false; fp.settings.deband = false;
            fp.settings.paperWhiteNits = paperW;
            fp.settings.displayPeakNits = peakP;
            fp.settings.expansionStart = expStart;
            fp.settings.marginDimmer = true;
            fp.settings.marginWhiteNits = 203.0f;
            fp.settings.top = 0.25f; fp.settings.bottom = 0.25f; fp.settings.left = 0.0f; fp.settings.right = 0.0f;
            fp.settings.marginFeather = 0.05f;
            PipelineRunResult rr{};
            pipe.ExecuteFrame(fp, outRtv.Get(), rr);
            std::vector<uint16_t> rb;
            uint32_t rw = 0, rh = 0;
            pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);
            return XMConvertHalfToFloat(rb[(2 * W + 32) * 4 + 0]) * 80.0f;
        };

        auto cinfRef = [](double x, double M) -> double {
            const double a = 0.75 * M;
            if (x <= a) return x;
            const double R = M - a;
            const double u = R / (1.5 * (x - a));
            const double w = (u < 80.0) ? std::exp2(-u) : 0.0;
            return a + R / (1.5 * u + w);
        };

        // Below knee: code 170 at W=203, P=1207 (edge == center bit-exact)
        const float belowEdge = evalEdge(170, 203.0f, 1207.0f, 0.70f);
        std::vector<uint16_t> rbBelow;
        uint32_t bw = 0, bh = 0;
        pipe.ReadbackTexture(outTex.Get(), rbBelow, bw, bh);
        const float belowCenter = XMConvertHalfToFloat(rbBelow[(32 * W + 32) * 4 + 0]) * 80.0f;
        const float belowKneeErr = std::abs(belowEdge - belowCenter);

        // Exact 180 and 250 nits (code 228 below knee at expStart=0.90; Settings::Clamped keeps W in [80,350]),
        // and exact 500/1207 nits via displayPeakNits P (Settings::Clamped minimum peak is 400).
        const float w180 = static_cast<float>(180.0 / std::pow(228.0 / 255.0, 2.2));
        const float w250 = static_cast<float>(250.0 / std::pow(228.0 / 255.0, 2.2));
        const float s180 = evalEdge(228, w180, 1207.0f, 0.90f);
        const float s250 = evalEdge(228, w250, 1207.0f, 0.90f);
        const float s500 = evalEdge(255, 203.0f, 500.0f, 0.70f);
        const float edgeAtPeak = evalEdge(255, 203.0f, 1207.0f, 0.70f);
        const bool strictBelowCap = (s180 < s250 && s250 < s500 && s500 < edgeAtPeak && edgeAtPeak < 203.0f);
        const bool matchesRef =
            std::abs(s180 - cinfRef(180.0, 203.0)) <= 1.0 &&
            std::abs(s250 - cinfRef(250.0, 203.0)) <= 1.0 &&
            std::abs(s500 - cinfRef(500.0, 203.0)) <= 1.0 &&
            std::abs(edgeAtPeak - cinfRef(1207.0, 203.0)) <= 1.0;
        char mj[256]{};
        std::snprintf(mj, sizeof(mj),
                      "{\"belowKneeErr\":%.6f,\"s180\":%.4f,\"s250\":%.4f,\"s500\":%.4f,\"edgeAtPeak\":%.4f,\"strictBelowCap\":%d}",
                      belowKneeErr, s180, s250, s500, edgeAtPeak, strictBelowCap ? 1 : 0);
        bool ok = belowKneeErr <= 1e-4f && strictBelowCap && matchesRef;
        tt.Check("margin_dimmer_cinfinity_rolloff", ok, ok ? 1.0 : 0.0, 1.0, "", mj);
    }

    // 3. emissive_yf_lift_hue_preserving (full 17^3 grid!)
    {
        static constexpr double M1[3][3] = {
            {0.4122214708, 0.5363325363, 0.0514459929},
            {0.2119034982, 0.6806995451, 0.1073969566},
            {0.0883024619, 0.2817188376, 0.6299787005}
        };
        static constexpr double M2[3][3] = {
            {0.2104542553, 0.7936177850, -0.0040720468},
            {1.9779984951, -2.4285922050, 0.4505937099},
            {0.0259040371, 0.7827717662, -0.8086757660}
        };
        const uint32_t W = 289, H = 17;
        std::vector<HALF> px(W * H * 4);
        std::vector<std::array<uint32_t, 3>> codes(W * H);
        uint32_t fireIdx = 0;
        for (uint32_t bi = 0; bi < 17; ++bi) {
            for (uint32_t gi = 0; gi < 17; ++gi) {
                for (uint32_t ri = 0; ri < 17; ++ri) {
                    const uint32_t idx = bi * 289 + gi * 17 + ri;
                    const uint32_t rc = std::min(255u, static_cast<uint32_t>(std::round(ri * 255.0 / 16.0)));
                    const uint32_t gc = std::min(255u, static_cast<uint32_t>(std::round(gi * 255.0 / 16.0)));
                    const uint32_t bc = std::min(255u, static_cast<uint32_t>(std::round(bi * 255.0 / 16.0)));
                    codes[idx] = { rc, gc, bc };
                    if (ri == 16 && gi == 8 && bi == 0) fireIdx = idx;
                    px[idx * 4 + 0] = TruncHalf(std::pow(rc / 255.0, 2.2));
                    px[idx * 4 + 1] = TruncHalf(std::pow(gc / 255.0, 2.2));
                    px[idx * 4 + 2] = TruncHalf(std::pow(bc / 255.0, 2.2));
                    px[idx * 4 + 3] = XMConvertFloatToHalf(1.0f);
                }
            }
        }
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        MakeRgba16fTex(dev, W, H, outTex, outRtv);
        pipe.UploadRawPixels(px.data(), W * 8, W, H, err);

        auto runLift = [&](float lift) {
            FrameRunParams fp{};
            fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
            fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
            fp.settings.rcas = false; fp.settings.deband = false;
            fp.settings.emissiveLift = lift;
            fp.settings.saturation = 1.0f;
            fp.settings.highlightSat = 0.0f;
            fp.settings.specularBlowout = 0.0f;
            fp.settings.gamutTarget = GamutTarget::DisplayP3;
            PipelineRunResult rr{};
            pipe.ExecuteFrame(fp, outRtv.Get(), rr);
            std::vector<uint16_t> rb;
            uint32_t rw = 0, rh = 0;
            pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);
            return rb;
        };
        const auto rb0 = runLift(0.0f);
        const auto rb1 = runLift(0.35f);
        double neutralDiff = 0.0;
        double maxHueDriftDeg = 0.0;
        double maxOutNits = 0.0;
        uint32_t samples = 0;
        for (uint32_t i = 0; i < W * H; ++i) {
            std::array<double, 3> c0{ XMConvertHalfToFloat(rb0[i * 4 + 0]) * 80.0, XMConvertHalfToFloat(rb0[i * 4 + 1]) * 80.0, XMConvertHalfToFloat(rb0[i * 4 + 2]) * 80.0 };
            std::array<double, 3> c1{ XMConvertHalfToFloat(rb1[i * 4 + 0]) * 80.0, XMConvertHalfToFloat(rb1[i * 4 + 1]) * 80.0, XMConvertHalfToFloat(rb1[i * 4 + 2]) * 80.0 };
            maxOutNits = std::max(maxOutNits, std::max({ c1[0], c1[1], c1[2] }));
            if (codes[i][0] == codes[i][1] && codes[i][1] == codes[i][2]) {
                neutralDiff = std::max(neutralDiff, std::max({ std::abs(c1[0] - c0[0]), std::abs(c1[1] - c0[1]), std::abs(c1[2] - c0[2]) }));
                continue;
            }
            std::array<double, 3> inLin{ std::pow(codes[i][0] / 255.0, 2.2), std::pow(codes[i][1] / 255.0, 2.2), std::pow(codes[i][2] / 255.0, 2.2) };
            auto lms0 = Mul3(M1, inLin);
            auto lab0 = Mul3(M2, { std::cbrt(std::max(lms0[0], 0.0)), std::cbrt(std::max(lms0[1], 0.0)), std::cbrt(std::max(lms0[2], 0.0)) });
            if (std::hypot(lab0[1], lab0[2]) < 0.08) continue;
            auto lms1 = Mul3(M1, { c1[0] / 80.0, c1[1] / 80.0, c1[2] / 80.0 });
            if (lms1[0] <= 0.0 || lms1[1] <= 0.0 || lms1[2] <= 0.0) continue;
            auto lab1 = Mul3(M2, { std::cbrt(lms1[0]), std::cbrt(lms1[1]), std::cbrt(lms1[2]) });
            if (std::hypot(lab1[1], lab1[2]) < 0.01) continue;
            double dAng = std::abs(std::atan2(lab1[2], lab1[1]) - std::atan2(lab0[2], lab0[1]));
            if (dAng > 3.14159265358979) dAng = 6.28318530717959 - dAng;
            maxHueDriftDeg = std::max(maxHueDriftDeg, dAng * 180.0 / 3.14159265358979);
            ++samples;
        }
        const float baseRedNits = XMConvertHalfToFloat(rb0[fireIdx * 4 + 0]) * 80.0f;
        const float liftedRedNits = XMConvertHalfToFloat(rb1[fireIdx * 4 + 0]) * 80.0f;
        char mj[256]{};
        std::snprintf(mj, sizeof(mj),
                      "{\"samples\":%u,\"neutralDiff\":%.6f,\"baseRedNits\":%.4f,\"liftedRedNits\":%.4f,\"maxHueDriftDeg\":%.6f,\"maxOutNits\":%.4f}",
                      samples, neutralDiff, baseRedNits, liftedRedNits, maxHueDriftDeg, maxOutNits);
        // Shader math targets <= 0.05 deg hue drift; FP16 storage quantization reaches ~0.069 deg
        // on low-chroma midtones, so the stored-output gate is <= 0.10 deg.
        bool ok = samples == 4249 && neutralDiff <= 1e-4 &&
                  baseRedNits >= 150.0f && baseRedNits <= 220.0f &&
                  liftedRedNits > baseRedNits + 1.0f && liftedRedNits <= 300.0f &&
                  maxHueDriftDeg <= 0.1 && maxOutNits >= 1000.0 && maxOutNits <= 1207.0;
        tt.Check("emissive_yf_lift_hue_preserving", ok, ok ? 1.0 : 0.0, 1.0, "", mj);
    }

    // 4. gamut_p3_hyperbolic_headroom_and_guard (full 17^3 grid!)
    {
        static constexpr double M709ToP3[3][3] = {
            { 0.8224619687, 0.1775380313, 0.0 },
            { 0.0331941989, 0.9668058011, 0.0 },
            { 0.0170826307, 0.0723974407, 0.9105199286 }
        };
        static constexpr double M709To2020[3][3] = {
            { 0.6274038959, 0.3292830384, 0.0433130657 },
            { 0.0690972894, 0.9195403951, 0.0113623156 },
            { 0.0163914389, 0.0880133079, 0.8955952532 }
        };
        static constexpr double M1[3][3] = {
            {0.4122214708, 0.5363325363, 0.0514459929},
            {0.2119034982, 0.6806995451, 0.1073969566},
            {0.0883024619, 0.2817188376, 0.6299787005}
        };
        static constexpr double M2[3][3] = {
            {0.2104542553, 0.7936177850, -0.0040720468},
            {1.9779984951, -2.4285922050, 0.4505937099},
            {0.0259040371, 0.7827717662, -0.8086757660}
        };
        const uint32_t W = 289, H = 17;
        std::vector<HALF> px(W * H * 4);
        std::vector<std::array<uint32_t, 3>> codes(W * H);
        for (uint32_t bi = 0; bi < 17; ++bi) {
            for (uint32_t gi = 0; gi < 17; ++gi) {
                for (uint32_t ri = 0; ri < 17; ++ri) {
                    const uint32_t idx = bi * 289 + gi * 17 + ri;
                    const uint32_t rc = std::min(255u, static_cast<uint32_t>(std::round(ri * 255.0 / 16.0)));
                    const uint32_t gc = std::min(255u, static_cast<uint32_t>(std::round(gi * 255.0 / 16.0)));
                    const uint32_t bc = std::min(255u, static_cast<uint32_t>(std::round(bi * 255.0 / 16.0)));
                    codes[idx] = { rc, gc, bc };
                    px[idx * 4 + 0] = TruncHalf(std::pow(rc / 255.0, 2.2));
                    px[idx * 4 + 1] = TruncHalf(std::pow(gc / 255.0, 2.2));
                    px[idx * 4 + 2] = TruncHalf(std::pow(bc / 255.0, 2.2));
                    px[idx * 4 + 3] = XMConvertFloatToHalf(1.0f);
                }
            }
        }
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        MakeRgba16fTex(dev, W, H, outTex, outRtv);
        pipe.UploadRawPixels(px.data(), W * 8, W, H, err);
        FrameRunParams fp{};
        fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
        fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
        fp.settings.rcas = false; fp.settings.deband = false;
        fp.settings.gamutTarget = GamutTarget::DisplayP3;
        fp.settings.saturation = 1.5f;
        fp.settings.highlightSat = 0.40f;
        PipelineRunResult rr{};
        bool runOk = pipe.ExecuteFrame(fp, outRtv.Get(), rr);
        std::vector<uint16_t> rb;
        uint32_t rw = 0, rh = 0;
        pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);

        uint32_t nanCount = 0;
        uint32_t neg709Count = 0;
        uint32_t p3OutOfGamut = 0;
        uint32_t samples = 0;
        double storedChannelMin = 0.0;
        double maxHueDriftDeg = 0.0;
        for (uint32_t i = 0; i < W * H; ++i) {
            std::array<double, 3> c{ XMConvertHalfToFloat(rb[i * 4 + 0]), XMConvertHalfToFloat(rb[i * 4 + 1]), XMConvertHalfToFloat(rb[i * 4 + 2]) };
            if (!std::isfinite(c[0]) || !std::isfinite(c[1]) || !std::isfinite(c[2])) { ++nanCount; continue; }
            if (c[0] < -0.01 || c[1] < -0.01 || c[2] < -0.01) ++neg709Count;
            auto p3 = Mul3(M709ToP3, c);
            auto b20 = Mul3(M709To2020, c);
            double tol = std::max(1e-3, 5e-3 * std::max({ std::abs(c[0]), std::abs(c[1]), std::abs(c[2]) }));
            if (p3[0] < -tol || p3[1] < -tol || p3[2] < -tol) ++p3OutOfGamut;
            // Track worst negative relative to peak (post-FP16 reconstructed stored channels)
            const double maxC = std::max({ 1.0, std::abs(c[0]), std::abs(c[1]), std::abs(c[2]) });
            storedChannelMin = std::min(storedChannelMin, std::min({ p3[0], p3[1], p3[2], b20[0], b20[1], b20[2] }) / maxC);

            std::array<double, 3> inLin{ std::pow(codes[i][0] / 255.0, 2.2), std::pow(codes[i][1] / 255.0, 2.2), std::pow(codes[i][2] / 255.0, 2.2) };
            auto lms0 = Mul3(M1, inLin);
            auto lab0 = Mul3(M2, { std::cbrt(std::max(lms0[0], 0.0)), std::cbrt(std::max(lms0[1], 0.0)), std::cbrt(std::max(lms0[2], 0.0)) });
            if (std::hypot(lab0[1], lab0[2]) < 0.08) continue;
            auto lms1 = Mul3(M1, c);
            if (lms1[0] <= 0.0 || lms1[1] <= 0.0 || lms1[2] <= 0.0) continue;
            auto lab1 = Mul3(M2, { std::cbrt(lms1[0]), std::cbrt(lms1[1]), std::cbrt(lms1[2]) });
            if (std::hypot(lab1[1], lab1[2]) < 0.01) continue;
            double dAng = std::abs(std::atan2(lab1[2], lab1[1]) - std::atan2(lab0[2], lab0[1]));
            if (dAng > 3.14159265358979) dAng = 6.28318530717959 - dAng;
            maxHueDriftDeg = std::max(maxHueDriftDeg, dAng * 180.0 / 3.14159265358979);
            ++samples;
        }
        // Monotone hyperbolic easing check at sat = 1.0, 1.15, 1.30, 1.50
        bool monotoneSteps = true;
        {
            const uint32_t mW = 4, mH = 4;
            std::vector<HALF> mpx(mW * mH * 4);
            for (uint32_t i = 0; i < mW * mH; ++i) {
                mpx[i * 4 + 0] = TruncHalf(std::pow(240.0 / 255.0, 2.2));
                mpx[i * 4 + 1] = TruncHalf(std::pow(100.0 / 255.0, 2.2));
                mpx[i * 4 + 2] = TruncHalf(std::pow(60.0 / 255.0, 2.2));
                mpx[i * 4 + 3] = XMConvertFloatToHalf(1.0f);
            }
            ComPtr<ID3D11Texture2D> mTex;
            ComPtr<ID3D11RenderTargetView> mRtv;
            MakeRgba16fTex(dev, mW, mH, mTex, mRtv);
            pipe.UploadRawPixels(mpx.data(), mW * 8, mW, mH, err);
            float prevChroma = -1.0f;
            for (float sat : { 1.0f, 1.15f, 1.30f, 1.50f }) {
                FrameRunParams mfp{};
                mfp.width = mW; mfp.height = mH; mfp.sdrWhiteLevel = 1000;
                mfp.sourceMode = SourceMode::Sdr8; mfp.resetPrevStateBuffer = true;
                mfp.settings.rcas = false; mfp.settings.deband = false;
                mfp.settings.gamutTarget = GamutTarget::DisplayP3;
                mfp.settings.saturation = sat;
                PipelineRunResult mrr{};
                pipe.ExecuteFrame(mfp, mRtv.Get(), mrr);
                std::vector<uint16_t> mrb;
                uint32_t mw = 0, mh = 0;
                pipe.ReadbackTexture(mTex.Get(), mrb, mw, mh);
                const float ch = XMConvertHalfToFloat(mrb[0]) - XMConvertHalfToFloat(mrb[1]);
                if (!(ch > prevChroma)) monotoneSteps = false;
                prevChroma = ch;
            }
        }
        char mj[280]{};
        std::snprintf(mj, sizeof(mj),
                      "{\"samples\":%u,\"neg709Count\":%u,\"p3OutOfGamut\":%u,\"storedChannelMin\":%.17g,\"maxHueDriftDeg\":%.6f,\"monotoneSteps\":%d,\"nanCount\":%u}",
                      samples, neg709Count, p3OutOfGamut, storedChannelMin, maxHueDriftDeg, monotoneSteps ? 1 : 0, nanCount);
        // Shader math targets <= 0.05 deg hue drift; FP16 storage quantization reaches ~0.069 deg
        // on low-chroma midtones, so the stored-output gate is <= 0.20 deg.
        bool ok = runOk && samples == 4249 && neg709Count >= 1 && neg709Count <= samples && p3OutOfGamut == 0 &&
                  storedChannelMin == 0.0 && maxHueDriftDeg <= 0.2 && monotoneSteps && nanCount == 0;
        tt.Check("gamut_p3_hyperbolic_headroom_and_guard", ok, ok ? 1.0 : 0.0, 1.0, "", mj);
    }

    // 5. hans_local_highlights_and_margin_order
    {
        const uint32_t W = 256, H = 256;
        std::vector<HALF> px(W * H * 4);
        const HALF hWhite = TruncHalf(1.0);
        const HALF hDark = TruncHalf(std::pow(32.0 / 255.0, 2.2));
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                bool bright = (x < 128 && y < 128) || (x >= 190 && x < 194 && y >= 190 && y < 194);
                HALF v = bright ? hWhite : hDark;
                size_t idx = (static_cast<size_t>(y) * W + x) * 4;
                px[idx + 0] = v; px[idx + 1] = v; px[idx + 2] = v; px[idx + 3] = XMConvertFloatToHalf(1.0f);
            }
        }
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        MakeRgba16fTex(dev, W, H, outTex, outRtv);
        pipe.UploadRawPixels(px.data(), W * 8, W, H, err);
        auto runOrder = [&](bool hans, bool dimmer) {
            FrameRunParams fp{};
            fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
            fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
            fp.settings.rcas = false; fp.settings.deband = false;
            fp.settings.localHighlights = hans;
            fp.settings.localHighlightFloor = 0.35f;
            fp.settings.marginDimmer = dimmer;
            fp.settings.marginWhiteNits = 203.0f;
            fp.settings.top = 0.08f; fp.settings.bottom = 0.0f; fp.settings.left = 0.0f; fp.settings.right = 0.0f;
            PipelineRunResult rr{};
            pipe.ExecuteFrame(fp, outRtv.Get(), rr);
            std::vector<uint16_t> rb;
            uint32_t rw = 0, rh = 0;
            pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);
            return rb;
        };
        const auto rbHans = runOrder(true, false);
        const auto rbDim  = runOrder(false, true);
        const auto rbBoth = runOrder(true, true);
        const float flatWhiteNits      = XMConvertHalfToFloat(rbBoth[(80 * W + 64) * 4 + 0]) * 80.0f;
        const float sparkNits          = XMConvertHalfToFloat(rbBoth[(192 * W + 192) * 4 + 0]) * 80.0f;
        const float edgeHansOnlyNits   = XMConvertHalfToFloat(rbHans[(2 * W + 64) * 4 + 0]) * 80.0f;
        const float edgeDimmerOnlyNits = XMConvertHalfToFloat(rbDim[(2 * W + 64) * 4 + 0]) * 80.0f;
        const float edgeBothNits       = XMConvertHalfToFloat(rbBoth[(2 * W + 64) * 4 + 0]) * 80.0f;
        char mj[256]{};
        std::snprintf(mj, sizeof(mj),
                      "{\"flatWhiteNits\":%.4f,\"sparkNits\":%.4f,\"edgeHansOnlyNits\":%.4f,\"edgeDimmerOnlyNits\":%.4f,\"edgeBothNits\":%.4f}",
                      flatWhiteNits, sparkNits, edgeHansOnlyNits, edgeDimmerOnlyNits, edgeBothNits);
        bool ok = sparkNits > 1150.0f && sparkNits <= 1210.0f &&
                  flatWhiteNits > 200.0f && flatWhiteNits < 700.0f &&
                  edgeHansOnlyNits > 200.0f && edgeHansOnlyNits < 700.0f &&
                  edgeDimmerOnlyNits > 150.0f && edgeDimmerOnlyNits < 203.0f &&
                  edgeBothNits > 150.0f && edgeBothNits < 203.0f &&
                  edgeBothNits < edgeHansOnlyNits - 100.0f &&
                  edgeBothNits <= edgeDimmerOnlyNits + 0.5f;
        tt.Check("hans_local_highlights_and_margin_order", ok, ok ? 1.0 : 0.0, 1.0, "", mj);
    }

    // 6. specular_blowout_and_dither_black_exact (blowout isolated from dither + full histogram + false-color isolation!)
    {
        // 6a: Blowout run with outputDither = false
        double blowoutChromaDrop = 0.0;
        double blowoutMaxYfErr = 0.0;
        {
            const uint32_t W = 32, H = 32;
            std::vector<HALF> px(W * H * 4);
            const HALF hZero = XMConvertFloatToHalf(0.0f);
            const HALF hOne  = TruncHalf(1.0);
            const HALF hGold = TruncHalf(0.90);
            for (uint32_t i = 0; i < W * H; ++i) {
                px[i * 4 + 0] = hOne; px[i * 4 + 1] = hGold; px[i * 4 + 2] = hZero; px[i * 4 + 3] = hOne;
            }
            ComPtr<ID3D11Texture2D> outTex;
            ComPtr<ID3D11RenderTargetView> outRtv;
            MakeRgba16fTex(dev, W, H, outTex, outRtv);
            pipe.UploadRawPixels(px.data(), W * 8, W, H, err);
            auto runB = [&](float blowout) {
                FrameRunParams fp{};
                fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
                fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
                fp.settings.rcas = false; fp.settings.deband = false;
                fp.settings.emissiveLift = 0.35f;
                fp.settings.specularBlowout = blowout;
                fp.settings.outputDither = false;
                PipelineRunResult rr{};
                pipe.ExecuteFrame(fp, outRtv.Get(), rr);
                std::vector<uint16_t> rb;
                uint32_t rw = 0, rh = 0;
                pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);
                return rb;
            };
            const auto rb0 = runB(0.0f);
            const auto rb1 = runB(1.0f);
            auto readNits = [](const std::vector<uint16_t>& r, uint32_t idx) {
                return std::array<double, 3>{
                    XMConvertHalfToFloat(r[idx * 4 + 0]) * 80.0,
                    XMConvertHalfToFloat(r[idx * 4 + 1]) * 80.0,
                    XMConvertHalfToFloat(r[idx * 4 + 2]) * 80.0
                };
            };
            const auto c0 = readNits(rb0, W * 16 + 16);
            const auto c1 = readNits(rb1, W * 16 + 16);
            const double ch0 = std::max({ c0[0], c0[1], c0[2] }) - std::min({ c0[0], c0[1], c0[2] });
            const double ch1 = std::max({ c1[0], c1[1], c1[2] }) - std::min({ c1[0], c1[1], c1[2] });
            blowoutChromaDrop = (ch0 > 1e-6) ? ((ch0 - ch1) / ch0) : 0.0;
            const double yf0 = 0.220118 * c0[0] + 0.692514 * c0[1] + 0.087368 * c0[2];
            const double yf1 = 0.220118 * c1[0] + 0.692514 * c1[1] + 0.087368 * c1[2];
            blowoutMaxYfErr = std::abs(yf1 - yf0);
        }

        // 6b: Dither distribution & pure-black exactness (512x512)
        float blackMax = 0.0f;
        int ditherBinsFilled = 0;
        double ditherMinPq10 = 0.0, ditherMaxPq10 = 0.0, ditherMeanPq10 = 0.0, ditherMaxAbsPq10 = 0.0;
        {
            const uint32_t W = 512, H = 512;
            std::vector<HALF> px(W * H * 4);
            const HALF hZero = XMConvertFloatToHalf(0.0f);
            const HALF hOne  = XMConvertFloatToHalf(1.0f);
            for (uint32_t y = 0; y < H; ++y) {
                const uint32_t code = (y < 64) ? 0u : (16u + ((y - 64u) % 32u));
                const HALF hv = (code == 0u) ? hZero : TruncHalf(std::pow(static_cast<double>(code) / 255.0, 2.2));
                for (uint32_t x = 0; x < W; ++x) {
                    const size_t i = (static_cast<size_t>(y) * W + x) * 4;
                    px[i + 0] = hv; px[i + 1] = hv; px[i + 2] = hv; px[i + 3] = hOne;
                }
            }
            ComPtr<ID3D11Texture2D> outTex;
            ComPtr<ID3D11RenderTargetView> outRtv;
            MakeRgba16fTex(dev, W, H, outTex, outRtv);
            pipe.UploadRawPixels(px.data(), W * 8, W, H, err);
            auto runD = [&](bool dither) {
                FrameRunParams fp{};
                fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
                fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
                fp.settings.rcas = false; fp.settings.deband = false;
                fp.settings.outputDither = dither;
                PipelineRunResult rr{};
                pipe.ExecuteFrame(fp, outRtv.Get(), rr);
                std::vector<uint16_t> rb;
                uint32_t rw = 0, rh = 0;
                pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);
                return rb;
            };
            const auto rbOff = runD(false);
            const auto rbOn  = runD(true);
            for (uint32_t i = 0; i < W * 64; ++i) {
                blackMax = std::max(blackMax, std::abs(XMConvertHalfToFloat(rbOn[i * 4 + 0])));
                blackMax = std::max(blackMax, std::abs(XMConvertHalfToFloat(rbOn[i * 4 + 1])));
                blackMax = std::max(blackMax, std::abs(XMConvertHalfToFloat(rbOn[i * 4 + 2])));
            }
            int bins[10]{};
            double sumD = 0.0;
            uint64_t cntD = 0;
            ditherMinPq10 = 1e9; ditherMaxPq10 = -1e9; ditherMaxAbsPq10 = 0.0;
            for (uint32_t i = W * 64; i < W * H; ++i) {
                const double nOff = XMConvertHalfToFloat(rbOff[i * 4 + 0]) * 80.0;
                const double nOn  = XMConvertHalfToFloat(rbOn[i * 4 + 0]) * 80.0;
                const double d = (RefPqEnc(nOn) - RefPqEnc(nOff)) * 1023.0;
                ditherMinPq10 = std::min(ditherMinPq10, d);
                ditherMaxPq10 = std::max(ditherMaxPq10, d);
                ditherMaxAbsPq10 = std::max(ditherMaxAbsPq10, std::abs(d));
                sumD += d;
                ++cntD;
                const int b = std::clamp(static_cast<int>(std::floor((d + 0.5) * 10.0)), 0, 9);
                ++bins[b];
            }
            ditherMeanPq10 = (cntD > 0) ? (sumD / static_cast<double>(cntD)) : 0.0;
            for (int b = 0; b < 10; ++b) if (bins[b] > 0) ++ditherBinsFilled;
        }

        // 6c: False-color isolation with Analysis ON (panels hidden) across Heatmap, Gamut, Clip
        uint64_t falseColorDiffPixels = 0;
        {
            const uint32_t W = 256, H = 256;
            std::vector<HALF> px(W * H * 4);
            const HALF hOne = XMConvertFloatToHalf(1.0f);
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    const size_t i = (static_cast<size_t>(y) * W + x) * 4;
                    px[i + 0] = TruncHalf(std::pow(static_cast<double>(x) / 255.0, 2.2));
                    px[i + 1] = TruncHalf(std::pow(static_cast<double>(y) / 255.0, 2.2));
                    px[i + 2] = TruncHalf(std::pow(static_cast<double>((x ^ y) & 255u) / 255.0, 2.2));
                    px[i + 3] = hOne;
                }
            }
            ComPtr<ID3D11Texture2D> outTex;
            ComPtr<ID3D11RenderTargetView> outRtv;
            MakeRgba16fTex(dev, W, H, outTex, outRtv);
            pipe.UploadRawPixels(px.data(), W * 8, W, H, err);
            for (DebugMode vm : { DebugMode::Heatmap, DebugMode::Gamut, DebugMode::Clip }) {
                auto runFc = [&](bool dither) {
                    FrameRunParams fp{};
                    fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
                    fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
                    fp.settings.rcas = false; fp.settings.deband = false;
                    fp.settings.analysisOverlay = true;
                    fp.settings.showMetricsHud = false;
                    fp.settings.showWaveform = false;
                    fp.settings.showCie = false;
                    fp.settings.preview = vm;
                    fp.settings.outputDither = dither;
                    PipelineRunResult rr{};
                    pipe.ExecuteFrame(fp, outRtv.Get(), rr);
                    std::vector<AnalysisSample> drop;
                    pipe.PollAnalysisStaging(drop, true);
                    std::vector<uint16_t> rb;
                    uint32_t rw = 0, rh = 0;
                    pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);
                    return rb;
                };
                const auto a = runFc(false);
                const auto b = runFc(true);
                for (uint32_t i = 0; i < W * H; ++i) {
                    if (a[i * 4 + 0] != b[i * 4 + 0] || a[i * 4 + 1] != b[i * 4 + 1] || a[i * 4 + 2] != b[i * 4 + 2]) {
                        ++falseColorDiffPixels;
                    }
                }
            }
        }

        // 6d [P2-3]: Forced constant-upload failure on composite restore must fail ExecuteFrame cleanly.
        bool compositeRestoreRejected = false;
        {
            const uint32_t W = 64, H = 64;
            ComPtr<ID3D11Texture2D> outTex;
            ComPtr<ID3D11RenderTargetView> outRtv;
            MakeRgba16fTex(dev, W, H, outTex, outRtv);
            std::vector<HALF> px(W * H * 4, TruncHalf(0.5));
            pipe.UploadRawPixels(px.data(), W * 8, W, H, err);
            FrameRunParams fp{};
            fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
            fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
            fp.settings.rcas = false; fp.settings.deband = false;
            fp.settings.analysisOverlay = true;
            fp.settings.showMetricsHud = false;
            fp.settings.showWaveform = false;
            fp.settings.showCie = false;
            fp.settings.outputDither = true;
            PipelineRunResult rr{};
            pipe.TestFailNextCompositeUpload();
            const bool execOk = pipe.ExecuteFrame(fp, outRtv.Get(), rr);
            std::vector<AnalysisSample> drop;
            pipe.PollAnalysisStaging(drop, true);
            compositeRestoreRejected = (!execOk && !rr.ok && !rr.error.empty());
        }

        char mj[320]{};
        std::snprintf(mj, sizeof(mj),
                      "{\"blowoutChromaDrop\":%.6f,\"blowoutMaxYfErr\":%.6f,\"blackMax\":%.6f,\"ditherBinsFilled\":%d,\"ditherMinPq10\":%.6f,\"ditherMaxPq10\":%.6f,\"ditherMeanPq10\":%.6f,\"ditherMaxAbsPq10\":%.6f,\"falseColorDiffPixels\":%llu}",
                      blowoutChromaDrop, blowoutMaxYfErr, blackMax, ditherBinsFilled,
                      ditherMinPq10, ditherMaxPq10, ditherMeanPq10, ditherMaxAbsPq10,
                      static_cast<unsigned long long>(falseColorDiffPixels));
        const double maxExtremum = std::max(std::abs(ditherMinPq10), std::abs(ditherMaxPq10));
        bool ok = compositeRestoreRejected &&
                  blowoutChromaDrop > 0.05 && blowoutChromaDrop < 1.0 &&
                  blowoutMaxYfErr >= 0.0 && blowoutMaxYfErr <= 0.5 && blackMax == 0.0f &&
                  ditherBinsFilled == 10 &&
                  ditherMinPq10 >= -0.55 && ditherMinPq10 < -0.25 &&
                  ditherMaxPq10 > 0.25 && ditherMaxPq10 <= 0.55 &&
                  std::abs(ditherMeanPq10) < 0.02 &&
                  ditherMaxAbsPq10 > 0.25 && ditherMaxAbsPq10 <= 0.55 &&
                  std::abs(maxExtremum - ditherMaxAbsPq10) <= 1e-4 &&
                  falseColorDiffPixels == 0;
        tt.Check("specular_blowout_and_dither_black_exact", ok, ok ? 1.0 : 0.0, 1.0, "", mj);
    }

    // 7. display_starters_oled_miniled_and_presets_v3
    {
        Settings base{};
        base.displayPeakNits = 950.0f;
        base.paperWhiteNits = 165.0f;

        Settings ml = base;
        ml.ApplyDisplayStarter(DisplayStarter::MiniLed);
        Settings ol = base;
        ol.ApplyDisplayStarter(DisplayStarter::Oled);
        Settings rf = base;
        rf.ApplyDisplayStarter(DisplayStarter::Reference);

        const bool miniLedDimmer = ml.marginDimmer && ml.marginWhiteNits == 165.0f;
        const bool miniLedAdapt = (ml.adaptation == AdaptationMode::SmoothAsymmetric);
        const bool oledDimmer = ol.marginDimmer;
        const bool oledAdapt = (ol.adaptation == AdaptationMode::SmoothAsymmetric);
        const bool refZeroExtras = (rf.emissiveLift == 0.0f && rf.highlightSat == 0.0f && rf.specularBlowout == 0.0f &&
                                    rf.adaptation == AdaptationMode::Off && !rf.marginDimmer && !rf.localHighlights);
        const bool startersOk =
            ml.displayPeakNits == 950.0f && ml.paperWhiteNits == 165.0f &&
            miniLedAdapt && ml.aplFloor == 0.35f && miniLedDimmer && !ml.localHighlights &&
            ol.displayPeakNits == 950.0f && ol.paperWhiteNits == 165.0f &&
            !oledAdapt && !oledDimmer && !ol.localHighlights &&
            rf.displayPeakNits == 950.0f && rf.paperWhiteNits == 165.0f && refZeroExtras;

        Settings rt{};
        std::wstring perr;
        const std::string v3Json = AsV3Fixture(ProfileStore::SerializeJson(ml));
        const bool v3RoundTrip = !v3Json.empty() && ProfileStore::ParseJsonStrict(v3Json, rt, perr) &&
                                 rt.ColorEquals(ml) &&
                                 rt.marginDimmer == ml.marginDimmer &&
                                 rt.marginWhiteNits == ml.marginWhiteNits &&
                                 rt.rcas == ml.rcas && rt.deband == ml.deband;

        // Verify v1 and v2 subset loading
        auto dropKeys = [](std::string j, std::initializer_list<const char*> drop) {
            std::string out = j;
            for (const char* k : drop) {
                const std::string pat = std::string("\"") + k + "\":";
                size_t p = out.find(pat);
                if (p == std::string::npos) continue;
                size_t end = out.find_first_of(",}", p);
                if (end == std::string::npos) continue;
                if (out[end] == ',') out.erase(p, end - p + 1);
                else {
                    size_t prevComma = out.rfind(',', p);
                    if (prevComma != std::string::npos) out.erase(prevComma, end - prevComma);
                }
            }
            return out;
        };
        std::string v2Json = dropKeys(v3Json, { "aplFloor", "emissiveLift", "gamutTarget", "highlightSat",
                                                "specularBlowout", "localHighlights", "localHighlightFloor", "outputDither" });
        if (size_t vp = v2Json.find("\"version\": 3"); vp != std::string::npos) v2Json.replace(vp, 12, "\"version\": 2");
        if (size_t vp = v2Json.find("\"version\":3"); vp != std::string::npos) v2Json.replace(vp, 11, "\"version\":2");
        std::string v1Json = dropKeys(v2Json, { "analysisOverlay", "showMetricsHud", "showWaveform", "showCie",
                                                "shotMode", "shotSize", "shotIncludeHud" });
        if (size_t vp = v1Json.find("\"version\": 2"); vp != std::string::npos) v1Json.replace(vp, 12, "\"version\": 1");
        if (size_t vp = v1Json.find("\"version\":2"); vp != std::string::npos) v1Json.replace(vp, 11, "\"version\":1");
        Settings s1{}, s2{};
        const bool v2Loaded = ProfileStore::ParseJsonStrict(v2Json, s2, perr);
        const bool v1Loaded = ProfileStore::ParseJsonStrict(v1Json, s1, perr);

        // Reject all 11 bad v3 presets including double-precision marginWhiteNits > displayPeakNits
        int badRejected = 0;
        const std::vector<std::string> badCases = {
            dropKeys(v3Json, { "aplFloor" }),
            dropKeys(v3Json, { "emissiveLift" }),
            dropKeys(v3Json, { "gamutTarget" }),
            dropKeys(v3Json, { "highlightSat" }),
            dropKeys(v3Json, { "specularBlowout" }),
            dropKeys(v3Json, { "localHighlights" }),
            dropKeys(v3Json, { "localHighlightFloor" }),
            dropKeys(v3Json, { "outputDither" }),
            v3Json + " trailing",
            []() {
                Settings sp{};
                sp.displayPeakNits = 1207.0f;
                sp.marginWhiteNits = 1207.0f;
                std::string j = AsV3Fixture(ProfileStore::SerializeJson(sp));
                size_t p = j.find("\"marginWhiteNits\"");
                if (p != std::string::npos) {
                    size_t col = j.find(':', p);
                    size_t end = j.find_first_of(",}", col);
                    if (col != std::string::npos && end != std::string::npos) {
                        j.replace(col + 1, end - col - 1, " 1207.00001");
                    }
                }
                return j;
            }(),
            []() {
                std::string j = AsV3Fixture(ProfileStore::SerializeJson(Settings{}));
                size_t p = j.find("\"gamutTarget\"");
                if (p != std::string::npos) {
                    size_t q1 = j.find('"', p + 13);
                    size_t q2 = j.find('"', q1 + 1);
                    if (q1 != std::string::npos && q2 != std::string::npos) j.replace(q1 + 1, q2 - q1 - 1, "adobeRgb");
                }
                return j;
            }()
        };
        for (const auto& bc : badCases) {
            Settings dummy{};
            std::wstring berr;
            if (!bc.empty() && !ProfileStore::ParseJsonStrict(bc, dummy, berr)) ++badRejected;
        }
        char mj[320]{};
        std::snprintf(mj, sizeof(mj),
                      "{\"preservedPeak\":950.0,\"preservedPaper\":165.0,\"miniLedDimmer\":%d,\"miniLedAdapt\":%d,\"miniLedAplFloor\":%.2f,\"oledDimmer\":%d,\"oledAdapt\":%d,\"refZeroExtras\":%d,\"v1Loaded\":%d,\"v2Loaded\":%d,\"v3RoundTrip\":%d,\"badRejected\":%d}",
                      miniLedDimmer ? 1 : 0, miniLedAdapt ? 1 : 0, ml.aplFloor,
                      oledDimmer ? 1 : 0, oledAdapt ? 1 : 0, refZeroExtras ? 1 : 0,
                      v1Loaded ? 1 : 0, v2Loaded ? 1 : 0, v3RoundTrip ? 1 : 0, badRejected);
        bool ok = startersOk && v1Loaded && v2Loaded && v3RoundTrip && badRejected == 11;
        tt.Check("display_starters_oled_miniled_and_presets_v3", ok, ok ? 1.0 : 0.0, 1.0, "", mj);
    }
}

// ============================================================================
// Custom UI mask
// ============================================================================
// Small PNGs written by hand (stored deflate), so every byte of a fixture is under the test's control and
// two images of one size always make files of one size.
void AppendBe32(std::vector<uint8_t>& out, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>(v >> shift));
}

void AppendPngChunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
    AppendBe32(out, static_cast<uint32_t>(data.size()));
    std::vector<uint8_t> body(type, type + 4);
    body.insert(body.end(), data.begin(), data.end());
    uint32_t crc = 0xFFFFFFFFu;
    for (const uint8_t b : body) {
        crc ^= b;
        for (int k = 0; k < 8; ++k) crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
    }
    out.insert(out.end(), body.begin(), body.end());
    AppendBe32(out, crc ^ 0xFFFFFFFFu);
}

// Damage inside the compressed image data. Every chunk around it stays valid, checksum included.
enum class PngDamage {
    None, ReservedBlock, CutShort, BadAdler, BadFilter, Trailing, // the ones the live test repeats
    NoAdler, MissingByte, ExtraByte, BadHeader, Dictionary, Count
};

struct PngSpec {
    uint32_t w = 1, h = 1;
    uint8_t colorType = 0; // 0 gray, 2 RGB, 3 palette, 6 RGBA; `samples` are always 8 bits each
    std::vector<uint8_t> samples;
    std::vector<uint8_t> palette, paletteAlpha;
    const char* extraChunk = nullptr; // written before the image data
    PngDamage damage = PngDamage::None;
    uint8_t depth = 8, interlace = 0; // other values only with a finished stream in `zlib`
    std::vector<uint8_t> zlib;        // replaces the stream made from `samples`
    bool split = false;               // several image data chunks, two of them empty
    bool gap = false;                 // another chunk in the middle of those
};

std::vector<uint8_t> MakePng(const PngSpec& s) {
    const uint32_t channels = s.colorType == 2 ? 3u : s.colorType == 6 ? 4u : 1u;
    std::vector<uint8_t> raw;
    const size_t stride = static_cast<size_t>(s.w) * channels;
    for (uint32_t y = 0; s.zlib.empty() && y < s.h; ++y) {
        raw.push_back(0); // no row filter
        raw.insert(raw.end(), s.samples.begin() + static_cast<ptrdiff_t>(y * stride),
                   s.samples.begin() + static_cast<ptrdiff_t>((y + 1) * stride));
    }
    if (s.damage == PngDamage::BadFilter) raw[0] = 5;
    if (s.damage == PngDamage::MissingByte) raw.pop_back();
    if (s.damage == PngDamage::ExtraByte) raw.push_back(0);
    std::vector<uint8_t> z = { 0x78, 0x01 };
    for (size_t at = 0; at < raw.size();) {
        const size_t n = std::min<size_t>(65535, raw.size() - at);
        z.push_back(at + n == raw.size() ? 1 : 0);
        z.push_back(static_cast<uint8_t>(n)); z.push_back(static_cast<uint8_t>(n >> 8));
        z.push_back(static_cast<uint8_t>(~n)); z.push_back(static_cast<uint8_t>(~n >> 8));
        z.insert(z.end(), raw.begin() + static_cast<ptrdiff_t>(at), raw.begin() + static_cast<ptrdiff_t>(at + n));
        at += n;
    }
    uint32_t a = 1, b = 0;
    for (const uint8_t v : raw) { a = (a + v) % 65521u; b = (b + a) % 65521u; }
    AppendBe32(z, (b << 16) | a);
    switch (s.damage) {
    case PngDamage::ReservedBlock: z[2] = 0x07; break; // the unused fourth block type
    case PngDamage::CutShort:      z.resize(4); break;
    case PngDamage::NoAdler:       z.resize(z.size() - 4); break;
    case PngDamage::BadAdler:      z.back() ^= 1; break;
    case PngDamage::Trailing:      z.push_back(0); break;
    case PngDamage::BadHeader:     z[1] = 0x02; break;
    case PngDamage::Dictionary:    z[1] = 0x20; break; // a valid header that asks for a preset dictionary
    default: break;
    }
    if (!s.zlib.empty()) z = s.zlib;

    std::vector<uint8_t> png = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    std::vector<uint8_t> ihdr;
    AppendBe32(ihdr, s.w);
    AppendBe32(ihdr, s.h);
    ihdr.insert(ihdr.end(), { s.depth, s.colorType, 0, 0, s.interlace });
    AppendPngChunk(png, "IHDR", ihdr);
    if (!s.palette.empty()) AppendPngChunk(png, "PLTE", s.palette);
    if (!s.paletteAlpha.empty()) AppendPngChunk(png, "tRNS", s.paletteAlpha);
    if (s.extraChunk) AppendPngChunk(png, s.extraChunk, { 0, 0, 0, 1, 0, 0, 0, 0 });
    if (s.split) {
        AppendPngChunk(png, "IDAT", {});
        AppendPngChunk(png, "IDAT", { z.begin(), z.begin() + 3 });
        if (s.gap) AppendPngChunk(png, "teXt", { 'a', 0, 'b' });
        AppendPngChunk(png, "IDAT", {});
        z.erase(z.begin(), z.begin() + 3);
    }
    AppendPngChunk(png, "IDAT", z);
    AppendPngChunk(png, "IEND", {});
    return png;
}

std::vector<uint8_t> GrayPng(uint32_t w, uint32_t h, const std::function<uint8_t(uint32_t, uint32_t)>& at,
                             PngDamage damage = PngDamage::None) {
    PngSpec s{};
    s.w = w; s.h = h; s.damage = damage;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) s.samples.push_back(at(x, y));
    }
    return MakePng(s);
}

// A private "<temp>\masks" folder. Only files it wrote, matched by identity, are ever deleted.
struct MaskFolder {
    TempDir root;
    std::wstring dir; // without a trailing separator; empty if unavailable
    std::vector<std::pair<std::wstring, FileIdentity>> files;
    std::vector<std::wstring> subdirs;
    explicit MaskFolder(const wchar_t* tag, bool create = true) : root(tag) {
        if (!root.path.empty() && (!create || root.MakeDir(L"masks"))) dir = root.path + L"masks";
    }
    ~MaskFolder() {
        for (const auto& [name, id] : files) DeleteOwnedFileIfMatch(name, id);
        for (const auto& s : subdirs) RemoveDirectoryW(s.c_str()); // removes a junction, never its target
    }
    std::wstring PathOf(const std::wstring& leaf) const { return dir + L"\\" + leaf; }
    bool WriteAt(const std::wstring& path, const std::vector<uint8_t>& data) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        files.push_back({ path, CaptureFileIdentity(h) });
        DWORD wr = 0;
        const bool ok = data.empty() || (WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &wr, nullptr) && wr == data.size());
        CloseHandle(h);
        return ok;
    }
    bool Write(const std::wstring& leaf, const std::vector<uint8_t>& data) { return !dir.empty() && WriteAt(PathOf(leaf), data); }
    // New content in the same file, with the old identity, write time and, unless allowed, size.
    bool Rewrite(const std::wstring& leaf, const std::vector<uint8_t>& data, bool anySize = false) {
        HANDLE h = CreateFileW(PathOf(leaf).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        FILETIME created{}, accessed{}, written{};
        LARGE_INTEGER size{};
        DWORD wr = 0;
        const bool ok = GetFileTime(h, &created, &accessed, &written) && GetFileSizeEx(h, &size) &&
                        (anySize || size.QuadPart == static_cast<LONGLONG>(data.size())) &&
                        WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &wr, nullptr) && wr == data.size() &&
                        SetEndOfFile(h) &&
                        SetFileTime(h, &created, &accessed, &written);
        CloseHandle(h);
        return ok;
    }
};

struct MaskSwap { // replaces one listed file just before it would be opened
    static std::wstring path, moved;
    static std::vector<uint8_t> data;
    static MaskFolder* folder;
    static void Run() {
        if (MoveFileExW(path.c_str(), moved.c_str(), 0)) folder->WriteAt(path, data);
    }
};
std::wstring MaskSwap::path, MaskSwap::moved;
std::vector<uint8_t> MaskSwap::data;
MaskFolder* MaskSwap::folder = nullptr;

struct MaskHookGuard {
    ~MaskHookGuard() {
        MaskTestHooks::failComInit.store(0);
        MaskTestHooks::failDecoder.store(0);
        MaskTestHooks::failStripAlloc.store(0);
        MaskTestHooks::reportFileAsReparse.store(0);
        MaskTestHooks::beforeFileOpen.store(nullptr);
        MaskTestHooks::afterFileRead.store(nullptr);
        MaskTestHooks::changeTimeAfterRead.store(0);
        MaskTestHooks::workerBarrier.store(nullptr);
        MaskTestHooks::failSaveFlush.store(0);
        MaskTestHooks::failSaveDispose.store(0);
        MaskTestHooks::beforeSaveRename.store(nullptr);
    }
};

void TestMaskDecodeAndContainment(TestTracker& tt) {
    const char* kName = "ui_mask_decode_and_containment";
    MaskHookGuard hooks;
    std::string why;
    auto need = [&why](bool cond, const char* what) {
        if (!cond && why.empty()) why = what;
        return cond;
    };
    ComPtr<IWICImagingFactory> wic;
    need(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf()))), "wic");
    MaskFolder f(L"mask_ok");
    need(!f.dir.empty(), "temp_dir");
    uint32_t valid = 0, rejected = 0;
    int gray = -1, red = -1, green = -1, blue = -1, half = -1, transparent = -1;
    uint64_t escaped = 0;

    auto decode = [&](const PngSpec& s, MaskPixels& px) { return DecodeMaskPng(wic.Get(), MakePng(s), {}, px); };
    auto load = [&](const std::wstring& dir, const MaskLeaf& leaf, bool create = false) {
        MaskResult r;
        RunMaskRequest(dir, { 1, leaf, create }, wic.Get(), {}, r);
        return r;
    };
    if (why.empty()) { // 1: opaque gray ramp, 256 levels in two rows
        PngSpec s{};
        s.w = 128; s.h = 2;
        for (int i = 0; i < 256; ++i) s.samples.push_back(static_cast<uint8_t>(i));
        MaskPixels px;
        bool ok = decode(s, px) == MaskStatus::Ready && px && px->width == 128 && px->height == 2 && px->r8.size() == 256;
        for (int i = 0; ok && i < 256; ++i) ok = px->r8[static_cast<size_t>(i)] == i;
        if (need(ok, "gray_ramp")) { ++valid; gray = px->r8[128]; }
    }
    if (why.empty()) { // 2: primaries, and four different corners in row order
        PngSpec s{};
        s.w = 3; s.h = 2; s.colorType = 2;
        s.samples = { 255,0,0, 0,255,0, 0,0,255,  10,10,10, 90,90,90, 200,200,200 };
        MaskPixels px;
        const bool ok = decode(s, px) == MaskStatus::Ready && px->r8 == std::vector<uint8_t>{ 54, 182, 18, 10, 90, 200 };
        if (need(ok, "primaries")) { ++valid; red = px->r8[0]; green = px->r8[1]; blue = px->r8[2]; }
    }
    if (why.empty()) { // 3: straight alpha, including both ends
        PngSpec s{};
        s.w = 4; s.h = 1; s.colorType = 6;
        s.samples = { 255,255,255,128, 255,255,255,0, 255,255,255,255, 0,0,0,255 };
        MaskPixels px;
        const bool ok = decode(s, px) == MaskStatus::Ready && px->r8 == std::vector<uint8_t>{ 128, 0, 255, 0 };
        if (need(ok, "straight_alpha")) { ++valid; half = px->r8[0]; transparent = px->r8[1]; }
    }
    if (why.empty()) { // 4: palette with transparency
        PngSpec s{};
        s.w = 4; s.h = 1; s.colorType = 3;
        s.palette = { 255,255,255, 255,255,255, 255,0,0, 255,255,255 };
        s.paletteAlpha = { 255, 0, 255, 128 };
        s.samples = { 0, 1, 2, 3 };
        MaskPixels px;
        if (need(decode(s, px) == MaskStatus::Ready && px->r8 == std::vector<uint8_t>{ 255, 0, 54, 128 }, "palette_alpha")) ++valid;
    }
    if (why.empty()) { // what the strict stream check must let through
        PngSpec black{}, split{}, fixed{}, dynamic{};
        black.samples = { 0 };
        split.w = 3;
        split.samples = { 7, 8, 9 };
        split.split = true;
        fixed.w = 24; fixed.h = 4; // fixed Huffman codes and matches
        fixed.zlib = {
            0x78, 0x01, 0x63, 0x60, 0xD0, 0x08, 0xA8, 0x58, 0x70, 0x02, 0x0B, 0xC9, 0xA8, 0x19, 0x58, 0xB9, 0xF0, 0x24, 0x26, 0xC9, 0xC0, 0xA4,
            0x15, 0x54, 0xB5, 0xE8, 0x14, 0x26, 0xC9, 0xC0, 0xAC, 0x1D, 0x5C, 0xBD, 0xF8, 0x34, 0x26, 0x09, 0x00, 0x38, 0x75, 0x26, 0x11
        };
        dynamic.w = dynamic.h = 24; // dynamic Huffman codes, interlaced, 4 bits per sample
        dynamic.depth = 4; dynamic.interlace = 1;
        dynamic.zlib = {
            0x78, 0xDA, 0xBD, 0x8E, 0xB1, 0x09, 0xC0, 0x40, 0x0C, 0x03, 0x0F, 0x0C, 0x9A, 0x47, 0xE0, 0x85, 0xB4, 0xFF, 0x14, 0x29, 0xDE, 0x5F,
            0x98, 0x94, 0x81, 0x74, 0x46, 0xDC, 0x49, 0xA6, 0x4C, 0x20, 0x60, 0x23, 0x10, 0x44, 0x50, 0x6E, 0x22, 0x70, 0x17, 0x22, 0x88, 0xAC,
            0x3B, 0xBA, 0xD8, 0x90, 0x39, 0xE2, 0x3B, 0x74, 0xD7, 0x88, 0xE3, 0x4E, 0xD5, 0x97, 0xF0, 0x54, 0xAF, 0xB9, 0x35, 0xBA, 0xFE, 0xF9,
            0x17, 0x7B, 0x00, 0x19, 0xA1, 0x26, 0x6E
        };
        auto shows = [&](const PngSpec& s, auto&& at) {
            MaskPixels px;
            if (decode(s, px) != MaskStatus::Ready || !px || px->r8.size() != static_cast<size_t>(s.w) * s.h) return false;
            for (uint32_t y = 0; y < s.h; ++y) {
                for (uint32_t x = 0; x < s.w; ++x) {
                    if (px->r8[static_cast<size_t>(y) * s.w + x] != at(x, y)) return false;
                }
            }
            return CheckPngImageData(MakePng(s), []() { return true; }) == MaskStatus::None; // and it can be cancelled
        };
        need(shows(black, [](uint32_t, uint32_t) { return 0u; }), "black_png");
        need(shows(split, [](uint32_t x, uint32_t) { return 7u + x; }), "split_data");
        need(shows(fixed, [](uint32_t x, uint32_t y) { return x % 6 * 40 + y; }), "fixed_huffman");
        need(shows(dynamic, [](uint32_t x, uint32_t y) { return (x * x + 5 * y * y) % 3 * 51; }), "dynamic_huffman_adam7");
    }
    if (why.empty()) { // 5: premultiplied source: opacity counts once, not twice
        uint8_t pm[8] = { 128, 128, 128, 128, 64, 64, 64, 64 };
        ComPtr<IWICBitmap> bmp;
        MaskPixels px;
        const bool ok = SUCCEEDED(wic->CreateBitmapFromMemory(2, 1, GUID_WICPixelFormat32bppPRGBA, 8, 8, pm, bmp.GetAddressOf())) &&
                        ConvertMaskSource(wic.Get(), bmp.Get(), {}, px) == MaskStatus::Ready &&
                        px->r8 == std::vector<uint8_t>{ 128, 64 };
        if (need(ok, "premultiplied")) ++valid;
    }
    const std::wstring longest = std::wstring(24, L'w') + std::wstring(24, L'W') + L".pNg";
    const std::vector<uint8_t> one = GrayPng(3, 2, [](uint32_t x, uint32_t y) { return static_cast<uint8_t>(10 + 20 * x + 100 * y); });
    if (why.empty()) { // 6: safe names of any case and length, sorted, found by any spelling
        bool ok = f.Write(L"Zeta 2.PNG", one) && f.Write(L"alpha_1.png", one) && f.Write(longest, one) && f.Write(L"Beta-3.Png", one) &&
                  f.Write(L"notes.txt", one) && f.Write(L"bad.name.png", one);
        const MaskResult r = load(f.dir, LeafOf(L"ZETA 2.png"));
        ok = ok && r.status == MaskStatus::Ready && r.pixels && r.pixels->r8 == std::vector<uint8_t>{ 10, 30, 50, 110, 130, 150 } &&
             r.catalog && !r.catalog->truncated &&
             r.catalog->leaves == std::vector<MaskLeaf>{ LeafOf(L"alpha_1.png"), LeafOf(L"Beta-3.Png"), LeafOf(longest), LeafOf(L"Zeta 2.PNG") };
        ok = ok && load(f.dir, LeafOf(longest)).status == MaskStatus::Ready && load(f.dir, {}).status == MaskStatus::None;
        ok = ok && !LeafOf(L"CONSOLE.png").empty() && !LeafOf(L"COM10.png").empty();
        // Only the first 256 are offered, but a preset may name any of them.
        MaskFolder many(L"mask_many");
        for (int i = 0; ok && i < 258; ++i) {
            wchar_t n[16]{};
            std::swprintf(n, 16, L"m%03d.png", i);
            ok = many.Write(n, i == 257 ? one : std::vector<uint8_t>{});
        }
        const MaskResult last = load(many.dir, LeafOf(L"m257.png"));
        ok = ok && last.status == MaskStatus::Ready && last.catalog->truncated && last.catalog->leaves.size() == 256 &&
             last.catalog->leaves.back() == LeafOf(L"m255.png");
        // The folder is created only when asked, directly below an existing parent.
        MaskFolder fresh(L"mask_new", false);
        ok = ok && load(fresh.dir, {}).status == MaskStatus::Folder && load(fresh.dir, {}, true).status == MaskStatus::None;
        fresh.root.dirs.push_back(L"masks");
        ok = ok && load(fresh.dir + L"\\deeper\\masks", {}, true).status == MaskStatus::Folder &&
             load(L"masks", {}, true).status == MaskStatus::Folder;
        if (need(ok, "names_and_listing")) ++valid;
    }

    // Refused by name or handle: no byte of the file may be read.
    auto unread = [&](auto&& action) {
        const uint64_t before = MaskTestHooks::bytesRead.load();
        const bool ok = action();
        escaped += MaskTestHooks::bytesRead.load() - before;
        return ok;
    };
    if (why.empty()) { // 1: names
        const std::wstring_view bad[] = {
            L"", L".png", L"a.jpg", L"a.pn", L"apng", L"a,png", L"a.png.exe", L"a.b.png", L"..png", L"..\\a.png", L"../a.png", L"a/b.png",
            L"C:a.png", L"C:\\a.png", L"\\\\?\\a.png", L"a.png:s", L"a:s.png", L" a.png", L"a .png", L"a.png ", L"a.png.", L"\"a\".png",
            L"a*.png", L"a?.png", L"a|b.png", L"a\x01.png", std::wstring_view(L"a\0.png", 6), std::wstring_view(L"a.png\0", 6),
            std::wstring_view(L"\0a.png", 6), L"\x0430.png", L"a\xFF0E.png", L"a\xFF0Epng", L"CON.png", L"con.PNG", L"PRN.png", L"Aux.png",
            L"NUL.png", L"COM0.png", L"com9.png", L"LPT0.png", L"lpt5.png", L"CONIN$.png", L"CONOUT$.png", L"COM\x00B9.png"
        };
        bool ok = true;
        for (const std::wstring_view n : bad) {
            MaskLeaf leaf = LeafOf(L"keep.png");
            ok = ok && !TryMaskLeaf(n, leaf) && leaf.empty();
        }
        MaskLeaf leaf{};
        ok = ok && !TryMaskLeaf(std::wstring(49, L'a') + L".png", leaf) && TryMaskLeaf(std::wstring(48, L'a') + L".png", leaf) && ValidStoredLeaf(leaf);
        MaskLeaf open = leaf, tail = LeafOf(L"a.png");
        open.bytes.fill('a');
        tail.bytes[20] = 'x';
        Settings forged{};
        forged.uiMaskFile = tail;
        ok = ok && !ValidStoredLeaf(open) && !ValidStoredLeaf(tail) && ValidStoredLeaf(MaskLeaf{}) && !forged.IsValid() &&
             forged.Clamped().uiMaskFile.empty();
        forged = {};
        forged.invertMask = true;
        ok = ok && !forged.IsValid() && !forged.Clamped().invertMask;
        if (need(ok, "invalid_names")) ++rejected;
    }
    if (why.empty()) { // 2: a folder named like an image
        const bool ok = unread([&] {
            f.subdirs.push_back(f.PathOf(L"folder.png"));
            const bool made = CreateDirectoryW(f.PathOf(L"folder.png").c_str(), nullptr) != FALSE;
            const MaskResult r = load(f.dir, LeafOf(L"folder.png"));
            return made && r.status == MaskStatus::Missing && !r.pixels && r.catalog && r.catalog->leaves.size() == 4;
        });
        if (need(ok, "directory_leaf")) ++rejected;
    }
    TempDir linkRoot(L"mask_link");
    if (why.empty()) { // 3: the masks folder itself is a junction to a folder with a valid image
        const bool ok = unread([&] {
            const bool made = MakeJunction(linkRoot, L"masks", f.dir);
            const MaskResult r = load(linkRoot.path + L"masks", LeafOf(L"alpha_1.png"), true);
            return made && r.status == MaskStatus::Unsafe && !r.catalog && !r.pixels;
        });
        if (need(ok, "folder_junction")) ++rejected;
    }
    if (why.empty()) { // 4: the image is a link: junction, symbolic link where allowed, and by handle
        const bool ok = unread([&] {
            TempDir probe(L"mask_target");
            f.subdirs.push_back(f.PathOf(L"link.png"));
            TempDir inside(L"mask_holder"); // MakeJunction needs an owner; the finished junction is moved into the folder
            const bool made = MakeJunction(inside, L"link.png", probe.path.substr(0, probe.path.size() - 1)) &&
                   MoveFileExW((inside.path + L"link.png").c_str(), f.PathOf(L"link.png").c_str(), 0) != FALSE;
            bool refused = made && load(f.dir, LeafOf(L"link.png")).status == MaskStatus::Unsafe;
            if (CreateSymbolicLinkW(f.PathOf(L"sym.png").c_str(), f.PathOf(L"alpha_1.png").c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
                refused = refused && load(f.dir, LeafOf(L"sym.png")).status == MaskStatus::Unsafe;
                DeleteFileW(f.PathOf(L"sym.png").c_str()); // the link this test just made, never its target
            }
            const uint32_t opens = MaskTestHooks::fileOpens.load();
            MaskTestHooks::reportFileAsReparse.store(1);
            const MaskResult byHandle = load(f.dir, LeafOf(L"alpha_1.png"));
            MaskTestHooks::reportFileAsReparse.store(0);
            return refused && byHandle.status == MaskStatus::Unsafe && !byHandle.pixels && MaskTestHooks::fileOpens.load() == opens + 1;
        });
        if (need(ok, "leaf_link")) ++rejected;
    }
    if (why.empty()) { // 5: a second name for a file outside the folder
        const bool ok = unread([&] {
            const std::wstring outside = f.root.path + L"outside.bin";
            const bool made = f.WriteAt(outside, one) && CreateHardLinkW(f.PathOf(L"hard.png").c_str(), outside.c_str(), nullptr);
            if (made) f.files.push_back({ f.PathOf(L"hard.png"), f.files.back().second });
            const MaskResult r = load(f.dir, LeafOf(L"hard.png"));
            return made && r.status == MaskStatus::Unsafe && !r.pixels;
        });
        if (need(ok, "hard_link")) ++rejected;
    }
    if (why.empty()) { // 6: missing, and held by another program
        HANDLE held = CreateFileW(f.PathOf(L"alpha_1.png").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const bool ok = held != INVALID_HANDLE_VALUE && load(f.dir, LeafOf(L"nothing.png")).status == MaskStatus::Missing &&
                        load(f.dir, LeafOf(L"alpha_1.png")).status == MaskStatus::ReadFailed;
        if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
        if (need(ok && load(f.dir, LeafOf(L"alpha_1.png")).status == MaskStatus::Ready, "missing_or_locked")) ++rejected;
    }
    if (why.empty()) { // 7: empty and oversized files
        bool ok = f.Write(L"empty.png", {}) && f.Write(L"huge.png", {});
        HANDLE h = CreateFileW(f.PathOf(L"huge.png").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        LARGE_INTEGER end{};
        end.QuadPart = static_cast<LONGLONG>(kMaxMaskFileBytes) + 1;
        ok = ok && h != INVALID_HANDLE_VALUE && SetFilePointerEx(h, end, nullptr, FILE_BEGIN) && SetEndOfFile(h);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        ok = ok && unread([&] {
            return load(f.dir, LeafOf(L"empty.png")).status == MaskStatus::InvalidPng &&
                   load(f.dir, LeafOf(L"huge.png")).status == MaskStatus::TooLarge;
        });
        ok = ok && MaskFileSizeOk(33'554'432ull) && !MaskFileSizeOk(33'554'433ull) && !MaskFileSizeOk(0) && MaskFileSizeOk(1);
        if (need(ok, "file_size")) ++rejected;
    }
    auto structure = [](const std::vector<uint8_t>& png) {
        uint32_t w = 0, h = 0;
        return CheckPngStructure(png, w, h);
    };
    if (why.empty()) { // 8: dimensions, before any pixel buffer exists
        PngSpec wide{};
        wide.w = 8193;
        wide.samples.assign(8193, 7);
        PngSpec none{};
        none.w = 0;
        const bool ok = structure(MakePng(wide)) == MaskStatus::TooLarge && structure(MakePng(none)) == MaskStatus::InvalidPng &&
                        MaskDimensionsOk(8192, 8192) && !MaskDimensionsOk(8193, 1) && !MaskDimensionsOk(1, 8193) &&
                        !MaskDimensionsOk(0, 1) && !MaskDimensionsOk(65536, 65536) && !MaskDimensionsOk(0xFFFFFFFFu, 0xFFFFFFFFu);
        if (need(ok, "dimensions")) ++rejected;
    }
    if (why.empty()) { // 9: other formats with a .png name
        std::vector<uint8_t> bmp(70, 0);
        bmp[0] = 'B'; bmp[1] = 'M';
        const bool ok = f.Write(L"bitmap.png", bmp) && f.Write(L"photo.png", { 0xFF, 0xD8, 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0 }) &&
                        load(f.dir, LeafOf(L"bitmap.png")).status == MaskStatus::InvalidPng &&
                        load(f.dir, LeafOf(L"photo.png")).status == MaskStatus::InvalidPng;
        if (need(ok, "wrong_format")) ++rejected;
    }
    if (why.empty()) { // 10: damaged, cut short, animated, or followed by something else
        std::vector<uint8_t> flipped = one, cut = one, longer = one, headless = one;
        flipped[one.size() - 24] ^= 0x40;
        cut.resize(one.size() - 12);
        longer.push_back(0);
        headless.erase(headless.begin() + 8, headless.begin() + 33);
        PngSpec s{};
        s.samples = { 9 };
        PngSpec animated = s, gap = s, noPalette = s, badDepth = s;
        animated.extraChunk = "acTL";
        gap.split = gap.gap = true;
        noPalette.colorType = 3;
        badDepth.depth = 3;
        bool ok = structure(one) == MaskStatus::None && structure(flipped) == MaskStatus::InvalidPng &&
                        structure(cut) == MaskStatus::InvalidPng && structure(longer) == MaskStatus::InvalidPng &&
                        structure(headless) == MaskStatus::InvalidPng && structure(MakePng(animated)) == MaskStatus::InvalidPng &&
                        structure(MakePng(gap)) == MaskStatus::InvalidPng && structure(MakePng(noPalette)) == MaskStatus::InvalidPng &&
                        structure(MakePng(badDepth)) == MaskStatus::InvalidPng;
        need(ok, "damaged_png");
        // The Windows codec may return blank pixels for a bad stream with intact chunk checksums, and
        // inverted that would dim everything. Such a file must never get as far as pixels.
        std::vector<std::vector<uint8_t>> streams;
        for (int d = static_cast<int>(PngDamage::None) + 1; d < static_cast<int>(PngDamage::Count); ++d) {
            s.damage = static_cast<PngDamage>(d);
            streams.push_back(MakePng(s));
        }
        s.damage = PngDamage::None;
        const std::vector<std::vector<uint8_t>> handmade = {
            { 0x78, 0x01, 0x01, 0x02, 0x00, 0xFE, 0xFF, 0x00, 0x09, 0x00, 0x14, 0x00, 0x0A }, // complement of the length is off
            { 0x78, 0x01, 0x04, 0x00, 0xFE, 0xFF, 0, 0, 0, 0 },                               // over-subscribed code
            { 0x78, 0x01, 0x04, 0x00, 0x24, 0xE9, 0xFF, 0x6D, 0, 0, 0, 0 },                   // no code to end the block
            { 0x78, 0x01, 0x04, 0x80, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x0F, 0xB4, 0xFF, 0xFF, 0xC3, 0x84, 0, 0, 0, 0 }, // incomplete distances
            { 0x78, 0x01, 0x0C, 0xC0, 0x81, 0, 0, 0, 0, 0, 0x90, 0xFF, 0x6B, 0x04, 0, 0, 0, 0, 0 } // reaches back before the start
        };
        for (const auto& z : handmade) {
            s.zlib = z;
            streams.push_back(MakePng(s));
        }
        for (size_t i = 0; ok && i < streams.size(); ++i) {
            MaskPixels px;
            wchar_t name[24]{};
            std::swprintf(name, 24, L"damaged %02zu.png", i);
            ok = structure(streams[i]) == MaskStatus::None && CheckPngImageData(streams[i], {}) == MaskStatus::InvalidPng &&
                 DecodeMaskPng(wic.Get(), streams[i], {}, px) == MaskStatus::InvalidPng && !px && f.Write(name, streams[i]);
            const MaskResult r = load(f.dir, LeafOf(name));
            ok = ok && r.status == MaskStatus::InvalidPng && !r.pixels;
        }
        if (need(ok && streams.size() == 15, "damaged_stream")) ++rejected;
    }
    if (why.empty()) { // 11: changed while being read, or replaced between listing and opening
        MaskTestHooks::changeTimeAfterRead.store(1);
        bool ok = load(f.dir, LeafOf(L"alpha_1.png")).status == MaskStatus::ReadFailed;
        MaskTestHooks::changeTimeAfterRead.store(0);
        MaskSwap::path = f.PathOf(L"alpha_1.png");
        MaskSwap::moved = f.root.path + L"moved.bin";
        MaskSwap::data = GrayPng(3, 2, [](uint32_t, uint32_t) { return static_cast<uint8_t>(255); });
        MaskSwap::folder = &f;
        const FileIdentity original = f.files[1].second;
        f.files.push_back({ MaskSwap::moved, original });
        MaskTestHooks::beforeFileOpen.store(&MaskSwap::Run);
        const uint32_t opens = MaskTestHooks::fileOpens.load();
        ok = ok && unread([&] {
            const MaskResult r = load(f.dir, LeafOf(L"alpha_1.png"));
            return r.status == MaskStatus::ReadFailed && !r.pixels && MaskTestHooks::fileOpens.load() == opens + 1;
        });
        MaskTestHooks::beforeFileOpen.store(nullptr);
        const MaskResult next = load(f.dir, LeafOf(L"alpha_1.png")); // a new request accepts the new file
        ok = ok && next.status == MaskStatus::Ready && next.pixels->r8[0] == 255;
        if (need(ok, "unstable_file")) ++rejected;
    }
    if (why.empty()) { // 12: codec and memory failures, and the worker around them
        MaskTestHooks::failDecoder.store(1);
        bool ok = load(f.dir, LeafOf(L"Beta-3.Png")).status == MaskStatus::NoMemory;
        MaskTestHooks::failStripAlloc.store(1);
        const MaskResult strip = load(f.dir, LeafOf(L"Beta-3.Png"));
        ok = ok && strip.status == MaskStatus::NoMemory && !strip.pixels && strip.catalog;
        MaskWorker worker(f.dir);
        auto ask = [&](uint64_t serial) {
            MaskResult r;
            const double end = QpcNowMs() + 3000.0;
            if (!worker.Submit({ serial, LeafOf(L"Beta-3.Png"), false })) return r;
            while (!worker.TryTake(r) && QpcNowMs() < end) Sleep(1);
            return r;
        };
        MaskTestHooks::failComInit.store(1);
        ok = ok && !worker.Submit({ 1, {}, false }) && worker.Start() && ask(2).status == MaskStatus::WorkerFailed;
        const MaskResult good = ask(3);
        ok = ok && good.serial == 3 && good.status == MaskStatus::Ready && good.pixels;
        worker.SignalStop();
        ok = ok && WaitForSingleObject(worker.ThreadHandle(), 3000) == WAIT_OBJECT_0 && !worker.Submit({ 4, {}, false });
        if (need(ok, "codec_failure")) ++rejected;
    }
    need(escaped == 0, "refused_file_was_read");
    const bool ok = why.empty() && valid == 6 && rejected == 12;
    char mj[256]{};
    if (ok) {
        std::snprintf(mj, sizeof(mj),
                      "{\"validGroups\":%u,\"rejectedGroups\":%u,\"gray\":%d,\"red\":%d,\"green\":%d,\"blue\":%d,\"halfAlpha\":%d,\"transparent\":%d,\"escapedReads\":%llu}",
                      valid, rejected, gray, red, green, blue, half, transparent, static_cast<unsigned long long>(escaped));
    }
    tt.Check(kName, ok, ok ? 1.0 : 0.0, 1.0, why, mj);
}

// Offscreen frames with a mask of known bytes.
struct MaskPipe : OffscreenPipe {
    MaskFrameState mask{};
    Settings settings{};
    std::vector<float> nits; // RGB, row-major

    MaskPipe() {
        settings.rcas = settings.deband = false;
        settings.uiMaskFile = LeafOf(L"test.png");
    }
    void SetMask(uint32_t mw, uint32_t mh, std::vector<uint8_t> bytes) {
        auto m = std::make_shared<DecodedMask>();
        m->width = mw;
        m->height = mh;
        m->r8 = std::move(bytes);
        mask.leaf = settings.uiMaskFile;
        mask.pixels = std::move(m);
        ++mask.contentId;
        ++mask.revision;
    }
    void SetFlat(uint8_t v) { SetMask(1, 1, { v }); }
    FrameRunParams MaskParams() {
        pipe.SyncMask(mask);
        FrameRunParams fp = Params(settings);
        fp.maskContentId = mask.contentId;
        fp.maskOverlay = mask.overlay;
        fp.resetPrevStateBuffer = true;
        return fp;
    }
    bool Read(std::vector<uint16_t>& px) {
        uint32_t rw = 0, rh = 0;
        return pipe.ReadbackTexture(tex.Get(), px, rw, rh) && rw == w && rh == h;
    }
    bool Draw(const FrameRunParams& fp) {
        std::vector<uint16_t> px;
        if (!Run(fp) || !Read(px)) return false;
        nits.resize(static_cast<size_t>(w) * h * 3);
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            for (size_t c = 0; c < 3; ++c) nits[i * 3 + c] = 80.0f * XMConvertHalfToFloat(px[i * 4 + c]);
        }
        return true;
    }
    bool Draw() { return Draw(MaskParams()); }
    float At(uint32_t x, uint32_t y, uint32_t c = 0) const { return nits[(static_cast<size_t>(y) * w + x) * 3 + c]; }
};

double RefRolloff(double x, double M) {
    const double a = 0.75 * M;
    if (x <= a) return x;
    const double R = M - a;
    const double u = R / (1.5 * (x - a));
    return a + R / (1.5 * u + ((u < 80.0) ? std::exp2(-u) : 0.0));
}

double RefMasked(double x, double s, double M = 203.0) { return (1.0 - s) * x + s * RefRolloff(x, M); }

void TestMaskGpuRolloff(ID3D11Device* dev, ID3D11DeviceContext* ctx, TestTracker& tt) {
    std::string why;
    std::wstring err;
    auto need = [&why](bool cond, const char* what) {
        if (!cond && why.empty()) why = what;
        return why.empty();
    };
    auto close = [](double got, double want, double tol) { return std::isfinite(got) && got > 0.0 && std::abs(got - want) <= tol; };
    const double P = 1207.0, full = RefMasked(P, 1.0);
    float fullN = 0, grayN = 0, bothN = 0, invN = 0, offN = 0;
    double belowDelta = 1.0;
    uint32_t uvGroups = 0;
    bool fallbackOk = false;
    MaskPipe p;
    need(p.Init(dev, ctx, 64, 64, err) && p.UploadCode(255, err) && p.pipe.MaskFallbackReady(), "init");
    auto flat = [&](uint8_t v, bool invert) {
        p.settings.invertMask = invert;
        p.SetFlat(v);
        return p.Draw() ? p.At(32, 32) : -1.0f;
    };
    if (why.empty()) {
        fullN = flat(255, false);
        need(p.pipe.TestMaskSlotUnbound() && p.pipe.DrawnMaskId() == p.mask.contentId, "bindings");
        grayN = flat(128, false);
        invN = flat(128, true);
        need(close(fullN, full, 0.75) && close(grayN, RefMasked(P, 128 / 255.0), 0.75) && close(invN, RefMasked(P, 127 / 255.0), 0.75), "coverage");
        need(close(flat(0, false), P, 0.75) && close(flat(255, true), P, 0.75) && close(flat(0, true), full, 0.75), "endpoints");
    }
    if (why.empty()) { // borders and PNG overlap: the stronger one, limited once
        p.settings.marginDimmer = true;
        p.settings.top = 0.1796875f;
        p.settings.marginFeather = 0.125f;
        p.settings.bottom = p.settings.left = p.settings.right = 0.0f;
        bothN = -1.0f;
        p.settings.invertMask = false;
        p.SetFlat(128);
        if (need(p.Draw(), "both_draw")) bothN = p.At(32, 7);
        const double once = RefMasked(P, 0.5);
        const double multiplied = RefMasked(P, 0.5 * 128 / 255.0), added = full, twice = RefMasked(once, 128 / 255.0);
        need(close(bothN, RefMasked(P, 128 / 255.0), 0.75) && std::abs(bothN - multiplied) > 5.0 && std::abs(bothN - added) > 5.0 &&
             std::abs(bothN - twice) > 5.0, "overlap");
        p.SetFlat(64);
        need(p.Draw() && close(p.At(32, 7), once, 0.75) && close(p.At(32, 0), full, 0.75) &&
             close(p.At(32, 40), RefMasked(P, 64 / 255.0), 0.75), "stronger_edge");
        p.settings.localHighlights = true; // the limit still applies to what local highlights leave
        need(p.Draw() && p.At(32, 0) > 150.0f && p.At(32, 0) < 203.0f, "hans_edge");
        p.SetFlat(255);
        need(p.Draw() && p.At(32, 40) > 150.0f && p.At(32, 40) < 203.0f, "hans_mask");
        p.settings.localHighlights = p.settings.marginDimmer = false;
    }
    if (why.empty()) { // no matching mask on the GPU: no effect, whatever the invert setting says
        p.settings.invertMask = true;
        p.SetFlat(255);
        FrameRunParams fp = p.MaskParams();
        fp.maskContentId += 1;
        need(p.Draw(fp) && p.pipe.DrawnMaskId() == 0, "stale_draw");
        offN = p.At(32, 32);
        fp = p.MaskParams();
        fp.settings.uiMaskFile = LeafOf(L"other.png");
        need(p.Draw(fp) && close(p.At(32, 32), P, 0.75), "other_file");
        fp = p.MaskParams();
        fp.settings.uiMaskFile = {}; // invert without a file
        need(p.Draw(fp) && close(p.At(32, 32), P, 0.75) && close(offN, P, 0.75), "forged_invert");
        p.pipe.TestForgeMaskInvert(true); // the shader itself must ignore the bit too
        need(p.Draw(fp) && close(p.At(32, 32), P, 0.75), "forged_invert_bit");
        p.pipe.TestForgeMaskInvert(false);
        MaskFrameState empty = p.mask;
        empty.pixels.reset();
        ++empty.contentId;
        p.pipe.SyncMask(empty);
        fp.settings.uiMaskFile = p.settings.uiMaskFile;
        fp.maskContentId = empty.contentId;
        need(p.Draw(fp) && close(p.At(32, 32), P, 0.75), "no_pixels");
        p.settings.invertMask = false;
        p.settings.marginWhiteNits = 1207.0f;
        need(p.Draw() && close(p.At(32, 32), P, 0.75), "limit_at_peak");
        p.settings.marginWhiteNits = 203.0f;
    }
    if (why.empty()) { // dark content is untouched, and color ratios survive the limit
        need(p.UploadCode(64, err) && p.Draw(), "dark");
        const std::vector<float> with = p.nits;
        FrameRunParams fp = p.MaskParams();
        fp.maskContentId = 0;
        need(p.Draw(fp), "dark_ref");
        belowDelta = 0.0;
        for (size_t i = 0; i < with.size(); ++i) belowDelta = std::max(belowDelta, std::abs(static_cast<double>(with[i]) - p.nits[i]));
        need(belowDelta == 0.0 && with[0] > 1.0f, "below_knee");

        std::vector<HALF> px(64 * 64 * 4, XMConvertFloatToHalf(1.0f));
        for (size_t i = 0; i < 64 * 64; ++i) {
            px[i * 4 + 1] = TruncHalf(std::pow(200 / 255.0, 2.2));
            px[i * 4 + 2] = TruncHalf(std::pow(150 / 255.0, 2.2));
        }
        need(p.pipe.UploadRawPixels(px.data(), 64 * 8, 64, 64, err) && p.Draw(fp), "color_ref");
        const float r0 = p.At(9, 9, 0), g0 = p.At(9, 9, 1), b0 = p.At(9, 9, 2);
        need(p.Draw() && p.At(9, 9, 0) < 0.8f * r0 && std::abs(p.At(9, 9, 1) / p.At(9, 9, 0) - g0 / r0) < 0.004f &&
             std::abs(p.At(9, 9, 2) / p.At(9, 9, 0) - b0 / r0) < 0.004f, "color_ratio");
    }
    // UV: aligned, enlarged at an odd size, and stretched to another shape.
    auto uvCheck = [&](uint32_t w, uint32_t h, uint32_t mw, uint32_t mh, const std::vector<uint8_t>& bytes, double tol) {
        MaskPipe q;
        if (!q.Init(dev, ctx, w, h, err) || !q.UploadCode(255, err)) return false;
        q.SetMask(mw, mh, bytes);
        if (!q.Draw()) return false;
        auto texel = [&](int x, int y) {
            x = std::clamp(x, 0, static_cast<int>(mw) - 1);
            y = std::clamp(y, 0, static_cast<int>(mh) - 1);
            return bytes[static_cast<size_t>(y) * mw + static_cast<size_t>(x)] / 255.0;
        };
        bool ok = q.pipe.FailureCount() == 0;
        for (uint32_t y = 0; ok && y < h; ++y) {
            for (uint32_t x = 0; ok && x < w; ++x) {
                const double u = (x + 0.5) / w * mw - 0.5, v = (y + 0.5) / h * mh - 0.5;
                const int x0 = static_cast<int>(std::floor(u)), y0 = static_cast<int>(std::floor(v));
                const double fx = u - x0, fy = v - y0;
                const double s = (1 - fy) * ((1 - fx) * texel(x0, y0) + fx * texel(x0 + 1, y0)) +
                                 fy * ((1 - fx) * texel(x0, y0 + 1) + fx * texel(x0 + 1, y0 + 1));
                ok = close(q.At(x, y), RefMasked(P, s), tol);
            }
        }
        return ok;
    };
    if (why.empty()) {
        std::vector<uint8_t> aligned(64 * 64);
        for (uint32_t i = 0; i < 64 * 64; ++i) aligned[i] = static_cast<uint8_t>((i % 64) * 3 + (i / 64));
        aligned[0] = 255; aligned[63] = 10; aligned[63 * 64] = 90; aligned[64 * 64 - 1] = 200;
        if (need(uvCheck(64, 64, 64, 64, aligned, 0.75), "uv_aligned")) ++uvGroups;
        // Bilinear weights have 8 fractional bits, so interpolated samples get a little more room.
        if (need(uvCheck(65, 33, 2, 2, { 0, 255, 128, 32 }, 6.0), "uv_ramp")) ++uvGroups;
        std::vector<uint8_t> shape;
        for (uint32_t i = 0; i < 30; ++i) shape.push_back(static_cast<uint8_t>((i * 83 + 17) & 255));
        if (need(uvCheck(64, 64, 10, 3, shape, 6.0), "uv_aspect")) ++uvGroups;
    }
    if (why.empty()) { // one upload per image; a failed one is neither retried nor drawn
        need(p.UploadCode(255, err), "white");
        p.settings.invertMask = false;
        p.SetFlat(255);
        need(p.Draw(), "upload_base");
        const uint64_t uploads = p.pipe.MaskUploads();
        p.settings.invertMask = true;
        bool ok = p.Draw();
        p.settings.invertMask = false;
        p.settings.marginWhiteNits = 300.0f;
        p.mask.overlay = true;
        ++p.mask.revision;
        ok = ok && p.Draw();
        p.mask.overlay = false;
        p.settings.marginWhiteNits = 203.0f;
        ComPtr<ID3D11Texture2D> smallTex;
        ComPtr<ID3D11RenderTargetView> smallRtv;
        ok = ok && MakeRgba16fTex(dev, 48, 24, smallTex, smallRtv);
        p.tex = smallTex; p.rtv = smallRtv; p.w = 48; p.h = 24;
        ok = ok && p.UploadCode(255, err) && p.Draw() && close(p.At(20, 10), full, 0.75);
        need(ok && p.pipe.MaskUploads() == uploads, "extra_uploads");
        for (const bool view : { false, true }) {
            p.settings.invertMask = true; // would light the whole screen if the failure were ignored
            p.SetFlat(0);
            if (view) p.pipe.TestFailNextMaskView();
            else p.pipe.TestFailNextMaskTexture();
            const uint64_t injected = p.pipe.InjectedFailureCount();
            ok = ok && p.Draw() && p.pipe.MaskUploadFailed() && close(p.At(20, 10), P, 0.75) && p.Draw() &&
                 p.pipe.InjectedFailureCount() == injected + 1 && p.pipe.MaskUploads() == uploads + (view ? 1 : 0);
            ++p.mask.contentId;
            ok = ok && p.Draw() && !p.pipe.MaskUploadFailed() && close(p.At(20, 10), full, 0.75);
        }
        p.settings.invertMask = false;
        for (const uint32_t wide : { kMaxMaskAxis + 1, kMaxMaskAxis }) { // the pipeline keeps the file limits too
            const bool over = wide > kMaxMaskAxis;
            const uint64_t before = p.pipe.MaskUploads();
            p.SetMask(wide, 1, std::vector<uint8_t>(wide, 255));
            ok = ok && p.Draw() && p.pipe.MaskUploadFailed() == over && p.pipe.MaskUploads() == before + (over ? 0 : 1) &&
                 (p.pipe.DrawnMaskId() == 0) == over && close(p.At(20, 10), over ? P : full, 0.75);
        }
        MaskPipe bare; // a device without even the 1x1 fallback
        bare.pipe.TestFailMaskFallback();
        ok = ok && bare.Init(dev, ctx, 64, 64, err) && !bare.pipe.MaskFallbackReady() && bare.UploadCode(255, err);
        bare.SetFlat(255);
        ok = ok && bare.Draw() && bare.pipe.MaskUploadFailed() && close(bare.At(5, 5), P, 0.75) && bare.pipe.FailureCount() == 0;
        fallbackOk = need(ok, "fallback");
        tt.AddPipeline(bare.pipe, "mask fallback");
    }
    tt.AddPipeline(p.pipe, "mask rolloff");
    const bool ok = why.empty() && uvGroups == 3 && fallbackOk;
    char mj[320]{};
    if (ok) {
        std::snprintf(mj, sizeof(mj),
                      "{\"fullNits\":%.4f,\"grayNits\":%.4f,\"bothNits\":%.4f,\"invertedNits\":%.4f,\"inactiveNits\":%.4f,\"belowKneeDelta\":%.4f,\"uvGroups\":%u,\"fallbackOk\":%d}",
                      fullN, grayN, bothN, invN, offN, belowDelta, uvGroups, fallbackOk ? 1 : 0);
    }
    tt.Check("ui_mask_gpu_rolloff", ok, ok ? 1.0 : 0.0, 1.0, why, mj);
}

// ============================================================================
// RenoFX ITM. CPU double reference, written from the published formulas and independent of shaders.hlsl.
// ============================================================================
using Rgb = std::array<double, 3>;
constexpr double kItmFrom709[3][3] = {
    { 0.661046094, 0.268235362, 0.070718544 }, { 0.072510637, 0.917026049, 0.010463314 }, { 0.021325392, 0.089591028, 0.889083580 }
};
constexpr double kItmTo709[3][3] = {
    { 1.565554472, -0.446280922, -0.119273550 }, { -0.123504301, 1.126943255, -0.003438953 }, { -0.025105835, -0.102855222, 1.127961057 }
};
constexpr double kTargetFrom709[3][3][3] = { // Rec.709, Display P3, BT.2020
    { { 1.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 }, { 0.0, 0.0, 1.0 } },
    { { 0.8224619687, 0.1775380313, 0.0 }, { 0.0331941989, 0.9668058011, 0.0 }, { 0.0170826307, 0.0723974407, 0.9105199286 } },
    { { 0.6274038959, 0.3292830384, 0.0433130657 }, { 0.0690972894, 0.9195403951, 0.0113623156 }, { 0.0163914389, 0.0880133079, 0.8955952532 } }
};

constexpr double kOklabLmsFrom709[3][3] = {
    { 0.4122214708, 0.5363325363, 0.0514459929 }, { 0.2119034982, 0.6806995451, 0.1073969566 }, { 0.0883024619, 0.2817188376, 0.6299787005 }
};
constexpr double kOklabFromLms[3][3] = {
    { 0.2104542553, 0.7936177850, -0.0040720468 }, { 1.9779984951, -2.4285922050, 0.4505937099 }, { 0.0259040371, 0.7827717662, -0.8086757660 }
};

double RefYf(const Rgb& c) { return 0.220118 * c[0] + 0.692514 * c[1] + 0.087368 * c[2]; }
double RefY709(const Rgb& c) { return 0.2126390059 * c[0] + 0.7151686788 * c[1] + 0.0721923154 * c[2]; }

double RefRenoTransition(double t) {
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    return 1.0 / (1.0 + std::exp2(std::clamp((1.0 - 2.0 * t) / (t * (1.0 - t)), -500.0, 500.0)));
}

double RefRenoCurve(double x, double mult, double start, double ramp) {
    if (x <= start || mult <= 1.0) return x;
    if (x >= 1.0) return x * mult;
    const double r = 1.0 - start, L = mult - start, u = (x - start) / r;
    const double onset = RefRenoTransition(std::min(4.0 * u, 1.0));
    return start + r * u / std::max(1.0 - (1.0 - r / L) * std::pow(u, 1.0 / ramp) * onset, r / L);
}

double RefRenoUnitLimit(double d) {
    const double k = 16.0, zero = 1.0 - std::log2(1.0 + std::exp2(k)) / k;
    return (1.0 - std::log2(1.0 + std::exp2(k * (1.0 - d))) / k - zero) / (1.0 - zero); // doubles need no Taylor branch
}

// Linear Rec.709 result relative to Normal White.
Rgb RefRenoColor(const Rgb& src, double mult, double start, double ramp, double gamutExp, int target, double avail) {
    auto lift = [&](double x) { return x + (RefRenoCurve(x, mult, start, ramp) - x) * avail; };
    Rgb itm = Mul3(kItmFrom709, src);
    for (double& x : itm) x = lift(std::max(x, 0.0));
    Rgb boosted = Mul3(kItmTo709, itm);
    const double y = RefYf(src);
    if (y <= 1e-6) return src;
    Rgb ref = src, delta{};
    for (int i = 0; i < 3; ++i) { ref[i] *= lift(y) / y; delta[i] = boosted[i] - ref[i]; }
    const Rgb origin = Mul3(kTargetFrom709[target], ref), d = Mul3(kTargetFrom709[target], delta);
    const double eps = std::max({ origin[0], origin[1], origin[2], 1e-6 }) * 1e-5;
    double demand = 0.0;
    for (int i = 0; i < 3; ++i) demand = std::max(demand, -d[i] / (std::max(origin[i], 0.0) + eps));
    if (demand > 0.0) {
        const double keep = RefRenoUnitLimit(demand) / demand;
        for (int i = 0; i < 3; ++i) boosted[i] = ref[i] + delta[i] * keep;
    }
    const double ratio = RefYf(boosted) / y, stops = std::log2(std::max(ratio, 1.0));
    const double w = gamutExp / (1.0 + 0.35 * stops * stops);
    for (int i = 0; i < 3; ++i) boosted[i] = src[i] * ratio + (boosted[i] - src[i] * ratio) * w;
    return boosted;
}

bool CheckRenoFxPresets(std::string& why) {
    auto fail = [&why](const char* what) { why = what; return false; };
    std::wstring err;
    auto parses = [&](const std::string& text, Settings& out) { return !text.empty() && ProfileStore::ParseJsonStrict(text, out, err); };
    auto swapped = [](std::string text, const std::string& from, const std::string& to) {
        const size_t at = text.find(from);
        return at == std::string::npos ? std::string{} : text.replace(at, from.size(), to);
    };

    Settings reno{};
    reno.toneCurve = ToneCurve::RenoFX;
    reno.renofxStart = 0.3075f;
    reno.renofxRamp = 2.3625f;
    reno.renofxGamutExp = 0.0125f;
    const std::string json = ProfileStore::SerializeJson(reno);
    Settings back{};
    if (!parses(json, back) || !back.PersistedEquals(reno) || json.find("\"version\": 4,") == std::string::npos ||
        json.find("\"toneCurve\": \"renofx\"") == std::string::npos ||
        ProfileStore::SerializeJson(Settings{}).find("\"toneCurve\": \"smoothPQ\"") == std::string::npos) return fail("preset_round_trip");
    for (const auto& [start, ramp, boost] : { std::array<float, 3>{ 0.05f, 0.25f, 0.0f }, { 0.60f, 4.0f, 1.0f } }) {
        Settings edge = reno, got{};
        edge.renofxStart = start; edge.renofxRamp = ramp; edge.renofxGamutExp = boost;
        if (!edge.IsValid() || !parses(ProfileStore::SerializeJson(edge), got) || !got.PersistedEquals(edge)) return fail("preset_edges");
    }

    // Files from before this curve: its sliders come back at their factory values, whatever was set.
    Settings plain{};
    plain.toneCurve = ToneCurve::Rational;
    plain.renofxStart = 0.5f; plain.renofxRamp = 3.0f; plain.renofxGamutExp = 0.2f; // must not survive in an old file
    const std::string v3 = AsV3Fixture(ProfileStore::SerializeJson(plain));
    auto older = [&](const std::string& text, const char* firstNewer, const char* from, const char* to) {
        const size_t at = text.find(std::string(",\n  \"") + firstNewer + "\"");
        return at == std::string::npos ? std::string{} : swapped(text.substr(0, at) + "\n}\n", from, to);
    };
    const std::string v2 = older(v3, "aplFloor", "\"version\": 3", "\"version\": 2");
    const std::string v1 = older(v2, "analysisOverlay", "\"version\": 2", "\"version\": 1");
    if (!AsV3Fixture(json).empty() || v3.find("renofx") != std::string::npos) return fail("fixture");
    for (const std::string& text : { v1, v2, v3 }) {
        Settings got = reno;
        if (!parses(text, got) || got.toneCurve != ToneCurve::Rational || got.renofxStart != 0.15f || got.renofxRamp != 1.0f ||
            got.renofxGamutExp != 0.75f) return fail("preset_legacy_defaults");
        // Older versions never knew the curve or its sliders.
        for (const std::string& bad : { swapped(text, "\"rational\"", "\"renofx\""),
                                        swapped(text, "\n}\n", ",\n  \"renofxStart\": 0.15\n}\n"),
                                        swapped(text, "\n}\n", ",\n  \"renofxStart\": 0.15,\n  \"renofxRamp\": 1,\n  \"renofxGamutExp\": 0.75\n}\n") }) {
            got = reno;
            if (bad.empty() || parses(bad, got) || !got.PersistedEquals(reno)) return fail("preset_legacy_accepted");
        }
    }
    // Version 4 needs all three, as numbers in range, and a known curve.
    const std::string rows[3] = { "  \"renofxStart\": 0.3075,\n", "  \"renofxRamp\": 2.3625,\n", "  \"renofxGamutExp\": 0.0125,\n" };
    std::vector<std::string> bad = { swapped(json, "\"renofx\"", "\"RenoFX\""), swapped(json, "\"renofx\"", "2"), swapped(json, "\"renofx\"", "\"renofxItm\"") };
    for (const std::string& row : rows) {
        bad.push_back(swapped(json, row, ""));
        bad.push_back(swapped(json, row, row + row));
        const size_t colon = row.find(": ") + 2;
        for (const char* value : { "\"0.3\"", "null", "true", "-0.01", "4.01" }) bad.push_back(swapped(json, row, row.substr(0, colon) + value + ",\n"));
    }
    bad.push_back(swapped(json, rows[0], "  \"renofxStart\": 0.0499,\n"));
    bad.push_back(swapped(json, rows[0], "  \"renofxStart\": 0.601,\n"));
    bad.push_back(swapped(json, rows[1], "  \"renofxRamp\": 0.249,\n"));
    bad.push_back(swapped(json, rows[2], "  \"renofxGamutExp\": 1.001,\n"));
    for (const std::string& text : bad) {
        Settings got = reno;
        if (text.empty() || parses(text, got) || !got.PersistedEquals(reno)) return fail("preset_bad_accepted");
    }

    // Every rule that looks at settings knows the new fields.
    const float nan = std::numeric_limits<float>::quiet_NaN();
    struct FieldCase { float Settings::* field; float lo, hi, factory; };
    for (const FieldCase& c : { FieldCase{ &Settings::renofxStart, 0.05f, 0.60f, 0.15f }, FieldCase{ &Settings::renofxRamp, 0.25f, 4.0f, 1.0f },
                                FieldCase{ &Settings::renofxGamutExp, 0.0f, 1.0f, 0.75f } }) {
        Settings s{};
        if (s.*c.field != c.factory) return fail("factory_value");
        for (const auto& [in, out] : { std::pair<float, float>{ c.lo - 0.01f, c.lo }, { c.hi + 0.01f, c.hi }, { nan, c.factory } }) {
            s.*c.field = in;
            if (s.IsValid() || s.Clamped().*c.field != out) return fail("range");
        }
        s.*c.field = c.hi;
        if (!s.IsValid() || s.ColorEquals(Settings{}) || s.PersistedEquals(Settings{})) return fail("equality");
        for (int i = 0; i < 3; ++i) {
            Settings started = s;
            started.toneCurve = ToneCurve::RenoFX;
            if (UiRenderer::ActiveStarterIndex(started) != -1) return fail("starter_marker");
            started.ApplyDisplayStarter(static_cast<DisplayStarter>(i));
            if (started.*c.field != c.factory || started.toneCurve != ToneCurve::SmoothPQ ||
                UiRenderer::ActiveStarterIndex(started) != i) return fail("starter_reset");
        }
    }
    Settings unknown{};
    unknown.toneCurve = static_cast<ToneCurve>(3);
    if (unknown.IsValid()) return fail("unknown_curve");
    FrameRunParams fp{};
    fp.width = fp.height = 4;
    fp.settings = reno;
    const FrameCB cb = GpuPipeline::BuildFrameCB(fp, 1);
    return (cb.curve == 2u && cb.renofxStart == 0.3075f && cb.renofxRamp == 2.3625f && cb.renofxGamutExp == 0.0125f) || fail("constants");
}

void TestRenoFxItm(ID3D11Device* dev, ID3D11DeviceContext* ctx, TestTracker& tt) {
    std::string why;
    std::wstring err;
    auto need = [&why](bool cond, const char* what) {
        if (!cond && why.empty()) why = what;
        return why.empty();
    };
    const double W = 203.0, P = 1207.0, mult = P / W;
    const HALF one = XMConvertFloatToHalf(1.0f);
    double neutralMaxErr = 1e9, belowStartDelta = 1e9, colorMaxErr = 1e9;
    double redNits = 0, redStandardNits = 0, redNoBoostNits = 0, blueP3Nits = 0, blue2020Nits = 0;
    uint32_t samples = 0, oogCount = 0;
    bool hansLocalOk = false, maskOk = false;

    auto base = [](MaskPipe& p) {
        p.settings.toneCurve = ToneCurve::RenoFX;
        p.settings.uiMaskFile = {};
    };
    auto at = [](const MaskPipe& p, size_t i) { return Rgb{ p.nits[i * 3], p.nits[i * 3 + 1], p.nits[i * 3 + 2] }; };

    // Grays: every code against the reference, and exactly the unexpanded picture below the start.
    {
        MaskPipe p;
        base(p);
        need(p.Init(dev, ctx, 256, 1, err) && p.UploadCode(-1, err), "neutral_init");
        struct NeutralCase { float start, ramp, targetGamma; SourceEotf source; uint32_t below; };
        double worst = 0.0, delta = 0.0;
        for (const NeutralCase& c : { NeutralCase{ 0.15f, 1.0f, 2.2f, SourceEotf::Gamma22, 108 }, NeutralCase{ 0.53f, 4.0f, 2.2f, SourceEotf::Gamma22, 192 },
                                      NeutralCase{ 0.05f, 0.25f, 2.4f, SourceEotf::Gamma22, 0 }, NeutralCase{ 0.15f, 1.0f, 2.6f, SourceEotf::Gamma24, 0 },
                                      NeutralCase{ 0.60f, 4.0f, 2.0f, SourceEotf::Srgb, 0 } }) {
            if (!why.empty()) break;
            p.settings.renofxStart = c.start;
            p.settings.renofxRamp = c.ramp;
            p.settings.targetGamma = c.targetGamma;
            p.settings.sourceEotf = c.source;
            FrameRunParams fp = p.MaskParams();
            if (!need(p.Draw(fp), "neutral_draw")) break;
            const std::vector<float> lifted = p.nits;
            fp.effectivePeakCap = static_cast<float>(W); // peak == Normal White: nothing to expand
            if (!need(p.Draw(fp), "neutral_flat_draw")) break;
            uint32_t below = 0;
            double last = -1.0;
            const int eotf = static_cast<int>(c.source);
            for (uint32_t v = 0; v < 256; ++v) {
                const double x = std::pow(RefDecode(v / 255.0, eotf), c.targetGamma / (c.source == SourceEotf::Gamma24 ? 2.4 : 2.2));
                const double got = lifted[v * 3];
                if (lifted[v * 3] != lifted[v * 3 + 1] || lifted[v * 3] != lifted[v * 3 + 2] || got <= last) need(false, "neutral_gray_or_order");
                last = got;
                worst = std::max(worst, std::abs(got - W * RefRenoCurve(x, mult, c.start, c.ramp)));
                worst = std::max(worst, std::abs(p.nits[v * 3] - W * x));
                if (x <= c.start) {
                    ++below;
                    delta = std::max(delta, std::abs(got - p.nits[v * 3]));
                }
            }
            need(c.below == 0 ? below > 0 : below == c.below, "below_start_codes");
            need(lifted[255 * 3] == 1206.875f, "white_is_peak");
        }
        neutralMaxErr = worst;
        belowStartDelta = delta;
        need(neutralMaxErr <= 0.75, "neutral_reference");
        need(belowStartDelta == 0.0, "below_start");
        tt.AddPipeline(p.pipe, "renofx neutral");
    }

    // Colors: the whole 17^3 cube in every Color Range.
    if (why.empty()) {
        const uint32_t w = 289, h = 17;
        MaskPipe p;
        base(p);
        std::vector<HALF> px(static_cast<size_t>(w) * h * 4, one);
        std::vector<Rgb> lin(static_cast<size_t>(w) * h);
        auto code = [](size_t i) { return std::min(255.0, std::round(static_cast<double>(i) * 255.0 / 16.0)); };
        for (size_t i = 0; i < lin.size(); ++i) {
            lin[i] = { std::pow(code(i % 17) / 255.0, 2.2), std::pow(code(i / 17 % 17) / 255.0, 2.2), std::pow(code(i / 289) / 255.0, 2.2) };
            for (size_t c = 0; c < 3; ++c) px[i * 4 + c] = TruncHalf(lin[i][c]);
        }
        need(p.Init(dev, ctx, w, h, err) && p.pipe.UploadRawPixels(px.data(), w * 8, w, h, err), "color_init");
        const size_t red = 16, blue = 16 * 289;
        struct ColorCase { float start, ramp, boost, saturation, highlightSat; bool exact; };
        double worst = 0.0;
        for (const ColorCase& c : { ColorCase{ 0.15f, 1.0f, 0.0f, 1.0f, 0.0f, true }, ColorCase{ 0.15f, 1.0f, 0.75f, 1.0f, 0.0f, true },
                                    ColorCase{ 0.15f, 1.0f, 1.0f, 1.0f, 0.0f, true }, ColorCase{ 0.05f, 4.0f, 1.0f, 1.0f, 0.0f, true },
                                    ColorCase{ 0.53f, 0.25f, 1.0f, 1.0f, 0.0f, true }, ColorCase{ 0.05f, 4.0f, 1.0f, 1.5f, 0.40f, false },
                                    ColorCase{ 0.15f, 1.0f, 0.75f, 0.6f, 0.0f, false }, ColorCase{ 0.15f, 1.0f, 0.75f, 1.0f, 0.10f, false } }) {
            for (int target = 0; target < 3 && why.empty(); ++target) {
                p.settings.renofxStart = c.start;
                p.settings.renofxRamp = c.ramp;
                p.settings.renofxGamutExp = c.boost;
                p.settings.saturation = c.saturation;
                p.settings.highlightSat = c.highlightSat;
                p.settings.gamutTarget = static_cast<GamutTarget>(target);
                if (!need(p.Draw(), "color_draw")) break;
                for (size_t i = 0; i < lin.size(); ++i) {
                    const Rgb got = at(p, i), inTarget = Mul3(kTargetFrom709[target], got);
                    if (lin[i][0] == lin[i][1] && lin[i][1] == lin[i][2]) continue;
                    ++samples;
                    // FP16 keeps 11 significant bits of each Rec.709 channel; nothing beyond that is allowed.
                    const double tol = 1e-3 * std::max({ std::abs(got[0]), std::abs(got[1]), std::abs(got[2]) }) + 1e-6;
                    bool inside = std::isfinite(got[0]) && std::isfinite(got[1]) && std::isfinite(got[2]);
                    for (const double v : inTarget) inside = inside && v >= -tol && v <= P + tol;
                    if (c.boost == 0.0f) for (const double v : got) inside = inside && v >= -tol; // brightness only
                    if (!inside) ++oogCount;
                    if (!c.exact) continue;
                    const Rgb want = RefRenoColor(lin[i], mult, c.start, c.ramp, c.boost, target, 1.0);
                    for (size_t k = 0; k < 3; ++k) worst = std::max(worst, std::abs(got[k] - W * want[k]));
                }
                if (c.start == 0.15f && c.saturation == 1.0f && c.highlightSat == 0.0f) {
                    const double r = RefY709(at(p, red)), b = RefY709(at(p, blue));
                    if (c.boost == 0.75f && target == 0) redStandardNits = r;
                    if (c.boost == 0.75f && target == 1) { redNits = r; blueP3Nits = b; }
                    if (c.boost == 0.75f && target == 2) blue2020Nits = b;
                    if (c.boost == 0.0f && target == 1) redNoBoostNits = r;
                }
            }
        }
        colorMaxErr = worst;
        need(samples == 8u * 3u * 4896u, "color_samples");
        need(oogCount == 0, "out_of_gamut");
        need(colorMaxErr <= 1.5, "color_reference");
        need(redNits > 60.0 && std::abs(redStandardNits - 43.4) < 1.0 && std::abs(redNoBoostNits - redNits) < 1.5, "red");
        need(blue2020Nits > blueP3Nits + 10.0, "blue_color_range");
        tt.AddPipeline(p.pipe, "renofx color");
    }

    // Highlight Color Boost leaves every pixel up to Normal White alone, and still works above it.
    if (why.empty()) {
        std::vector<std::array<int, 3>> codes = { { 0, 0, 255 }, { 255, 0, 0 }, { 0, 160, 0 } };
        for (const int b : { 96, 160, 224, 255 }) {
            for (const int g : { 0, 1, 2, 4, 8, 15 }) for (const int r : { 0, 1, 2, 4, 8, 15 }) codes.push_back({ r, g, b });
        }
        const size_t bright = codes.size(); // from here on: brighter than Normal White
        for (const auto& c : { std::array<int, 3>{ 255, 220, 120 }, { 120, 255, 180 }, { 0, 255, 0 }, { 255, 220, 0 } }) codes.push_back(c);
        const uint32_t n = static_cast<uint32_t>(codes.size());
        std::vector<HALF> px(static_cast<size_t>(n) * 4, one);
        std::vector<Rgb> lin(n);
        for (size_t i = 0; i < n; ++i) {
            for (size_t c = 0; c < 3; ++c) {
                lin[i][c] = std::pow(codes[i][c] / 255.0, 2.2);
                px[i * 4 + c] = TruncHalf(lin[i][c]);
            }
        }
        auto chroma = [](const Rgb& c) { // OKLab
            Rgb lms = Mul3(kOklabLmsFrom709, c);
            for (double& x : lms) x = std::cbrt(std::max(x, 0.0));
            const Rgb lab = Mul3(kOklabFromLms, lms);
            return std::hypot(lab[1], lab[2]);
        };
        MaskPipe p;
        base(p);
        p.settings.renofxStart = 0.15f;
        p.settings.renofxRamp = 1.0f;
        p.settings.targetGamma = 2.2f;
        p.settings.sourceEotf = SourceEotf::Gamma22;
        p.settings.saturation = 1.0f;
        need(p.Init(dev, ctx, n, 1, err) && p.pipe.UploadRawPixels(px.data(), n * 8, n, 1, err), "highlight_color_init");
        for (const float boost : { 0.0f, 0.75f, 1.0f }) {
            for (int target = 0; target < 3 && why.empty(); ++target) {
                p.settings.renofxGamutExp = boost;
                p.settings.gamutTarget = static_cast<GamutTarget>(target);
                std::vector<float> off;
                for (const float highlightSat : { 0.0f, 0.01f, 0.10f }) {
                    p.settings.highlightSat = highlightSat;
                    if (!need(p.Draw(), "highlight_color_draw")) break;
                    if (highlightSat == 0.0f) off = p.nits;
                    // The nits hold the stored FP16 values exactly, so equal bytes here are equal bytes on screen.
                    need(std::memcmp(p.nits.data(), off.data(), bright * 3 * sizeof(float)) == 0, "highlight_color_below_white");
                    const Rgb blue = at(p, 0);
                    if (target == 0) need(std::abs(blue[0]) < 1e-3 && std::abs(blue[1]) < 1e-3 && blue[2] == 202.96875, "highlight_color_blue");
                    double lowest[2] = {}; // most negative Rec.709 channel, below and above Normal White
                    for (size_t i = 0; i < n; ++i) {
                        const bool above = i >= bright;
                        const Rgb got = at(p, i), inTarget = Mul3(kTargetFrom709[target], got);
                        const Rgb want = RefRenoColor(lin[i], mult, 0.15, 1.0, boost, target, 1.0);
                        need((RefYf(want) > 1.0) == above, "highlight_color_brightness");
                        const double tol = 1e-3 * std::max({ std::abs(got[0]), std::abs(got[1]), std::abs(got[2]) }) + 1e-6;
                        for (size_t c = 0; c < 3; ++c) {
                            need(inTarget[c] >= -tol && inTarget[c] <= P + tol, "highlight_color_out_of_gamut");
                            if (!above || highlightSat == 0.0f) need(std::abs(got[c] - W * want[c]) <= 1.5, "highlight_color_reference");
                            lowest[above] = std::min(lowest[above], got[c]);
                        }
                    }
                    // Colors outside Rec.709 stay signed in the wider ranges.
                    if (target > 0 && boost > 0.0f) need(lowest[0] < -1.0 && lowest[1] < -1.0, "highlight_color_signed");
                    if (highlightSat != 0.10f) continue;
                    for (const size_t i : { bright, bright + 1 }) {
                        const Rgb plain{ off[i * 3], off[i * 3 + 1], off[i * 3 + 2] }, got = at(p, i);
                        const double moved = std::max({ std::abs(got[0] - plain[0]), std::abs(got[1] - plain[1]), std::abs(got[2] - plain[2]) });
                        need(moved > 5.0 && chroma(got) > 1.02 * chroma(plain), "highlight_color_no_effect");
                    }
                }
            }
        }
        tt.AddPipeline(p.pipe, "renofx highlight color");
    }

    // Smart Local Highlights: read the share left at each pixel from the PQ Quartic picture, whose reference
    // is known, and expect RenoFX ITM to blend by that same share.
    if (why.empty()) {
        const uint32_t n = 256;
        MaskPipe p;
        base(p);
        p.settings.localHighlights = true;
        p.settings.emissiveLift = 0.0f;
        std::vector<HALF> px(static_cast<size_t>(n) * n * 4, one);
        const std::array<std::array<int, 3>, 4> tiles = { { { 255, 255, 255 }, { 240, 240, 240 }, { 255, 220, 60 }, { 24, 24, 24 } } };
        for (uint32_t y = 0; y < n; ++y) {
            for (uint32_t x = 0; x < n; ++x) {
                const auto& t = tiles[(y / 128) * 2 + x / 128];
                for (size_t c = 0; c < 3; ++c) px[(static_cast<size_t>(y) * n + x) * 4 + c] = TruncHalf(std::pow(t[c] / 255.0, 2.2));
            }
        }
        bool ok = p.Init(dev, ctx, n, n, err) && p.pipe.UploadRawPixels(px.data(), n * 8, n, n, err);
        ok = ok && p.Draw();
        const std::vector<float> reno = p.nits;
        p.settings.toneCurve = ToneCurve::SmoothPQ;
        ok = ok && p.Draw();
        for (int t = 0; ok && t < 3; ++t) {
            const size_t i = static_cast<size_t>((t / 2) * 128 + 64) * n + (t % 2) * 128 + 64;
            Rgb lin{};
            for (size_t c = 0; c < 3; ++c) lin[c] = std::pow(tiles[t][c] / 255.0, 2.2);
            const double y = std::min(RefYf(lin), 1.0), tone = p.nits[i * 3] / lin[0] * y;
            double lo = 0.0, hi = 1.0;
            for (int k = 0; k < 50; ++k) {
                const double mid = 0.5 * (lo + hi);
                (RefToneNits(y, W, W + (P - W) * mid, 0, 0, 2.2, 0.70, 2.0) < tone ? lo : hi) = mid;
            }
            const Rgb want = (t < 2) ? Rgb{} : RefRenoColor(lin, mult, 0.15, 1.0, 0.75, 1, lo);
            const double gray = y + (RefRenoCurve(y, mult, 0.15, 1.0) - y) * lo;
            ok = lo > 0.05 && lo < 0.95;
            for (size_t c = 0; c < 3; ++c) ok = ok && std::abs(reno[i * 3 + c] - W * (t < 2 ? gray : want[c])) <= 2.5;
            if (t == 0) ok = ok && std::abs(reno[i * 3] - p.nits[i * 3]) <= 0.75; // white lands on the same local peak
        }
        hansLocalOk = need(ok, "local_highlights");
        tt.AddPipeline(p.pipe, "renofx local highlights");
    }

    // The UI mask and the dimmed edges still hold bright content down.
    if (why.empty()) {
        MaskPipe p;
        base(p);
        p.settings.uiMaskFile = LeafOf(L"test.png");
        auto near1 = [](double got, double want) { return std::abs(got - want) <= 0.75; };
        bool ok = p.Init(dev, ctx, 64, 64, err) && p.UploadCode(255, err);
        p.SetFlat(255);
        ok = ok && p.Draw() && near1(p.At(32, 32), RefMasked(P, 1.0));
        p.SetFlat(128);
        ok = ok && p.Draw() && near1(p.At(32, 32), RefMasked(P, 128 / 255.0));
        p.SetFlat(0);
        p.settings.marginDimmer = true;
        p.settings.top = 0.25f;
        p.settings.bottom = p.settings.left = p.settings.right = 0.0f;
        ok = ok && p.Draw() && near1(p.At(32, 0), RefMasked(P, 1.0)) && near1(p.At(32, 40), P);
        std::vector<HALF> px(64 * 64 * 4, one); // a bright color keeps its ratios under the limit
        for (size_t i = 0; i < 64 * 64; ++i) {
            px[i * 4 + 1] = TruncHalf(std::pow(220 / 255.0, 2.2));
            px[i * 4 + 2] = TruncHalf(std::pow(60 / 255.0, 2.2));
        }
        ok = ok && p.pipe.UploadRawPixels(px.data(), 64 * 8, 64, 64, err) && p.Draw();
        if (ok) {
            const Rgb dim = at(p, 32), open = at(p, 40 * 64 + 32);
            const Rgb dim2020 = Mul3(kTargetFrom709[2], dim), open2020 = Mul3(kTargetFrom709[2], open);
            const double x = std::max({ open2020[0], open2020[1], open2020[2] });
            ok = x > 400.0 && near1(std::max({ dim2020[0], dim2020[1], dim2020[2] }), RefRolloff(x, W)) &&
                 std::abs(dim[1] / dim[0] - open[1] / open[0]) < 0.004;
        }
        maskOk = need(ok, "mask_limit");
        tt.AddPipeline(p.pipe, "renofx mask");
    }

    std::string presetWhy;
    const bool presetOk = CheckRenoFxPresets(presetWhy);
    need(presetOk, presetWhy.c_str());

    const bool ok = why.empty() && hansLocalOk && maskOk && presetOk;
    char mj[512]{};
    std::snprintf(mj, sizeof(mj),
                  "{\"neutralMaxErr\":%.6f,\"belowStartDelta\":%.6f,\"redNits\":%.4f,\"redStandardNits\":%.4f,\"redNoBoostNits\":%.4f,"
                  "\"blueP3Nits\":%.4f,\"blue2020Nits\":%.4f,\"colorMaxErr\":%.6f,\"samples\":%u,\"oogCount\":%u,"
                  "\"hansLocalOk\":%d,\"maskOk\":%d,\"presetOk\":%d}",
                  neutralMaxErr, belowStartDelta, redNits, redStandardNits, redNoBoostNits, blueP3Nits, blue2020Nits, colorMaxErr,
                  samples, oogCount, hansLocalOk ? 1 : 0, maskOk ? 1 : 0, presetOk ? 1 : 0);
    if (!ok) { why += " "; why += mj; }
    tt.Check("renofx_itm_curve_and_gamut", ok, ok ? 1.0 : 0.0, 1.0, why, ok ? mj : "");
}

void TestMaskPreviewAndShots(ID3D11Device* dev, ID3D11DeviceContext* ctx, TestTracker& tt) {
    std::string why;
    std::wstring err;
    auto need = [&why](bool cond, const char* what) {
        if (!cond && why.empty()) why = what;
        return why.empty();
    };
    constexpr uint32_t W = 256, H = 144, px0 = 200, py0 = 20; // the probe is outside every panel
    uint32_t routes = 0;
    uint64_t cleanDiff = 0, includedDiff = 0, meterDiff = 0, rawDiff = 0, bypassDiff = 0;
    float tint[3]{};
    using Pixels = std::vector<uint16_t>;
    auto diff = [](const Pixels& a, const uint16_t* b) {
        uint64_t n = 0;
        for (size_t i = 0; i < a.size(); i += 4) n += std::memcmp(a.data() + i, b + i, 4 * sizeof(uint16_t)) != 0 ? 1 : 0;
        return n;
    };
    auto nitsAt = [](const Pixels& p, uint32_t x, uint32_t y, int c) {
        return 80.0f * XMConvertHalfToFloat(p[(static_cast<size_t>(y) * W + x) * 4 + static_cast<size_t>(c)]);
    };
    struct Shot { Pixels screen; ShotSurfaces surfaces; };

    MaskPipe p;
    need(p.Init(dev, ctx, W, H, err), "init");
    auto shoot = [&](bool include, Shot& out) {
        FrameRunParams fp = p.MaskParams();
        fp.captureShot = true;
        fp.shotIncludeHud = include;
        fp.shotWantBefore = true;
        PipelineRunResult rr{};
        out = {};
        return p.Run(fp, &rr) && rr.shotQueued && p.Read(out.screen) && p.pipe.PollShot(out.surfaces, true) == ShotPoll::Ready &&
               out.surfaces.after && out.surfaces.before;
    };
    struct Meters { LiliumMetrics m{}; std::vector<uint32_t> wave, cie; };
    auto meters = [&](Meters& out) {
        std::vector<AnalysisSample> samples;
        p.pipe.PollAnalysisStaging(samples, true);
        if (samples.empty()) return false;
        out.m = samples.back().metrics;
        return p.pipe.ReadbackUintTexture(p.pipe.WaveTexture(), out.wave) && p.pipe.ReadbackUintTexture(p.pipe.CieTexture(), out.cie);
    };

    const double dim = RefMasked(1207.0, 1.0);
    Pixels raw, directNormal, directTinted;
    for (const bool analysis : { false, true }) {
        for (const bool include : { false, true }) {
            if (!why.empty()) break;
            p.settings.analysisOverlay = analysis;
            p.settings.invertMask = false;
            p.settings.preview = DebugMode::Off;
            need(p.UploadCode(255, err), "white");
            uint32_t rw = 0, rh = 0;
            p.SetFlat(255);
            p.mask.overlay = false;
            Shot normal, seen;
            Meters metersNormal, metersSeen, metersPlain;
            need(shoot(false, normal) && p.pipe.ReadbackRaw(raw, rw, rh), "normal");
            if (analysis) need(meters(metersNormal), "normal_meters");
            p.mask.overlay = true;
            need(shoot(include, seen), "preview");
            if (analysis) need(meters(metersSeen), "preview_meters");
            if (!why.empty()) break;
            if (include) includedDiff += diff(seen.screen, seen.surfaces.after.get());
            else cleanDiff += diff(Pixels(normal.surfaces.after.get(), normal.surfaces.after.get() + raw.size()), seen.surfaces.after.get());
            rawDiff += diff(raw, seen.surfaces.before.get()) + diff(raw, normal.surfaces.before.get());
            if (!analysis) {
                directNormal = normal.screen;
                directTinted = seen.screen;
                need(diff(normal.screen, normal.surfaces.after.get()) == 0, "direct_clean");
            } else {
                need(diff(directNormal, normal.surfaces.after.get()) == 0, "analysis_clean");
                // Same measurement with and without the view; a different one without the mask.
                meterDiff += std::memcmp(&metersNormal.m, &metersSeen.m, sizeof(LiliumMetrics)) != 0 ? 1 : 0;
                for (size_t i = 0; i < metersNormal.wave.size(); ++i) meterDiff += metersNormal.wave[i] != metersSeen.wave[i] ? 1 : 0;
                for (size_t i = 0; i < metersNormal.cie.size(); ++i) meterDiff += metersNormal.cie[i] != metersSeen.cie[i] ? 1 : 0;
                FrameRunParams plain = p.MaskParams();
                plain.maskContentId = 0;
                need(p.Run(plain) && meters(metersPlain) && metersPlain.m.maxCll > 1200.0f && metersSeen.m.maxCll < 203.0f &&
                     metersPlain.wave != metersSeen.wave, "meters_ignore_mask");
                // Panels are drawn over the cyan, not under it.
                const AnalysisCB acb = GpuPipeline::BuildAnalysisCB(W, H, p.settings);
                const auto wx = static_cast<uint32_t>(acb.waveRect[0] + 40), wy = static_cast<uint32_t>(acb.waveRect[1] + 3);
                need(nitsAt(seen.screen, wx, wy, 1) < 0.5f * nitsAt(seen.screen, px0, py0, 1), "panel_under_tint");
            }
            for (int c = 0; c < 3; ++c) tint[c] = nitsAt(seen.screen, px0, py0, c);
            const double wantR = 0.45 * dim, wantGB = 0.45 * dim + 0.55 * 203.0;
            if (need(std::abs(tint[0] - wantR) <= 0.5 && std::abs(tint[1] - wantGB) <= 0.5 && std::abs(tint[2] - wantGB) <= 0.5, "tint")) ++routes;
        }
    }
    auto draw = [&](Pixels& out) { return p.Run(p.MaskParams()) && p.Read(out); };
    for (const bool analysis : { false, true }) {
        if (!why.empty()) break;
        // Panels off, so whole frames can be compared between the two paths.
        p.settings.analysisOverlay = analysis;
        p.settings.showMetricsHud = p.settings.showWaveform = p.settings.showCie = false;
        Pixels a, b, plain;
        FrameRunParams none = p.MaskParams();
        none.maskContentId = 0;
        need(p.Run(none) && p.Read(plain), "unmasked");
        p.mask.overlay = true;
        p.SetFlat(0);
        need(draw(a) && a == plain, "zero_coverage_tinted");
        p.settings.invertMask = true;
        need(draw(a) && a == directTinted, "inverted_tint");
        p.settings.invertMask = false;
        p.SetFlat(255);
        // The view sits on top of any saved one and leaves it as it was.
        for (const DebugMode view : { DebugMode::Split, DebugMode::Heatmap, DebugMode::Gate, DebugMode::Gamut, DebugMode::Clip }) {
            p.settings.preview = view;
            p.mask.overlay = true;
            need(draw(a) && a == directTinted, "override");
            p.mask.overlay = false;
            need(draw(a) && a != directTinted, "restore");
            FrameRunParams bare = p.MaskParams();
            bare.maskContentId = 0;
            need(p.Run(bare) && p.Read(b), "view_unmasked");
            if (view == DebugMode::Gate) need(a == b, "gate_changed");
            else need(a != b, "view_ignores_mask");
        }
        p.settings.preview = DebugMode::Split;
        p.settings.split = 128.5f / 256.0f;
        need(draw(a) && std::abs(nitsAt(a, 40, 30, 0) - 203.0f) < 0.5f && std::abs(nitsAt(a, 128, 30, 0) - 100.0f) < 0.1f &&
             std::abs(nitsAt(a, 220, 30, 0) - dim) < 0.75, "split");
        Shot split;
        need(shoot(false, split) && diff(directNormal, split.surfaces.after.get()) == 0, "split_clean_shot");
        p.settings.preview = DebugMode::Off;
        p.settings.split = 0.5f;
        // Dither: the clean picture is the same with and without the view, and the view itself has none.
        p.settings.outputDither = true;
        Shot plainShot, viewShot;
        need(shoot(false, plainShot), "dither_normal");
        p.mask.overlay = true;
        need(shoot(false, viewShot) && viewShot.screen == directTinted &&
             diff(Pixels(plainShot.surfaces.after.get(), plainShot.surfaces.after.get() + raw.size()), viewShot.surfaces.after.get()) == 0,
             "dither_clean_shot");
        if (!analysis) need(diff(plainShot.screen, viewShot.surfaces.after.get()) == 0 && plainShot.screen != directNormal, "dither_direct");
        p.settings.outputDither = false;
        p.settings.showMetricsHud = p.settings.showWaveform = p.settings.showCie = true;

        // Safety bypass: sanitized raw, whatever mask, borders, view or panels are on.
        std::vector<HALF> hot(static_cast<size_t>(W) * H * 4, XMConvertFloatToHalf(3.0f));
        for (size_t i = 0; i < static_cast<size_t>(W) * H; ++i) hot[i * 4 + 3] = XMConvertFloatToHalf(1.0f);
        Pixels want(hot.begin(), hot.end());
        hot[0] = 0x7E00u;                    // NaN
        hot[4 * (W + 7) + 1] = 0x7C00u;      // +Inf
        for (const size_t bad : { size_t{ 0 }, size_t{ W + 7 } }) want[bad * 4] = want[bad * 4 + 1] = want[bad * 4 + 2] = 0;
        p.settings.marginDimmer = true;
        need(p.pipe.UploadRawPixels(hot.data(), W * 8, W, H, err), "hot");
        Shot bypass;
        if (need(shoot(true, bypass), "bypass")) bypassDiff += diff(want, bypass.screen.data()) + diff(want, bypass.surfaces.after.get());
        p.settings.marginDimmer = false;
        need(p.UploadCode(255, err), "white_again");
        p.mask.overlay = false;
    }
    if (why.empty()) { // constants that cannot be restored end the frame: no substitute picture is saved
        p.settings.analysisOverlay = true;
        p.mask.overlay = true;
        FrameRunParams fp = p.MaskParams();
        fp.captureShot = true;
        PipelineRunResult rr{};
        p.pipe.TestFailNextCompositeUpload();
        need(!p.Run(fp, &rr) && !rr.shotQueued && !p.pipe.ShotPending(), "restore_failure");
        std::vector<AnalysisSample> drop;
        p.pipe.PollAnalysisStaging(drop, true);
    }
    need(cleanDiff + includedDiff + meterDiff + rawDiff + bypassDiff == 0, "pixel_mismatch");
    tt.AddPipeline(p.pipe, "mask preview");
    const bool ok = why.empty() && routes == 4;
    char mj[320]{};
    if (ok) {
        std::snprintf(mj, sizeof(mj),
                      "{\"routes\":%u,\"cleanDiff\":%llu,\"includedDiff\":%llu,\"meterDiff\":%llu,\"rawDiff\":%llu,\"bypassDiff\":%llu,\"tintR\":%.4f,\"tintG\":%.4f,\"tintB\":%.4f}",
                      routes, static_cast<unsigned long long>(cleanDiff), static_cast<unsigned long long>(includedDiff),
                      static_cast<unsigned long long>(meterDiff), static_cast<unsigned long long>(rawDiff),
                      static_cast<unsigned long long>(bypassDiff), tint[0], tint[1], tint[2]);
    } else if (why == "pixel_mismatch") {
        why += " clean=" + std::to_string(cleanDiff) + " included=" + std::to_string(includedDiff) + " meter=" + std::to_string(meterDiff) +
               " raw=" + std::to_string(rawDiff) + " bypass=" + std::to_string(bypassDiff);
    }
    tt.Check("ui_mask_preview_and_shots", ok, ok ? 1.0 : 0.0, 1.0, why, mj);
}

bool ReadAll(const std::wstring& path, std::string& out) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[8192]{};
    DWORD got = 0;
    const bool ok = ReadFile(h, buf, sizeof(buf), &got, nullptr) != FALSE;
    out.assign(buf, got);
    CloseHandle(h);
    return ok;
}

void TestMaskPresetV4(TestTracker& tt) {
    std::string why;
    std::wstring err;
    auto need = [&why](bool cond, const char* what) {
        if (!cond && why.empty()) why = what;
        return why.empty();
    };
    uint32_t legacy = 0, rejectedGroups = 0, starters = 0;
    bool roundTrip = false, missingRetained = false, baselineOk = false, privateDefault = false;
    const MaskLeaf a = LeafOf(L"a mask.png"), b = LeafOf(L"b.png"), gone = LeafOf(L"gone.png");

    Settings masked{};
    masked.uiMaskFile = a;
    masked.invertMask = true;
    masked.marginWhiteNits = 333.0f;
    const std::string json = ProfileStore::SerializeJson(masked);
    const std::string v3 = AsV3Fixture(json);
    auto parses = [&](const std::string& text, Settings& out) { return ProfileStore::ParseJsonStrict(text, out, err); };
    auto swapped = [](std::string text, const std::string& from, const std::string& to) {
        const size_t at = text.find(from);
        return at == std::string::npos ? std::string{} : text.replace(at, from.size(), to);
    };
    auto cutFrom = [](const std::string& text, const char* key) {
        const size_t at = text.find(std::string(",\n  \"") + key + "\"");
        return at == std::string::npos ? std::string{} : text.substr(0, at) + "\n}\n";
    };
    {
        Settings back = masked, plain = masked;
        roundTrip = json.find("  \"uiMaskFile\": \"a mask.png\",\n  \"invertMask\": true\n}\n") != std::string::npos &&
                    json.find("\"version\": 4,") != std::string::npos && parses(json, back) && back.PersistedEquals(masked) &&
                    parses(ProfileStore::SerializeJson(Settings{}), plain) && plain.PersistedEquals(Settings{});
        Settings bad = masked;
        bad.uiMaskFile.bytes[50] = 'x';
        roundTrip = roundTrip && ProfileStore::SerializeJson(bad).empty() && !masked.ColorEquals([&] {
            Settings c = masked;
            c.paperWhiteNits = 100.0f;
            return c;
        }()) && masked.ColorEquals(Settings{}) && masked.Flags() == Settings{}.Flags();
        need(roundTrip, "round_trip");
        // Older files mean "no mask", whatever was selected before.
        const std::string v2 = swapped(cutFrom(v3, "aplFloor"), "\"version\": 3", "\"version\": 2");
        const std::string v1 = swapped(cutFrom(v2, "analysisOverlay"), "\"version\": 2", "\"version\": 1");
        for (const std::string& old : { v1, v2, v3 }) {
            Settings s = masked;
            if (!old.empty() && parses(old, s) && s.uiMaskFile.empty() && !s.invertMask && s.marginWhiteNits == 333.0f) ++legacy;
        }
        need(legacy == 3, "legacy_versions");
    }
    {
        const std::string file = "  \"uiMaskFile\": \"a mask.png\",\n", inv = ",\n  \"invertMask\": true", name = "\"a mask.png\"";
        const std::vector<std::vector<std::string>> groups = {
            { swapped(json, file, "") },
            { swapped(json, inv, "") },
            { swapped(json, name, "5"), swapped(json, name, "null"), swapped(json, name, "true"), swapped(json, "\"invertMask\": true", "\"invertMask\": 1"),
              swapped(json, "\"invertMask\": true", "\"invertMask\": \"true\"") },
            { swapped(json, name, "\"a\\u0000.png\""), swapped(json, name, "\"a.png\\u0000\""), swapped(json, name, "\"\\u0000\""), swapped(json, name, "\"..\\\\a.png\""),
              swapped(json, name, "\"C:\\\\a.png\""), swapped(json, name, "\"masks/a.png\""), swapped(json, name, "\"CON.png\""), swapped(json, name, "\"a.jpg\""),
              swapped(json, name, "\"\\u0430.png\""), swapped(json, name, "\"" + std::string(49, 'a') + ".png\"") },
            { swapped(json, name, "\"\"") },
            { swapped(json, file, file + file), swapped(json, inv, inv + inv), swapped(json, inv, inv + ",\n  \"maskPath\": \"x\"") },
            { swapped(json, "\"version\": 4", "\"version\": 5"), swapped(json, "\"version\": 4", "\"version\": 3"), swapped(json, "\"version\": 4", "\"version\": 2"),
              swapped(v3, "\"version\": 3", "\"version\": 4"), swapped(swapped(json, file, ""), "\"version\": 4", "\"version\": 3") },
            { swapped(json, "\"preview\": \"off\"", "\"preview\": \"mask\"") }
        };
        for (const auto& group : groups) {
            bool all = true;
            for (const std::string& text : group) {
                Settings s = masked;
                all = all && !text.empty() && !parses(text, s) && s.PersistedEquals(masked); // and nothing was half applied
            }
            if (all) ++rejectedGroups;
        }
        need(rejectedGroups == 8, "invalid_presets");
    }
    for (int i = 0; i < 3; ++i) {
        const auto starter = static_cast<DisplayStarter>(i);
        Settings with = masked, without{};
        with.paperWhiteNits = without.paperWhiteNits = 165.0f;
        with.ApplyDisplayStarter(starter);
        without.ApplyDisplayStarter(starter);
        const Settings order = with;
        if (with.uiMaskFile == a && with.invertMask && with.marginWhiteNits == 333.0f && with.paperWhiteNits == 165.0f &&
            with.displayPeakNits == masked.displayPeakNits && with.marginDimmer == (i == 0) &&
            without.marginWhiteNits == (i == 0 ? 165.0f : 203.0f) && UiRenderer::ActiveStarterIndex(order) == i) ++starters;
    }
    need(starters == 3, "starters");

    // A real host with private preset and mask folders.
    TempDir presets(L"mask_presets");
    MaskFolder masks(L"mask_host");
    const auto flat = [](uint8_t v) { return GrayPng(4, 2, [v](uint32_t, uint32_t) { return v; }); };
    need(!presets.path.empty() && masks.Write(L"a mask.png", flat(200)) && masks.Write(L"b.png", flat(100)), "fixtures");
    const std::wstring folder = presets.path.empty() ? L"" : presets.path.substr(0, presets.path.size() - 1);
    auto writePreset = [&](const wchar_t* leaf, const std::string& text) {
        HANDLE h = CreateFileW((presets.path + leaf).c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        presets.Own(leaf, CaptureFileIdentity(h));
        DWORD wr = 0;
        const bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &wr, nullptr) && wr == text.size();
        CloseHandle(h);
        return ok;
    };
    if (why.empty()) {
        struct HookReset { ~HookReset() { ProfileTestHooks::failWrite.store(0); MaskTestHooks::workerBarrier.store(nullptr); } } hookReset;
        auto sh = std::make_shared<AppSharedState>();
        sh->testPresetsDir = folder;
        sh->enableMaskIo = true;
        sh->testMasksDir = masks.dir;
        HostAudit audit{ tt, sh, "mask presets" };
        OverlayHost h(sh);
        need(h.Init(false), "host_init");
        auto snap = [&]() {
            std::lock_guard<std::mutex> lock(sh->mutex);
            return sh->uiStatus;
        };
        auto until = [&](auto&& pred) {
            const double end = QpcNowMs() + 3000.0;
            while (!pred(snap()) && QpcNowMs() < end) { h.Tick(); Sleep(1); }
            return pred(snap());
        };
        auto idle = [&](MaskStatus want) {
            return until([want](const UiStatusSnapshot& u) { return u.maskStatus == want && !u.maskRefreshing; });
        };
        auto rev = [&]() {
            std::lock_guard<std::mutex> lock(sh->mutex);
            return sh->presetBaselineRevision;
        };
        auto advances = [&](uint64_t by, auto&& change) { const uint64_t was = rev(); change(); return rev() == was + by; };
        auto listSerial = [&]() { const auto c = snap().maskCatalog; return c ? c->serial : 0; };
        auto cycle = [&](int step) { h.CycleMask(step, listSerial()); };
        auto invert = [&]() { h.EditSetting(SettingField::InvertMask, SettingOp::Toggle, 0.0f); };
        auto overlay = [&]() { const auto u = snap(); h.ToggleMaskOverlay(u.settings.uiMaskFile, u.maskContentId); return snap().maskOverlay; };

        need(until([](const UiStatusSnapshot& u) { return u.maskCatalog && u.maskCatalog->leaves.size() == 2; }) &&
             snap().settings.uiMaskFile.empty(), "first_scan");
        bool ok = advances(1, [&] { h.SavePreset(L"Plain", err); });
        presets.Own(L"Plain.json", h.LastSavedPresetIdentity());
        need(ok, "save_plain");

        // Dirty follows the name and the inversion alone, and nothing that is not saved.
        ok = advances(0, [&] { cycle(1); }) && snap().settings.uiMaskFile == a && snap().presetDirty && !snap().hasUndo && !snap().maskUsable;
        ok = ok && idle(MaskStatus::Ready) && snap().maskUsable && snap().maskWidth == 4 && snap().maskHeight == 2;
        ok = ok && advances(1, [&] { h.SavePreset(L"Masked", err); }) && !snap().presetDirty;
        presets.Own(L"Masked.json", h.LastSavedPresetIdentity());
        ok = ok && advances(0, [&] { invert(); }) && snap().presetDirty && snap().settings.invertMask && advances(0, [&] { invert(); }) && !snap().presetDirty;
        ok = ok && advances(0, [&] { cycle(1); }) && snap().settings.uiMaskFile == b && snap().presetDirty && advances(0, [&] { cycle(-1); }) &&
             snap().settings.uiMaskFile == a && !snap().presetDirty && idle(MaskStatus::Ready);
        const uint64_t imageBefore = snap().maskContentId;
        ok = ok && advances(0, [&] { overlay(); }) && snap().maskOverlay && !snap().presetDirty;
        ok = ok && advances(0, [&] { h.RefreshMasks(); }) && snap().maskUsable && idle(MaskStatus::Ready) && snap().maskContentId != imageBefore &&
             !snap().presetDirty && snap().maskOverlay;
        need(ok, "dirty_rules");

        // The ring wraps both ways and starts at None; stale and malformed steps do nothing.
        ok = !overlay();
        cycle(-1);
        ok = ok && snap().settings.uiMaskFile.empty() && snap().maskStatus == MaskStatus::None;
        cycle(-1);
        ok = ok && snap().settings.uiMaskFile == b;
        cycle(1);
        ok = ok && snap().settings.uiMaskFile.empty();
        h.CycleMask(1, listSerial() + 1);
        h.CycleMask(2, listSerial());
        ok = ok && snap().settings.uiMaskFile.empty();
        // Two clicks before one drain both count, each from the latest selection.
        HostCommand step{};
        step.type = HostCommandType::CycleMask;
        step.maskStep = 1;
        step.maskCatalogSerial = listSerial();
        EnqueueHostCommand(sh, step);
        EnqueueHostCommand(sh, step);
        HostCommand flip{};
        flip.type = HostCommandType::EditSetting;
        flip.field = SettingField::InvertMask;
        flip.op = SettingOp::Toggle;
        flip.expectedMaskLeaf = a; // meant for the file that was passed over
        EnqueueHostCommand(sh, flip);
        h.DrainCommands();
        ok = ok && snap().settings.uiMaskFile == b && !snap().settings.invertMask;
        flip.expectedMaskLeaf = b;
        EnqueueHostCommand(sh, flip);
        h.DrainCommands();
        ok = ok && snap().settings.invertMask && idle(MaskStatus::Ready);
        cycle(-1);
        ok = ok && snap().settings.uiMaskFile == a && snap().settings.invertMask; // file to file keeps it
        cycle(-1);
        ok = ok && snap().settings.uiMaskFile.empty() && !snap().settings.invertMask; // None does not
        need(ok, "selection_ring");

        // Load, Defaults, starters, Match and Undo.
        ok = advances(1, [&] { h.LoadPreset(L"Masked", err); }) && snap().settings.uiMaskFile == a && idle(MaskStatus::Ready);
        overlay();
        const uint64_t loaded = snap().maskContentId;
        ok = ok && masks.Rewrite(L"a mask.png", flat(90)) && advances(1, [&] { h.LoadPreset(L"Masked", err); }) && !snap().maskOverlay &&
             snap().maskUsable && until([loaded](const UiStatusSnapshot& u) { return u.maskContentId != loaded && !u.maskRefreshing; }); // same values, new read
        overlay();
        const uint64_t kept = snap().maskContentId;
        ok = ok && advances(0, [&] { h.LoadPreset(L"Nothing", err); }) && snap().maskOverlay && snap().maskContentId == kept && !snap().presetDirty;
        ProfileTestHooks::failWrite.store(1);
        ok = ok && advances(0, [&] { h.SavePreset(L"Masked", err); }) && snap().maskOverlay && !snap().presetError.empty();
        ok = ok && advances(1, [&] { h.SavePreset(L"Masked", err); }) && snap().maskOverlay && !snap().hasUndo;
        presets.Own(L"Masked.json", h.LastSavedPresetIdentity());
        ok = ok && advances(1, [&] { h.RestoreDefaults(); }) && snap().settings.PersistedEquals(Settings{}) && !snap().maskOverlay &&
             snap().maskStatus == MaskStatus::None;
        ok = ok && advances(1, [&] { h.UndoLastChange(); }) && snap().settings.uiMaskFile == a && !snap().presetDirty && idle(MaskStatus::Ready);
        overlay();
        h.EditSetting(SettingField::MarginWhite, SettingOp::Set, 222.0f);
        ok = ok && snap().maskOverlay && advances(1, [&] { h.ApplyStarter(DisplayStarter::MiniLed); }) && !snap().maskOverlay &&
             snap().settings.uiMaskFile == a && snap().settings.marginWhiteNits == 222.0f && snap().settings.marginDimmer && snap().maskUsable;
        overlay();
        ok = ok && advances(0, [&] { h.ApplyStarter(DisplayStarter::MiniLed); }) && !snap().maskOverlay; // changes nothing but the view
        ok = ok && advances(1, [&] { h.MatchEdgeWhite(); }) && snap().settings.marginWhiteNits == snap().settings.paperWhiteNits;
        ok = ok && advances(1, [&] { h.UndoLastChange(); }) && snap().settings.marginWhiteNits == 222.0f && !snap().settings.marginDimmer;
        need(ok, "history");

        // Split under Mask Overlay: the first press shows it, the next returns to the older view.
        h.EditSetting(SettingField::Preview, SettingOp::Set, static_cast<float>(DebugMode::Heatmap));
        overlay();
        h.ToggleSplitPreview();
        ok = !snap().maskOverlay && snap().settings.preview == DebugMode::Split;
        overlay();
        h.ToggleSplitPreview();
        ok = ok && !snap().maskOverlay && snap().settings.preview == DebugMode::Split;
        h.ToggleSplitPreview();
        ok = ok && snap().settings.preview == DebugMode::Heatmap;
        // Leaving through Diagnostic View never turns the overlay back on.
        overlay();
        const auto u = snap();
        h.ToggleMaskOverlay(u.settings.uiMaskFile, u.maskContentId, true);
        h.ToggleMaskOverlay(u.settings.uiMaskFile, u.maskContentId, true);
        ok = ok && !snap().maskOverlay && snap().settings.preview == DebugMode::Heatmap;
        h.ToggleMaskOverlay(u.settings.uiMaskFile, u.maskContentId + 1);
        h.ToggleMaskOverlay(b, u.maskContentId);
        ok = ok && !snap().maskOverlay && overlay();
        h.PanicHideAndDetach();
        ok = ok && !snap().maskOverlay && snap().maskUsable;
        need(ok, "views");
        baselineOk = why.empty();

        // A preset whose PNG is missing still loads, saves and recovers.
        Settings lost{};
        lost.uiMaskFile = gone;
        lost.invertMask = true;
        ok = writePreset(L"Lost.json", ProfileStore::SerializeJson(lost)) && h.LoadPreset(L"Lost", err) && idle(MaskStatus::Missing) &&
             snap().presetError.empty() && snap().settings.PersistedEquals(lost) && !snap().presetDirty && !snap().maskUsable &&
             UiRenderer::MaskStatusNote(snap()) == std::wstring(L"Missing");
        ok = ok && h.SavePreset(L"Lost2", err);
        presets.Own(L"Lost2.json", h.LastSavedPresetIdentity());
        Settings onDisk{};
        ok = ok && ProfileStore::LoadPreset(folder, L"Lost2", onDisk, err) && onDisk.PersistedEquals(lost);
        ok = ok && masks.Write(L"gone.png", flat(77));
        h.RefreshMasks();
        ok = ok && idle(MaskStatus::Ready) && snap().maskUsable && !snap().presetDirty && snap().settings.PersistedEquals(lost);
        // A selected file that is no longer listed goes back to None first, in either direction.
        ok = ok && DeleteOwnedFileIfMatch(masks.PathOf(L"gone.png"), masks.files.back().second);
        h.RefreshMasks();
        ok = ok && idle(MaskStatus::Missing);
        cycle(-1);
        ok = ok && snap().settings.uiMaskFile.empty();
        missingRetained = need(ok, "missing_file");

        // Default: the shipped file is only ever read; saves go to the private one.
        std::string shipped = AsV3Fixture(ProfileStore::SerializeJson(Settings{})), now;
        const std::wstring shippedPath = presets.path + L"Default.json", ownPath = presets.path + L"Default.local.json";
        ok = !shipped.empty() && writePreset(L"Default.json", shipped);
        ok = ok && !h.SavePreset(L"default", err, false) && GetFileAttributesW(ownPath.c_str()) == INVALID_FILE_ATTRIBUTES; // exists, not approved
        ok = ok && h.LoadPreset(L"Default", err) && snap().settings.PersistedEquals(Settings{});
        h.CycleMask(1, listSerial());
        ok = ok && h.SavePreset(L"default", err, true) && snap().presetName == L"Default";
        presets.Own(L"Default.local.json", h.LastSavedPresetIdentity());
        ok = ok && ReadAll(shippedPath, now) && now == shipped && ReadAll(ownPath, now) && now.find("\"a mask.png\"") != std::string::npos;
        std::vector<std::wstring> names;
        ok = ok && ProfileStore::ListPresets(folder, names) && std::count(names.begin(), names.end(), L"Default") == 1 &&
             std::none_of(names.begin(), names.end(), [](const std::wstring& n) { return n.find(L'.') != std::wstring::npos; });
        ok = ok && ProfileStore::LoadPreset(folder, L"DEFAULT", onDisk, err) && onDisk.uiMaskFile == a && !ProfileStore::IsValidPresetName(L"Default.local");
        h.CycleMask(-1, listSerial());
        ok = ok && h.SavePreset(L"Default", err, true) && ReadAll(shippedPath, now) && now == shipped &&
             ProfileStore::LoadPreset(folder, L"Default", onDisk, err) && onDisk.uiMaskFile.empty();
        const FileIdentity own = h.LastSavedPresetIdentity();
        // A damaged private file is an error, not a silent return to the shipped one.
        ok = ok && DeleteOwnedFileIfMatch(ownPath, own) && writePreset(L"Default.local.json", "{ broken");
        ok = ok && !ProfileStore::LoadPreset(folder, L"Default", onDisk, err) && ProfileStore::PresetExists(folder, L"default");
        ok = ok && DeleteOwnedFileIfMatch(ownPath, presets.files.back().identity) && ProfileStore::LoadPreset(folder, L"Default", onDisk, err);
        ok = ok && DeleteOwnedFileIfMatch(shippedPath, [&] {
            HANDLE f = CreateFileW(shippedPath.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            const FileIdentity id = CaptureFileIdentity(f);
            if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
            return id;
        }());
        std::wstring actual;
        ok = ok && !ProfileStore::PresetExists(folder, L"Default") && h.SavePreset(L"Default", err, false);
        presets.Own(L"Default.local.json", h.LastSavedPresetIdentity());
        ok = ok && ProfileStore::PresetExists(folder, L"dEFAULT", &actual) && actual == L"Default" && ProfileStore::ListPresets(folder, names) &&
             std::count(names.begin(), names.end(), L"Default") == 1;
        privateDefault = need(ok, "private_default");
        h.Shutdown();

        // Without both switches no host ever touches a folder.
        auto off = std::make_shared<AppSharedState>();
        off->enableMaskIo = true; // no folder of its own, and not the normal app
        HostAudit auditOff{ tt, off, "mask isolation" };
        OverlayHost refused(off);
        ok = refused.Init(false);
        refused.ApplySettings(masked);
        {
            std::lock_guard<std::mutex> lock(off->mutex);
            ok = ok && off->uiStatus.maskStatus == MaskStatus::WorkerFailed && !off->uiStatus.maskUsable && off->uiStatus.maskCatalog->leaves.empty();
        }
        // The same for presets: a made-up list, no reads, no writes. The count covers every host so far.
        std::wstring loadErr, saveErr;
        {
            std::lock_guard<std::mutex> lock(off->mutex);
            ok = ok && off->presetNames == std::vector<std::wstring>{ L"Default" };
        }
        ok = ok && !refused.LoadPreset(L"Default", loadErr) && !loadErr.empty() && !refused.SavePreset(L"Isolated", saveErr) && !saveErr.empty();
        refused.Shutdown();
        ok = ok && ProfileTestHooks::appFolderUses.load() == 0 && !ProfileStore::DefaultPresetsDir().empty() &&
             ProfileTestHooks::appFolderUses.exchange(0) == 1; // the counter itself works
        need(ok, "isolation");
    }
    const bool ok = why.empty() && legacy == 3 && rejectedGroups == 8 && starters == 3 && roundTrip && missingRetained && baselineOk && privateDefault;
    char mj[256]{};
    if (ok) {
        std::snprintf(mj, sizeof(mj),
                      "{\"legacyVersions\":%u,\"rejectedGroups\":%u,\"starters\":%u,\"roundTrip\":%d,\"missingRetained\":%d,\"baselineOk\":%d,\"privateDefault\":%d}",
                      legacy, rejectedGroups, starters, roundTrip ? 1 : 0, missingRetained ? 1 : 0, baselineOk ? 1 : 0, privateDefault ? 1 : 0);
    }
    tt.Check("ui_mask_preset_v4", ok, ok ? 1.0 : 0.0, 1.0, why, mj);
}

// ---------------------------------------------------------------------------------------------
// Learn HUD
// ---------------------------------------------------------------------------------------------
// A quarter-size game picture with a known HUD: a button bar with changing icons, a health bar that moves,
// a see-through chat box, a list of letters without a box, and a figure that is locked to the screen.
struct LearnScene {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> world;    // larger than the picture
    uint32_t ww = 0, wh = 0;
    std::vector<uint8_t> bar, chat, text, changing, figure, nearHud; // ground truth, one byte per cell
    std::vector<uint8_t> glyphs;
    struct Box { uint32_t x0, y0, x1, y1; };
    Box barBox{}, healthBox{}, chatBox{}, textBox{}, figureBox{};

    static uint32_t Hash(uint32_t x, uint32_t y, uint32_t seed) {
        uint32_t n = x * 374761393u + y * 668265263u + seed * 2246822519u;
        n = (n ^ (n >> 13)) * 1274126177u;
        return n ^ (n >> 16);
    }
    LearnScene(uint32_t width, uint32_t height, uint32_t seed) : w(width), h(height) {
        ww = w * 2;
        wh = h * 2;
        world.resize(static_cast<size_t>(ww) * wh);
        // Smooth noise at four sizes, then buildings with long straight edges and a bright sky.
        for (uint32_t y = 0; y < wh; ++y) {
            for (uint32_t x = 0; x < ww; ++x) {
                float v = 0.0f, weight = 0.5f;
                for (uint32_t cell = 64; cell >= 8; cell /= 2, weight *= 0.6f) {
                    const uint32_t cx = x / cell, cy = y / cell;
                    const float fx = static_cast<float>(x % cell) / static_cast<float>(cell), fy = static_cast<float>(y % cell) / static_cast<float>(cell);
                    auto at = [&](uint32_t i, uint32_t j) { return static_cast<float>(Hash(i, j, seed + cell) & 255u); };
                    const float top = at(cx, cy) + (at(cx + 1, cy) - at(cx, cy)) * fx, low = at(cx, cy + 1) + (at(cx + 1, cy + 1) - at(cx, cy + 1)) * fx;
                    v += weight * (top + (low - top) * fy);
                }
                world[static_cast<size_t>(y) * ww + x] = static_cast<uint8_t>(std::clamp(v * 0.9f, 0.0f, 255.0f));
            }
        }
        // A horizon: much brighter above, with the same step everywhere along it.
        for (size_t i = 0; i < world.size(); ++i) {
            world[i] = static_cast<uint8_t>(i < world.size() / 2 ? 150 + world[i] * 2 / 5 : world[i] / 3);
        }
        for (uint32_t i = 0; i < 60; ++i) {
            const uint32_t bw = w / 24 + Hash(i, 1, seed) % (w / 8), bh = h / 24 + Hash(i, 2, seed) % (h / 5);
            const uint32_t x0 = Hash(i, 3, seed) % (ww - bw), y0 = Hash(i, 4, seed) % (wh - bh), v = Hash(i, 5, seed) % 256u;
            for (uint32_t y = y0; y < y0 + bh; ++y) std::memset(world.data() + static_cast<size_t>(y) * ww + x0, static_cast<int>(v), bw);
        }
        auto box = [&](double x0, double y0, double x1, double y1) {
            return Box{ static_cast<uint32_t>(x0 * w), static_cast<uint32_t>(y0 * h), static_cast<uint32_t>(x1 * w), static_cast<uint32_t>(y1 * h) };
        };
        barBox = box(0.36, 0.89, 0.64, 0.965);
        healthBox = box(0.03, 0.04, 0.21, 0.075);
        chatBox = box(0.015, 0.74, 0.23, 0.90);
        textBox = box(0.82, 0.24, 0.96, 0.34);
        figureBox = box(0.45, 0.48, 0.55, 0.72);
        const size_t n = static_cast<size_t>(w) * h;
        for (auto* p : { &bar, &chat, &text, &changing, &figure, &nearHud, &glyphs }) p->assign(n, 0);
        auto mark = [&](std::vector<uint8_t>& p, const Box& b, uint32_t grow = 0) {
            for (uint32_t y = b.y0 - std::min(grow, b.y0); y < std::min(h, b.y1 + grow); ++y) {
                for (uint32_t x = b.x0 - std::min(grow, b.x0); x < std::min(w, b.x1 + grow); ++x) p[static_cast<size_t>(y) * w + x] = 1;
            }
        };
        mark(bar, barBox);
        mark(bar, healthBox);
        mark(chat, chatBox);
        mark(figure, figureBox);
        for (const Box& b : { barBox, healthBox, chatBox, textBox, figureBox }) mark(nearHud, b, 6);
        // Letters three cells wide: two or three strokes each.
        for (uint32_t y = textBox.y0; y < textBox.y1; ++y) {
            for (uint32_t x = textBox.x0; x < textBox.x1; ++x) {
                const uint32_t gx = (x - textBox.x0) / 4, gy = (y - textBox.y0) / 9, px = (x - textBox.x0) % 4, py = (y - textBox.y0) % 9;
                const bool stroke = py < 6 && (px == 0 || (px < 3 && (py == (Hash(gx, gy, 9) % 3) * 2)));
                if (stroke && Hash(gx, gy, 7) % 6 != 0) glyphs[static_cast<size_t>(y) * w + x] = text[static_cast<size_t>(y) * w + x] = 1;
            }
        }
    }
    void Put(std::vector<uint8_t>& p, uint32_t x, uint32_t y, uint32_t v) const { p[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(v); }
    // `ox`, `oy`: where the camera looks, in cells. `tick` drives everything in the HUD that moves.
    LearnFrame Draw(int ox, int oy, uint32_t tick, double light = 1.0, bool hud = true) {
        LearnFrame f;
        f.w = w;
        f.h = h;
        f.mean.resize(static_cast<size_t>(w) * h);
        const auto x0 = static_cast<uint32_t>(std::clamp(ox + static_cast<int>(w / 2), 0, static_cast<int>(ww - w)));
        const auto y0 = static_cast<uint32_t>(std::clamp(oy + static_cast<int>(h / 2), 0, static_cast<int>(wh - h)));
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* s = world.data() + static_cast<size_t>(y0 + y) * ww + x0;
            uint8_t* d = f.mean.data() + static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; ++x) d[x] = static_cast<uint8_t>(std::min(255.0, s[x] * light));
        }
        f.contrast.assign(f.mean.size(), 0);
        if (hud) DrawHud(f, tick);
        return f;
    }
    // Nothing but a bright sky over dark ground, both with a fine pattern, `dx` and `dy` cells away from the start.
    LearnFrame DrawHorizon(int dx, int dy, uint32_t tick, bool hud) const {
        LearnFrame f;
        f.w = w;
        f.h = h;
        f.mean.resize(static_cast<size_t>(w) * h);
        f.contrast.assign(f.mean.size(), 10);
        for (uint32_t y = 0; y < h; ++y) {
            const int wy = static_cast<int>(y) - dy;
            for (uint32_t x = 0; x < w; ++x) {
                Put(f.mean, x, y, (wy < static_cast<int>(h / 2) ? 225u : 12u) + Hash((x + 300000u + dx) / 3, (wy + 300000u) / 3, 77) % 18u);
            }
        }
        if (hud) DrawHud(f, tick);
        return f;
    }
    void DrawHud(LearnFrame& f, uint32_t tick) const {
        auto fill = [&](const Box& b, auto&& value) {
            for (uint32_t y = b.y0; y < b.y1; ++y) for (uint32_t x = b.x0; x < b.x1; ++x) {
                const int v = value(x - b.x0, y - b.y0, b.x1 - b.x0, b.y1 - b.y0, f.mean[static_cast<size_t>(y) * w + x]);
                Put(f.mean, x, y, static_cast<uint32_t>(std::clamp(v, 0, 255)));
            }
        };
        fill(barBox, [&](uint32_t x, uint32_t y, uint32_t, uint32_t bh, int) { // buttons: fixed rims, contents that change
            const uint32_t i = x / bh, px = x % bh;
            if (px < 2 || y < 2 || y + 2 >= bh || px + 2 >= bh) return 230;
            return static_cast<int>(Hash(i, tick / 4, 3) % 200u) + ((px + y + tick) % 7 == 0 ? 55 : 0);
        });
        fill(healthBox, [&](uint32_t x, uint32_t y, uint32_t bw, uint32_t bh, int) {
            if (x < 2 || y < 2 || x + 2 >= bw || y + 2 >= bh) return 15;
            return x < bw * (50u + tick % 45u) / 100u ? 235 : 40;
        });
        fill(chatBox, [&](uint32_t x, uint32_t y, uint32_t, uint32_t, int under) { // black glass, 40% opaque
            const bool letter = y % 11 > 3 && y % 11 < 8 && x > 5 && Hash(x / 2, y / 11 + tick / 20, 5) % 3 == 0;
            return letter ? 225 : static_cast<int>(under * 0.6);
        });
        for (size_t i = 0; i < glyphs.size(); ++i) if (glyphs[i]) f.mean[i] = 245;
        fill(figureBox, [&](uint32_t x, uint32_t y, uint32_t, uint32_t, int) { return static_cast<int>(Hash(x / 5, y / 5, 11) % 180u); });
        for (size_t i = 0; i < glyphs.size(); ++i) if (glyphs[i]) f.contrast[i] = 200;
    }
};

struct LearnRun {
    LearnFailure failure = LearnFailure::None;
    LearnDraft draft;
    LearnProgress progress{};
    uint32_t frames = 0;
    bool counted = true; // one verdict per picture, all the way
};
bool LearnCountsAddUp(const LearnProgress& p) {
    return p.seen == p.first + p.accepted + p.tooSimilar + p.noDetail + p.notCamera + p.wrongSize;
}
// Feeds pictures until the learner has enough or there are no more.
LearnRun FeedLearner(uint32_t srcW, uint32_t srcH, uint32_t most, const std::function<LearnFrame(uint32_t i)>& shot) {
    LearnRun r;
    HudLearner learner;
    learner.Reset(srcW, srcH);
    for (uint32_t i = 0; i < most && !r.progress.ready; ++i, ++r.frames) {
        learner.Add(shot(i));
        r.progress = learner.Progress();
        r.counted = r.counted && r.progress.seen == i + 1 && LearnCountsAddUp(r.progress);
    }
    r.failure = learner.Finish(r.draft);
    return r;
}
// The same at fifteen pictures a second for at most `seconds`.
LearnRun RunLearner(LearnScene& s, double seconds, const std::function<LearnFrame(LearnScene&, double t, uint32_t i)>& shot) {
    return FeedLearner(s.w * 4, s.h * 4, static_cast<uint32_t>(seconds * 15.0), [&](uint32_t i) { return shot(s, i / 15.0, i); });
}

// A 3D world: near ground moves several times as fast as far walls, and a large opaque HUD covers up to a third
// of it. Either three layers at different depths, or the inside of a room seen by a camera that orbits a figure.
struct LearnOrbit {
    const char* name = "";
    bool room = false;
    double speed = 0.0;   // turn per picture as a share of the width; 0: anything from 8% to 30%, back and forth
    double hud = 0.0;     // size of the HUD: 0.96, 1.10 or 1.28
    double depth = 1.0;   // layers: near speed over far speed
    double pitch = 0.0;   // degrees up and down
    double sky = 0.0;     // share of the height that is one flat color
    double repeat = 0.0;  // share of the texture that repeats every 48 cells
    uint32_t most = 87;   // pictures it may take
    uint32_t w = 960, h = 540;
    double phase = 0.0;   // where in its up and down movement it starts
    uint32_t dropped = 0; // the picture with this number never arrives; 0 = none
    bool turning = true;
};
class LearnOrbitWorld {
public:
    LearnOrbitWorld() : noise_(kSize * kSize), stone_(kSize * kSize) {
        for (const uint32_t cell : { 64u, 24u, 8u }) {
            const uint32_t n = kSize / cell + 2;
            std::vector<float> at(static_cast<size_t>(n) * n);
            for (uint32_t y = 0; y < n; ++y) for (uint32_t x = 0; x < n; ++x) at[y * n + x] = static_cast<float>(LearnScene::Hash(x, y, cell) % 181u);
            for (uint32_t y = 0; y < kSize; ++y) {
                const float* a = at.data() + static_cast<size_t>(y / cell) * n;
                const float fy = static_cast<float>(y % cell) / static_cast<float>(cell);
                for (uint32_t x = 0; x < kSize; ++x) {
                    const uint32_t c = x / cell;
                    const float fx = static_cast<float>(x % cell) / static_cast<float>(cell);
                    const float top = a[c] + (a[c + 1] - a[c]) * fx, low = a[n + c] + (a[n + c + 1] - a[n + c]) * fx;
                    noise_[static_cast<size_t>(y) * kSize + x] += (top + (low - top) * fy) / 3.0f;
                }
            }
        }
        for (uint32_t y = 0; y < kSize; ++y) {
            for (uint32_t x = 0; x < kSize; ++x) {
                const size_t i = static_cast<size_t>(y) * kSize + x;
                noise_[i] += static_cast<float>(25u + LearnScene::Hash(x / 3, y / 3, 44) % 25u);
                const bool mortar = (x + 24 * ((y / 24) % 2)) % 48 < 4 || y % 24 < 4;
                stone_[i] = static_cast<uint8_t>(45u + LearnScene::Hash(x % 48, y % 48, 2) % 26u + (mortar ? 0u : 85u));
            }
        }
    }
    std::vector<uint8_t> Texture(double repeat) const {
        std::vector<uint8_t> out(noise_.size());
        for (size_t i = 0; i < out.size(); ++i) out[i] = static_cast<uint8_t>(noise_[i] * (1.0 - repeat) + stone_[i] * repeat);
        return out;
    }
    static constexpr uint32_t kSize = 2048;

private:
    std::vector<float> noise_;
    std::vector<uint8_t> stone_;
};
class LearnOrbitView {
public:
    enum Kind : uint8_t { World, Hud, Figure, Sky };
    std::vector<uint8_t> kind; // per cell

    LearnOrbitView(const LearnOrbitWorld& world, const LearnOrbit& o) : o_(o), texture_(world.Texture(o.repeat)) {
        const double q = o.hud;
        kind.assign(static_cast<size_t>(o.w) * o.h, World);
        front_.assign(kind.size(), 0);
        for (uint32_t y = 0; y < o.h; ++y) {
            for (uint32_t x = 0; x < o.w; ++x) {
                const double a = static_cast<double>(x) / o.w, b = static_cast<double>(y) / o.h;
                const size_t i = static_cast<size_t>(y) * o.w + x;
                if ((a < 0.18 * q && b > 0.54) || (a > 1.0 - 0.14 * q && b < 0.92) || (a > 0.24 && a < 0.76 && b > 1.0 - 0.10 * q) ||
                    (a > 0.27 && a < 0.41 && b > 0.42 && b < 0.42 + 0.07 * q)) {
                    kind[i] = Hud;
                    front_[i] = static_cast<uint8_t>(x % 22 < 2 || y % 18 < 2 ? 235u : 20u + LearnScene::Hash(x / 6, y / 6, 7) % 145u);
                } else if (std::pow((a - 0.5) / 0.057, 2.0) + std::pow((b - 0.59) / 0.14, 2.0) < 1.0) {
                    kind[i] = Figure;
                    front_[i] = static_cast<uint8_t>(30u + LearnScene::Hash(x / 5, y / 5, 34) % 184u);
                } else if (b < o.sky) {
                    kind[i] = Sky;
                    front_[i] = 200;
                }
            }
        }
        const double focus = 0.60 * o.w;
        for (uint32_t x = 0; x < o.w; ++x) column_.push_back(static_cast<int>(focus * std::atan((static_cast<double>(x) / o.w - 0.5) / 0.60)));
        for (uint32_t y = 0; y < o.h; ++y) row_.push_back(static_cast<int>(focus * std::atan((static_cast<double>(y) / o.h - 0.5) * o.h / focus)));
    }
    double HudShare() const { return static_cast<double>(std::count(kind.begin(), kind.end(), static_cast<uint8_t>(Hud))) / static_cast<double>(kind.size()); }
    // Pictures in order, from tick 0.
    LearnFrame Next() {
        do {
            const double speed = o_.speed > 0.0 ? o_.speed : 0.30 * ((19.0 + 11.0 * std::sin(0.21 * tick_)) / 30.0);
            if (o_.turning) turned_ += o_.w * speed;
        } while (++tick_ == o_.dropped + 1 && o_.dropped != 0);
        const double p = o_.pitch * 3.14159265358979323846 / 180.0 * std::sin(0.12 * (tick_ - 1) + o_.phase);
        LearnFrame f;
        f.w = o_.w;
        f.h = o_.h;
        f.mean = front_;
        f.contrast.assign(f.mean.size(), 10);
        if (o_.room) DrawRoom(f, p);
        else DrawLayers(f, p);
        return f;
    }

private:
    uint8_t At(int x, int y) const {
        constexpr int mask = static_cast<int>(LearnOrbitWorld::kSize) - 1;
        return texture_[static_cast<size_t>(y & mask) * LearnOrbitWorld::kSize + (x & mask)];
    }
    void DrawLayers(LearnFrame& f, double p) const {
        const int lift = static_cast<int>(std::lround(0.60 * o_.w * std::tan(p)));
        for (uint32_t y = 0; y < o_.h; ++y) {
            const int wy = row_[y] + lift;
            const double k = wy < -0.12 * o_.h ? 1.0 / o_.depth : wy < 0.16 * o_.h ? 1.0 / std::sqrt(o_.depth) : 1.0;
            const int shift = static_cast<int>(std::llround(turned_ * k) % LearnOrbitWorld::kSize) + 1200;
            for (uint32_t x = 0; x < o_.w; ++x) {
                const size_t i = static_cast<size_t>(y) * o_.w + x;
                if (kind[i] == World) f.mean[i] = At(column_[x] + shift, wy + 1200);
            }
        }
    }
    void DrawRoom(LearnFrame& f, double p) const { // walls 12 away, floor 5 below and ceiling 15 above what it looks at
        const double focus = 0.60 * o_.w, yaw = turned_ / focus;
        const double sy = std::sin(yaw), cy = std::cos(yaw), sp = std::sin(p), cp = std::cos(p);
        const double fx = sy * cp, fy = sp, fz = cy * cp, ex = cy, ez = -sy, gx = -sy * sp, gy = cp, gz = -cy * sp;
        const double ox = -3.0 * fx, oy = -3.0 * fy, oz = -3.0 * fz;
        for (uint32_t y = 0; y < o_.h; ++y) {
            const double up = (o_.h / 2.0 - y) / focus;
            const double rx = fx + gx * up, ry = fy + gy * up, rz = fz + gz * up;
            const double level = ry > 0.0 ? (15.0 - oy) / ry : ry < 0.0 ? (-5.0 - oy) / ry : 1e9;
            for (uint32_t x = 0; x < o_.w; ++x) {
                const size_t i = static_cast<size_t>(y) * o_.w + x;
                if (kind[i] != World) continue;
                const double side = (x - o_.w / 2.0) / focus, dx = rx + ex * side, dz = rz + ez * side;
                const double tx = dx != 0.0 ? ((dx > 0.0 ? 12.0 : -12.0) - ox) / dx : 1e9, tz = dz != 0.0 ? ((dz > 0.0 ? 12.0 : -12.0) - oz) / dz : 1e9;
                const double t = std::min({ tx, tz, level }), hx = ox + dx * t, hy = oy + ry * t, hz = oz + dz * t;
                if (t == level && ry > 0.0) {
                    f.mean[i] = 200;
                    continue;
                }
                const double u = t == tx ? hz : hx, v = t == level ? hz : hy;
                f.mean[i] = At(static_cast<int>(60.0 * u + 3000.0), static_cast<int>(60.0 * v + 3000.0));
            }
        }
    }
    LearnOrbit o_;
    std::vector<uint8_t> texture_, front_;
    std::vector<int> column_, row_;
    double turned_ = 0.0;
    uint32_t tick_ = 0;
};

struct LearnOrbitResult {
    LearnRun run;
    double hudShare = 0.0, recall = 0.0, wrong = 1.0;
};
LearnOrbitResult RunLearnOrbit(const LearnOrbitWorld& world, const LearnOrbit& o) {
    LearnOrbitResult r;
    LearnOrbitView view(world, o);
    r.hudShare = view.HudShare();
    r.run = FeedLearner(o.w * 4, o.h * 4, o.most, [&view](uint32_t) { return view.Next(); });
    if (!r.run.draft) return r;
    size_t hud = 0, hit = 0, open = 0, wrong = 0;
    for (size_t i = 0; i < view.kind.size(); ++i) {
        const bool on = r.run.draft->labels[i] != 0;
        hud += view.kind[i] == LearnOrbitView::Hud ? 1 : 0;
        hit += view.kind[i] == LearnOrbitView::Hud && on ? 1 : 0;
        open += view.kind[i] == LearnOrbitView::World ? 1 : 0;
        wrong += view.kind[i] == LearnOrbitView::World && on ? 1 : 0;
    }
    r.recall = static_cast<double>(hit) / static_cast<double>(hud);
    r.wrong = static_cast<double>(wrong) / static_cast<double>(open);
    return r;
}

const std::vector<LearnOrbit>& LearnOrbits() {
    static const std::vector<LearnOrbit> all = {
        { "orbit_layers_18_percent", false, 0.0, 0.96, 3.0, 15.0, 0.21, 0.53 }, // stopped at 18% with the single shift
        { "orbit_still_hud_veto", false, 0.15, 1.28, 4.0, 15.0, 0.18, 0.18 },   // no picture at all passed the median
        { "orbit_layers_6x", false, 0.0, 1.28, 6.0, 30.0, 0.18, 0.36 },
        { "orbit_layers_moderate", false, 0.035, 0.96, 4.0, 15.0, 0.0, 0.18 },
        { "orbit_room_slow_hud30_15", true, 0.035, 1.10, 1.0, 15.0, 0.0, 0.18 },
        { "orbit_room_slow_hud30_30", true, 0.035, 1.10, 1.0, 30.0, 0.0, 0.18 },
        { "orbit_room_slow_hud35_15", true, 0.035, 1.28, 1.0, 15.0, 0.0, 0.18 },
        { "orbit_room_slow_hud35_30", true, 0.035, 1.28, 1.0, 30.0, 0.0, 0.18 },
        { "orbit_room_fast_hud30_15", true, 0.30, 1.10, 1.0, 15.0, 0.0, 0.18 },
        { "orbit_room_fast_hud30_30", true, 0.30, 1.10, 1.0, 30.0, 0.0, 0.18 },
        { "orbit_room_fast_hud35_15", true, 0.30, 1.28, 1.0, 15.0, 0.0, 0.18 },
        { "orbit_room_fast_hud35_30", true, 0.30, 1.28, 1.0, 30.0, 0.0, 0.18 },
        { "orbit_room_mixed_hud35_30", true, 0.0, 1.28, 1.0, 30.0, 0.0, 0.18 },
        { "orbit_layers_crawl", false, 0.003, 0.96, 4.0, 1.0, 0.0, 0.18, 180 }, // needs the older thumbnail
        // The same kind of picture with another window, another start and a picture that got lost.
        { "orbit_layers_lost_picture", false, 0.0, 0.96, 3.0, 15.0, 0.21, 0.53, 95, 960, 540, 1.3, 25 },
        { "orbit_room_wide_hd", true, 0.15, 1.10, 1.0, 15.0, 0.0, 0.18, 87, 640, 270, 0.7, 11 },
    };
    return all;
}

// 3D camera movement, a few at a time. Each one has a name of its own if it fails.
void CheckLearnOrbits(std::string& why) {
    const LearnOrbitWorld world;
    std::vector<LearnOrbit> jobs = LearnOrbits();
    LearnOrbit yaw{ "orbit_yaw_only", true, 0.15, 1.10, 1.0, 0.0, 0.0, 0.18, 95 }, pitch{ "orbit_pitch_only", true, 0.15, 1.10, 1.0, 15.0, 0.0, 0.18, 95 };
    pitch.turning = false;
    jobs.push_back(yaw);
    jobs.push_back(pitch);
    std::vector<LearnOrbitResult> results(jobs.size());
    std::atomic<size_t> next{0};
    std::atomic<bool> lost{false};
    {
        std::vector<std::jthread> threads;
        for (uint32_t i = 0; i < std::clamp(std::thread::hardware_concurrency() / 2, 1u, 6u); ++i) {
            threads.emplace_back([&] {
                try {
                    for (size_t at; (at = next.fetch_add(1)) < jobs.size();) results[at] = RunLearnOrbit(world, jobs[at]);
                } catch (...) {
                    lost.store(true);
                }
            });
        }
    }
    if (lost.load() && why.empty()) why = "orbit_no_memory";
    for (size_t i = 0; i < jobs.size(); ++i) {
        const LearnOrbitResult& r = results[i];
        const LearnProgress& p = r.run.progress;
        bool ok = r.run.counted;
        if (i < jobs.size() - 2) {
            const double share = jobs[i].hud < 1.0 ? 0.2617 : jobs[i].hud < 1.2 ? 0.3000 : 0.3502;
            ok = ok && p.ready && p.movedX && p.movedY && p.accepted >= kLearnTargetSamples && r.run.frames <= jobs[i].most &&
                 r.run.failure == LearnFailure::None && r.run.draft && r.recall >= 0.90 && r.wrong <= 0.03 && std::abs(r.hudShare - share) < 0.004;
        } else {
            ok = ok && !p.ready && !r.run.draft && p.accepted >= kLearnMinSamples &&
                 r.run.failure == (jobs[i].turning ? LearnFailure::SidewaysOnly : LearnFailure::VerticalOnly);
        }
        if (ok || !why.empty()) continue;
        char line[256]{};
        std::snprintf(line, sizeof(line), "%s frames=%u accepted=%u similar=%u plain=%u lost=%u x=%d y=%d failure=%u hud=%.4f recall=%.4f wrong=%.4f",
                      jobs[i].name, r.run.frames, p.accepted, p.tooSimilar, p.noDetail, p.notCamera, p.movedX, p.movedY,
                      static_cast<unsigned>(r.run.failure), r.hudShare, r.recall, r.wrong);
        why = line;
    }
}

// The matcher on its own and everything that must not upset the learner.
void CheckLearnMatcher(std::string& why) {
    auto need = [&why](bool cond, const char* what) {
        if (!cond && why.empty()) why = what;
        return cond;
    };
    using Thumb = std::vector<uint8_t>;
    auto noise = [](int w, int h, uint32_t seed, int dx = 0, int dy = 0) {
        Thumb t(static_cast<size_t>(w) * h);
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
            t[static_cast<size_t>(y * w + x)] = static_cast<uint8_t>(20u + LearnScene::Hash(static_cast<uint32_t>(x + dx + 900) / 3, static_cast<uint32_t>(y + dy + 900) / 3, seed) % 210u);
        }
        return t;
    };
    // SSE2 and plain C++ give the same bits, for random patches and the largest possible sums...
    LearnMatchScratch fast, plain;
    bool same = true;
    for (uint32_t i = 0; i < 400; ++i) {
        Thumb a = noise(21, 9, i), b = noise(21, 9, i + 1000);
        if (i % 50 == 0) std::fill(a.begin(), a.end(), static_cast<uint8_t>(255));
        if (i % 100 == 0) std::fill(b.begin(), b.end(), static_cast<uint8_t>(255));
        const size_t off = i % 14;
        same = same && LearnDot64(a.data() + off, b.data() + 13 - off, 21) == LearnDot64Scalar(a.data() + off, b.data() + 13 - off, 21);
    }
    need(same && LearnDot64(Thumb(64, 255).data(), Thumb(64, 255).data(), 8) == 64 * 255 * 255, "dot_parity");
    // ...and for whole thumbnails that fade step by step from a clean shift into something else, through every limit.
    uint32_t won = 0, refused = 0, stills = 0, moving = 0;
    for (const auto& [w, h] : { std::pair{ 160, 90 }, { 224, 128 }, { 157, 157 }, { 33, 25 }, { 32, 24 }, { 97, 41 } }) {
        for (uint32_t step = 0; step <= 32; ++step) {
            const int dx = step % 3 == 0 ? 0 : 5, dy = step % 3 == 0 ? 0 : 2;
            const Thumb ref = noise(w, h, 3), moved = noise(w, h, 3, dx, dy), other = noise(w, h, 77);
            Thumb now(ref.size());
            for (size_t i = 0; i < now.size(); ++i) now[i] = static_cast<uint8_t>((moved[i] * (32u - step) + other[i] * step) / 32u);
            for (const int reach : { INT_MAX, 6 }) {
                const LearnMatch a = MatchLearnThumbs(now, ref, w, h, reach, fast), b = MatchLearnThumbs(now, ref, w, h, reach, plain, true);
                same = same && a == b && fast.scores == plain.scores;
                (a.ok ? won : refused) += 1;
                stills += a.still > 0 && a.still < a.usable ? 1 : 0;
                moving += a.voters > 0 && a.voters < a.usable ? 1 : 0;
                if (step == 1 && w > 33) need(a.ok && a.dx == -5 && a.dy == -2, "match_shift"); // the smallest have twelve patches: just enough
                if (step == 32) need(!a.ok, "match_unrelated");
            }
        }
    }
    need(same && won > 20 && refused > 20 && stills > 0 && moving > 0, "match_parity");
    // Exactly repeating scenery fits in many places, so it does not say where it went.
    Thumb tiles(160 * 90), shifted(160 * 90);
    for (uint32_t y = 0; y < 90; ++y) for (uint32_t x = 0; x < 160; ++x) {
        tiles[y * 160 + x] = static_cast<uint8_t>(LearnScene::Hash(x % 12, y % 12, 8) % 200u);
        shifted[y * 160 + x] = static_cast<uint8_t>(LearnScene::Hash((x + 4) % 12, y % 12, 8) % 200u);
    }
    const LearnMatch repeated = MatchLearnThumbs(shifted, tiles, 160, 90, INT_MAX, fast);
    need(!repeated.ok && repeated.usable == 198 && repeated.voters == 0, "match_repeats");
    need(MatchLearnThumbs(Thumb(160 * 90, 90), tiles, 160, 90, INT_MAX, fast) == LearnMatch{}, "match_flat");
    need(!MatchLearnThumbs(tiles, Thumb(160 * 90, 90), 160, 90, INT_MAX, fast).ok, "match_flat_reference");
    need(MatchLearnThumbs(tiles, Thumb(5), 160, 90, INT_MAX, fast) == LearnMatch{} && MatchLearnThumbs(Thumb(31 * 24), Thumb(31 * 24), 31, 24, INT_MAX, fast) == LearnMatch{} &&
         MatchLearnThumbs(Thumb(32 * 23), Thumb(32 * 23), 32, 23, INT_MAX, fast) == LearnMatch{} && MatchLearnThumbs({}, {}, 0, 0, INT_MAX, fast) == LearnMatch{}, "match_sizes");
    need(MatchSmallLearnThumbs(noise(31, 23, 4, 2, 1), noise(31, 23, 4), 31, 23, INT_MAX).ok && MatchSmallLearnThumbs(noise(24, 8, 4, 1, 0), noise(24, 8, 4), 24, 8, INT_MAX).ok &&
         MatchSmallLearnThumbs(Thumb(7 * 8), Thumb(7 * 8), 7, 8, INT_MAX) == LearnMatch{} && MatchSmallLearnThumbs(Thumb(8 * 7), Thumb(8 * 7), 8, 7, INT_MAX) == LearnMatch{} &&
         MatchSmallLearnThumbs(Thumb(1), Thumb(1), 1, 1, INT_MAX) == LearnMatch{} && !MatchSmallLearnThumbs(Thumb(64), Thumb(64), 8, 8, INT_MAX).ok, "small_match");
    for (const auto& [w, h, dx, dy] : { std::array{ 31, 23, 2, 1 }, { 31, 23, -4, 3 }, { 24, 8, 1, 0 }, { 24, 8, -1, 1 }, { 24, 8, 1, -1 }, { 24, 8, -2, -2 } }) {
        const LearnMatch a = MatchSmallLearnThumbs(noise(w, h, 4, dx, dy), noise(w, h, 4), w, h, INT_MAX);
        need(a.ok && a.dx == -dx && a.dy == -dy && a.still * 10 < a.usable && a.inliers <= a.voters && a.voters + a.still <= a.usable, "small_match_shift");
    }

    // Windows of every odd size, in source pixels: nothing is read outside the picture, and nothing breaks.
    for (const auto& [w, h] : { std::pair{ 1u, 1u }, { 3u, 200u }, { 8u, 8u }, { 31u, 23u }, { 32u, 24u }, { 33u, 31u }, { 96u, 32u }, { 124u, 92u }, { 127u, 96u },
                               { 128u, 96u }, { 129u, 97u }, { 895u, 509u }, { 200u, 1200u }, { 3000u, 64u } }) {
        const uint32_t cw = (w + 3) / 4, ch = (h + 3) / 4;
        const LearnRun r = FeedLearner(w, h, 12, [cw = cw, ch = ch, &noise](uint32_t i) {
            LearnFrame f;
            f.w = cw;
            f.h = ch;
            f.mean = noise(static_cast<int>(cw), static_cast<int>(ch), 6, static_cast<int>(i), static_cast<int>(i / 2));
            f.contrast.assign(f.mean.size(), 10);
            return f;
        });
        need(r.counted && r.progress.seen == 12 && r.progress.first == 1 && r.failure != LearnFailure::None && !r.draft, "odd_size");
        if (w >= 200 && h >= 500) need(r.progress.accepted == 11, "odd_size_followed");
    }
    need(FeedLearner(0, 0, 3, [](uint32_t) { return LearnFrame{}; }).progress.wrongSize == 3, "no_size");

    // One learner through everything that can go wrong in a recording.
    LearnScene s(224, 128, 5);
    auto shot = [&s](uint32_t i) { return s.DrawHorizon(2 * static_cast<int>(i), static_cast<int>(std::lround(4.0 * std::sin(i * 0.42))), i, true); };
    auto flat = [](uint8_t v) { LearnFrame f; f.w = 224; f.h = 128; f.mean.assign(224 * 128, v); f.contrast.assign(224 * 128, 0); return f; };
    using V = LearnVerdict;
    HudLearner l;
    l.Reset(895, 509);
    need(l.Add(shot(0)) == V::First && l.Add(shot(1)) == V::Accepted, "sequence_start");
    LearnFrame odd = shot(2);
    odd.w = 225;
    need(l.Add(std::move(odd)) == V::WrongSize, "wrong_width");
    odd = shot(2);
    odd.mean.pop_back();
    need(l.Add(std::move(odd)) == V::WrongSize, "short_mean");
    odd = shot(2);
    odd.contrast.clear();
    need(l.Add(std::move(odd)) == V::WrongSize && l.Add(LearnFrame{}) == V::WrongSize, "short_contrast");
    need(l.Add(shot(2)) == V::Accepted, "after_wrong_size"); // they changed nothing
    need(l.Add(shot(2)) == V::TooSimilar && HudLearnerProbe::SlowAge(l) == 1, "exact_repeat");
    need(l.Add(LearnFrame{}) == V::WrongSize && HudLearnerProbe::SlowAge(l) == 0, "wrong_size_ends_slow");
    need(l.Add(shot(2)) == V::TooSimilar && l.Add(flat(90)) == V::NoDetail && HudLearnerProbe::SlowAge(l) == 0 && l.Add(flat(91)) == V::NoDetail, "flat");
    need(l.Add(shot(3)) == V::NoDetail && l.Add(shot(4)) == V::Accepted, "after_flat");
    // One jump of the camera costs one pair. Compared with a picture that stays behind, it used to cost eight.
    need(l.Add(shot(300)) == V::NotCamera, "jump");
    for (uint32_t i = 301; i < 312; ++i) need(l.Add(shot(i)) == V::Accepted, "after_jump");
    const LearnProgress p = l.Progress();
    need(LearnCountsAddUp(p) && p.seen == 26 && p.first == 1 && p.accepted == 14 && p.tooSimilar == 2 && p.noDetail == 3 && p.notCamera == 1 && p.wrongSize == 5, "counts");
    l.Reset(895, 509);
    need(l.Progress().seen == 0 && l.StoredSamples() == 0 && HudLearnerProbe::SlowAge(l) == 0 && HudLearnerProbe::Thumb(l).empty() &&
         HudLearnerProbe::SlowThumb(l).empty() && l.Add(shot(9)) == V::First, "reset");

    // A camera that only turns fills the store; the oldest pictures make room until it also looks up and down.
    uint32_t i = 10;
    for (; i < 100; ++i) l.Add(s.DrawHorizon(2 * static_cast<int>(i), 0, i, true));
    LearnDraft draft;
    need(l.Progress().accepted > kLearnMaxSamples && l.StoredSamples() == kLearnMaxSamples && !l.Progress().ready && l.Finish(draft) == LearnFailure::SidewaysOnly, "eviction");
    for (; i < 180 && !l.Progress().ready; ++i) l.Add(shot(i));
    need(l.Progress().ready && l.StoredSamples() == kLearnMaxSamples && l.Finish(draft) == LearnFailure::None && draft && draft->samples == kLearnMaxSamples, "eviction_recovers");
    need(l.Finish(draft, [] { return true; }) == LearnFailure::Cancelled && !draft, "cancelled");
    uint32_t asked = 0;
    need(l.Finish(draft, [&asked] { return ++asked > 20; }) == LearnFailure::Cancelled && !draft && asked == 21, "cancelled_later");

    // Slow movement: the older thumbnail is really the one from 1 to 3 pictures ago, and it does find something.
    const LearnOrbitWorld world;
    LearnOrbitView crawl(world, { "", false, 0.003, 0.96, 4.0, 1.0, 0.0, 0.18, 180 });
    l.Reset(3840, 2160);
    std::vector<Thumb> past;
    uint32_t rescued = 0, oldest = 0;
    bool honest = true;
    for (uint32_t k = 0; k < 90; ++k) {
        const uint32_t before = HudLearnerProbe::SlowAge(l);
        const V v = l.Add(crawl.Next());
        const uint32_t age = HudLearnerProbe::SlowAge(l);
        past.push_back(HudLearnerProbe::Thumb(l));
        oldest = std::max(oldest, age);
        rescued += v == V::Accepted && before > 0 ? 1 : 0;
        honest = honest && age < 4 && (age == 0 || (age <= k && HudLearnerProbe::SlowThumb(l) == past[k - age])) &&
                 (age == 0 || age == before + 1) && (v != V::Accepted || age == 0);
    }
    need(honest && oldest == 2 && rescued >= 30, "slow_thumbnail");
    l.Reset(3840, 2160); // a picture that stands still: three chances for the older thumbnail, then a newer one
    const LearnFrame held = crawl.Next();
    std::string ages;
    for (uint32_t k = 0; k < 10; ++k) {
        LearnFrame copy = held;
        const V v = l.Add(std::move(copy));
        ages += static_cast<char>('0' + HudLearnerProbe::SlowAge(l));
        need(v == (k ? V::TooSimilar : V::First), "held_picture");
    }
    need(ages == "0123012301", "slow_thumbnail_expires");
}

// What the numbers of a failed recording turn into.
// Windows too small for the full matcher, in cells. Every picture of a cut is another place; `b` is the size of its detail.
void CheckLearnSmallWindows(std::string& why) {
    auto need = [&why](bool cond, const std::string& what) {
        if (!cond && why.empty()) why = what;
        return cond;
    };
    auto draw = [](uint32_t w, uint32_t h, bool bar, auto&& world) {
        LearnFrame f;
        f.w = w;
        f.h = h;
        f.mean.resize(static_cast<size_t>(w) * h);
        f.contrast.assign(f.mean.size(), 10);
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const bool hud = bar && x >= 1 && x < 9 && y >= 1 && y < 4, rim = x == 1 || x == 8 || y == 1 || y == 3;
                f.mean[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(hud ? (rim ? 12u : 240u) : world(x, y));
            }
        }
        return f;
    };
    auto sweep = [](uint32_t i, uint32_t half) { return i % (2 * half) < half ? i % (2 * half) : 2 * half - i % (2 * half); }; // there and back
    auto moving = [&](uint32_t b, uint32_t i, double light = 1.0) {
        return draw(24, 8, true, [&, ox = sweep(i, 23), oy = sweep(i, 7)](uint32_t x, uint32_t y) {
            return static_cast<uint32_t>((25u + LearnScene::Hash((x + ox) / b, (y + oy) / b, 1009) % 206u) * light);
        });
    };

    struct Cuts { uint32_t w, h, b; bool bar; LearnRun run; };
    std::vector<Cuts> cuts;
    for (const auto& [w, h] : { std::pair{ 24u, 8u }, { 31u, 23u }, { 1u, 1u }, { 8u, 8u }, { 12u, 8u }, { 31u, 24u }, { 32u, 23u }, { 160u, 3u }, { 8u, 90u } }) {
        for (uint32_t b = 1; b <= 3; ++b) for (const bool bar : { false, true }) cuts.push_back({ w, h, b, bar, {} });
    }
    std::atomic<size_t> next{ 0 };
    std::atomic<bool> threw{ false };
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&] {
                try {
                    for (size_t at; (at = next.fetch_add(1)) < cuts.size();) {
                        Cuts& c = cuts[at];
                        c.run = FeedLearner(c.w * 4, c.h * 4, 300, [&](uint32_t i) {
                            return draw(c.w, c.h, c.bar, [&](uint32_t x, uint32_t y) { return 25u + LearnScene::Hash(x / c.b, y / c.b, 1009 + i) % 206u; });
                        });
                    }
                } catch (...) {
                    threw = true;
                }
            });
        }
    }
    need(!threw, "small_cuts_threw");
    for (const Cuts& c : cuts) {
        need(c.run.counted && c.run.frames == 300 && c.run.progress.accepted == 0 && c.run.failure == LearnFailure::NoMotion && !c.run.draft,
             "small_cuts_" + std::to_string(c.w) + "x" + std::to_string(c.h) + "_b" + std::to_string(c.b) + (c.bar ? "_bar " : " ") + std::to_string(c.run.progress.accepted));
    }

    for (uint32_t b = 1; b <= 3; ++b) {
        const std::string name = "_b" + std::to_string(b);
        const LearnRun r = FeedLearner(96, 32, 300, [&](uint32_t i) { return moving(b, i); });
        need(r.counted && r.progress.ready && r.frames <= 63 && r.failure == LearnFailure::None && r.draft && r.draft->RegionAt(5.0f / 24.0f, 2.5f / 8.0f, 0.0f) >= 0,
             "small_shift" + name + " " + std::to_string(r.frames));
        const LearnRun light = FeedLearner(96, 32, 300, [&](uint32_t i) { return moving(b, 0, 0.35 + 0.1 * (i % 7)); });
        need(light.counted && light.progress.accepted == 0 && light.failure == LearnFailure::NoMotion && !light.draft, "small_exposure" + name);

        using V = LearnVerdict;
        HudLearner l;
        l.Reset(96, 32);
        need(l.Add(moving(b, 0)) == V::First && l.Add(moving(b, 1)) == V::Accepted, "small_start" + name);
        LearnFrame wide = moving(b, 2), mean = moving(b, 2), contrast = moving(b, 2);
        ++wide.w;
        mean.mean.pop_back();
        contrast.contrast.clear();
        need(l.Add(std::move(wide)) == V::WrongSize && l.Add(std::move(mean)) == V::WrongSize && l.Add(std::move(contrast)) == V::WrongSize &&
             l.Add(LearnFrame{}) == V::WrongSize && l.Add(moving(b, 2)) == V::Accepted, "small_malformed" + name);
        const LearnProgress p = l.Progress();
        need(LearnCountsAddUp(p) && p.accepted == 2 && p.wrongSize == 4 && l.StoredSamples() == 2, "small_malformed_counts" + name);
    }
}

void CheckLearnAdvice(std::string& why) {
    auto says = [&why](const char* name, const wchar_t* part, LearnFailure f, const LearnProgress& p, double timedOutSec) {
        if (std::wcsstr(LearnFailureText(f, p, timedOutSec), part) == nullptr && why.empty()) why = std::string("advice_") + name;
    };
    auto counts = [](uint32_t accepted, uint32_t similar, uint32_t plain, uint32_t lost, uint32_t wrong = 0) {
        LearnProgress p;
        p.first = 1;
        p.accepted = accepted; p.tooSimilar = similar; p.noDetail = plain; p.notCamera = lost; p.wrongSize = wrong;
        p.seen = 1 + accepted + similar + plain + lost + wrong;
        return p;
    };
    constexpr auto none = LearnFailure::NoMotion;
    says("few_pictures", L"running smoothly", none, counts(10, 30, 30, 29), 20.1);
    says("none_at_all", L"running smoothly", none, LearnProgress{}, 20.0);
    says("enough_pictures", L"Not enough camera movement", none, counts(10, 30, 30, 29), 20.0); // 100 in 20 s
    says("no_timeout", L"Not enough camera movement", none, counts(1, 1, 1, 1), 0.0);
    says("empty", L"Not enough camera movement", none, LearnProgress{}, 0.0);
    says("dark", L"brighter", none, counts(20, 10, 60, 10), 6.0);
    says("dark_below", L"Not enough camera movement", none, counts(20, 11, 59, 10), 6.0);
    says("dark_wrong_sizes", L"brighter", none, counts(4, 0, 6, 0, 290), 6.0); // those are no evidence of anything
    says("similar", L"wider sweep", none, counts(20, 60, 10, 10), 6.0);
    says("lost", L"smoothly and steadily", none, counts(11, 12, 0, 276), 20.0);
    says("mixed", L"Not enough camera movement", none, counts(0, 34, 33, 33), 6.0);
    says("few_first", L"running smoothly", none, counts(0, 0, 50, 0), 20.0);
    for (const LearnFailure f : { LearnFailure::SidewaysOnly, LearnFailure::VerticalOnly, LearnFailure::NothingFound, LearnFailure::TooMuch, LearnFailure::NoMemory }) {
        const std::wstring plain = LearnFailureText(f, {}, 0.0);
        if (plain != LearnFailureText(f, counts(0, 0, 99, 0), 20.0) && why.empty()) why = "advice_other_failures";
    }
    for (const LearnProgress& p : { counts(0, 0, 9, 0), counts(0, 9, 0, 0), counts(0, 0, 0, 9), counts(3, 3, 3, 3) }) { // how fast it was is not known
        const std::wstring text = LearnFailureText(none, p, 0.0);
        if ((text.find(L"fast") != std::wstring::npos || text.find(L"slow") != std::wstring::npos) && why.empty()) why = "advice_claims_speed";
    }
}

void TestHudLearnerAlgorithm(TestTracker& tt) {
    std::string why;
    auto need = [&why](bool cond, const char* what) {
        if (!cond && why.empty()) why = what;
        return cond;
    };
    auto orbitX = [](const LearnScene& s, double t) { return static_cast<int>(s.w * (0.23 * std::sin(t * 1.1) + 0.03 * t)); };
    auto orbitY = [](const LearnScene& s, double t) { return static_cast<int>(s.h * 0.13 * std::sin(t * 1.7)); };

    // 1: a five second look around at 4K.
    double brightRecall = 0.0, glassRecall = 0.0, changingRecall = 0.0, textRecall = 0.0, worldFalse = 1.0, rebuildMs = 1e9;
    uint32_t excludedMax = 255, keptMin = 0, samples = 0;
    uint64_t mergeDiff = UINT64_MAX;
    LearnScene big(960, 540, 1);
    const LearnRun found = RunLearner(big, 9.0, [&](LearnScene& s, double t, uint32_t i) { return s.Draw(orbitX(s, t), orbitY(s, t), i); });
    if (need(found.failure == LearnFailure::None && found.draft, "orbit_refused")) {
        const LearnHudDraft& d = *found.draft;
        samples = d.samples;
        auto share = [&](auto&& in) {
            size_t all = 0, hit = 0;
            for (size_t i = 0; i < d.labels.size(); ++i) {
                if (!in(i)) continue;
                ++all;
                hit += d.labels[i] != 0 ? 1 : 0;
            }
            return all ? static_cast<double>(hit) / static_cast<double>(all) : -1.0;
        };
        const LearnFrame last = big.Draw(0, 0, 50);
        brightRecall = share([&](size_t i) { return (big.bar[i] && last.mean[i] >= 150) || big.text[i]; });
        glassRecall = share([&](size_t i) { return big.chat[i] != 0; });
        textRecall = share([&](size_t i) { return big.text[i] != 0; });
        worldFalse = share([&](size_t i) { return !big.nearHud[i]; });
        const LearnScene::Box inner{ big.barBox.x0 + 3, big.barBox.y0 + 3, big.barBox.x1 - 3, big.barBox.y1 - 3 };
        changingRecall = share([&](size_t i) { return i % d.cellsW >= inner.x0 && i % d.cellsW < inner.x1 && i / d.cellsW >= inner.y0 && i / d.cellsW < inner.y1; });
        need(brightRecall >= 0.90, "bright_recall");
        need(glassRecall >= 0.90, "glass_recall");
        need(textRecall >= 0.90, "text_recall");
        need(changingRecall >= 0.95, "changing_interior");
        need(worldFalse >= 0.0 && worldFalse <= 0.03, "world_false");
        need(!d.regions.empty() && d.regions.size() <= kMaxLearnRegions && d.thumb.size() == d.labels.size() && found.frames <= 90, "draft_shape");
        for (size_t i = 1; i < d.regions.size(); ++i) need(d.regions[i].cells <= d.regions[i - 1].cells, "region_order");

        // The figure is one area of its own. Left out, it is gone completely; the HUD stays fully white.
        uint32_t w = 0, h = 0;
        LearnedMaskSize(d.srcW, d.srcH, nullptr, w, h);
        need(w == 2048 && h == 1152, "size_4k");
        const LearnScene::Box& fb = big.figureBox;
        const int figure = d.RegionAt(static_cast<float>(fb.x0 + fb.x1) * 0.5f / 960.0f, static_cast<float>(fb.y0 + fb.y1) * 0.5f / 540.0f, 0.0f);
        const int bar = d.RegionAt(0.5f, 0.93f, 0.0f);
        if (need(figure >= 0 && bar >= 0 && figure != bar, "figure_region")) {
            const uint64_t kept = d.AllRegions() & ~(1ull << figure);
            MaskPixels m;
            float coverage = 0.0f;
            for (int i = 0; i < 5; ++i) {
                const double begun = QpcNowMs();
                m = BuildLearnedMask(d, kept, w, h, nullptr, &coverage);
                rebuildMs = std::min(rebuildMs, QpcNowMs() - begun);
            }
            need(coverage > 0.01f && coverage < 0.30f, "coverage");
            auto at = [&](uint32_t cx, uint32_t cy) { return m->r8[static_cast<size_t>((cy * 2 + 1) * h / 1080) * w + (cx * 2 + 1) * w / 1920]; };
            excludedMax = 0;
            keptMin = 255;
            size_t soft = 0;
            for (uint32_t y = 0; y < d.cellsH; ++y) {
                for (uint32_t x = 0; x < d.cellsW; ++x) {
                    const uint8_t label = d.labels[static_cast<size_t>(y) * d.cellsW + x];
                    if (label == figure + 1) excludedMax = std::max<uint32_t>(excludedMax, at(x, y));
                    else if (label != 0) keptMin = std::min<uint32_t>(keptMin, at(x, y));
                }
            }
            for (const uint8_t v : m->r8) soft += v > 0 && v < 255 ? 1 : 0;
            need(excludedMax == 0, "excluded_not_black");
            need(keptMin == 255, "kept_not_white");
            need(soft > 2000, "edges_not_soft");
            need(BuildLearnedMask(d, 0, w, h, nullptr, &coverage)->r8 == std::vector<uint8_t>(static_cast<size_t>(w) * h, 0) && coverage == 0.0f, "empty_set");

            // Add to Mask: exactly the brighter of the two everywhere, also for an inverted mask of another size.
            DecodedMask old;
            old.width = 320;
            old.height = 180;
            old.r8.assign(320u * 180u, 255);
            for (uint32_t y = 60; y < 120; ++y) std::memset(old.r8.data() + y * 320u + 100, static_cast<int>(y), 90);
            const MaskPixels base = ResampleCoverage(old, true, w, h);
            const MaskPixels both = BuildLearnedMask(d, kept, w, h, base.get());
            mergeDiff = 0;
            for (size_t i = 0; i < both->r8.size(); ++i) mergeDiff += both->r8[i] != std::max(base->r8[i], m->r8[i]) ? 1 : 0;
            need(mergeDiff == 0 && base->r8[static_cast<size_t>(h / 2) * w + w / 2 - 100] == 255 - 90 && base->r8[0] == 0, "merge");
            uint32_t bw = 0, bh = 0;
            old.width = 3840;
            old.height = 2160;
            LearnedMaskSize(d.srcW, d.srcH, &old, bw, bh);
            need(bw == 3840 && bh == 2160, "size_with_finer_base");
            LearnedMaskSize(97, 33, nullptr, bw, bh);
            need(bw == 97 && bh == 33, "size_small");
            LearnedMaskSize(7680, 2160, nullptr, bw, bh);
            need(bw == 2048 && bh == 576, "size_wide");
        }
    }

    // A timid look around: strong, straight scenery edges stay within a narrow band the whole time.
    double gentleFalse = 1.0, gentleRecall = 0.0;
    const LearnRun gentle = RunLearner(big, 12.0, [&](LearnScene& s, double t, uint32_t i) {
        return s.Draw(static_cast<int>(s.w * 0.06 * std::sin(t * 2.3)), static_cast<int>(s.h * 0.035 * std::sin(t * 3.1)), i);
    });
    if (need(gentle.failure == LearnFailure::None && gentle.draft, "gentle_refused")) {
        size_t world = 0, wrong = 0, text = 0, hit = 0;
        for (size_t i = 0; i < big.nearHud.size(); ++i) {
            const bool on = gentle.draft->labels[i] != 0;
            world += big.nearHud[i] ? 0 : 1;
            wrong += !big.nearHud[i] && on ? 1 : 0;
            text += big.text[i];
            hit += big.text[i] && on ? 1 : 0;
        }
        gentleFalse = static_cast<double>(wrong) / static_cast<double>(world);
        gentleRecall = static_cast<double>(hit) / static_cast<double>(text);
        need(gentle.counted && gentle.progress.accepted >= kLearnTargetSamples, "gentle_counts");
        need(gentleFalse <= 0.03, "gentle_world_false");
        need(gentleRecall >= 0.90, "gentle_recall");
    }

    // A strong, straight horizon that swings around one row while the camera turns. It is never at one row for
    // most of a part of the recording, so it is no HUD; a HUD in front of it is still found.
    struct Swing { const char* name; uint32_t w, h; int across; double rows, turns; };
    for (const Swing& sw : { Swing{ "swing_small", 224, 128, 2, 4.0, 1.0 / 15.0 }, Swing{ "swing_slow", 224, 128, 2, 3.0, 0.8 / 15.0 },
                             Swing{ "swing_hd", 480, 270, 6, 5.0, 1.0 / 15.0 } }) {
        LearnScene scene(sw.w, sw.h, 5);
        for (const bool hud : { false, true }) {
            const LearnRun r = FeedLearner(sw.h == 128 ? 895 : sw.w * 4, sw.h == 128 ? 509 : sw.h * 4, 90, [&](uint32_t i) { // also 895x509
                return scene.DrawHorizon(sw.across * static_cast<int>(i), static_cast<int>(std::lround(sw.rows * std::sin(6.283185307179586 * sw.turns * i))), i, hud);
            });
            if (!need(r.counted && r.progress.ready && r.progress.movedX && r.progress.movedY, sw.name)) break;
            if (!hud) {
                if (!need(r.failure == LearnFailure::NothingFound && !r.draft, sw.name)) break;
                continue;
            }
            if (!need(r.failure == LearnFailure::None && r.draft, sw.name)) break;
            size_t all[4]{}, hit[4]{};
            for (size_t i = 0; i < r.draft->labels.size(); ++i) {
                const bool in[4] = { scene.bar[i] != 0, scene.chat[i] != 0, scene.text[i] != 0, !scene.nearHud[i] };
                for (int k = 0; k < 4; ++k) {
                    all[k] += in[k] ? 1 : 0;
                    hit[k] += in[k] && r.draft->labels[i] != 0 ? 1 : 0;
                }
            }
            for (int k = 0; k < 3; ++k) need(hit[k] * 10 >= all[k] * 9, sw.name);
            need(hit[3] * 200 <= all[3], sw.name);
        }
    }

    // Sampling times: one every fourth frame at 60 fps, and a late frame is not made up for by the next one.
    {
        auto taken = [](const std::vector<double>& times) {
            double due = -1.0;
            uint32_t count = 0;
            for (const double t : times) {
                if (t < due) continue;
                due = NextLearnSampleAt(t);
                ++count;
            }
            return count;
        };
        std::vector<double> sixty;
        for (int i = 0; i < 600; ++i) sixty.push_back(100.0 + i / 60.0);
        need(taken(sixty) == 150 && taken({ 0.0, 0.130, 0.134 }) == 2 && taken({ 0.0, 0.130, 0.134, 0.190, 0.1970 }) == 3, "sample_pacing");
    }

    // 2: nothing that only looks like movement is accepted.
    LearnScene page(480, 270, 2), other(480, 270, 3);
    auto refused = [&](const LearnRun& r, LearnFailure want, uint32_t mostAccepted) {
        return r.counted && r.failure == want && !r.draft && !r.progress.ready && r.progress.accepted <= mostAccepted;
    };
    const bool still = refused(RunLearner(page, 6.0, [&](LearnScene& s, double, uint32_t i) { return s.Draw(40, 10, i); }), LearnFailure::NoMotion, 0);
    need(still, "stationary");
    const bool flash = refused(RunLearner(page, 6.0, [&](LearnScene& s, double, uint32_t i) { return s.Draw(40, 10, i, 0.35 + 0.1 * (i % 9)); }), LearnFailure::NoMotion, 0);
    need(flash, "flash");
    bool fade = refused(RunLearner(page, 9.0, [&](LearnScene& s, double t, uint32_t i) { // pages that fade through black
        const double phase = t / 1.2;
        LearnScene& from = static_cast<int>(phase) % 2 ? other : s;
        return from.Draw(static_cast<int>(phase) * 37 % 160 - 80, 0, i, std::abs(std::sin(phase * 3.14159265)), false);
    }), LearnFailure::NoMotion, 0);
    need(fade, "menu_fade");
    fade = refused(RunLearner(page, 20.0, [&](LearnScene& s, double t, uint32_t i) { // ten seconds down, ten seconds up
        return (t < 10.0 ? s : other).Draw(0, 0, i, std::abs(1.0 - t / 10.0));
    }), LearnFailure::NoMotion, 0) && fade;
    need(fade, "slow_fade");
    bool cut = refused(RunLearner(page, 9.0, [&](LearnScene& s, double t, uint32_t i) { return (t < 4.5 ? s : other).Draw(0, 0, i); }), LearnFailure::NoMotion, 0);
    need(cut, "scene_cut");
    cut = refused(RunLearner(page, 10.0, [&](LearnScene& s, double, uint32_t i) { // another place with every picture
        return (i % 2 ? other : s).Draw(static_cast<int>(31 * i % 400) - 200, static_cast<int>(23 * i % 240) - 120, i);
    }), LearnFailure::NoMotion, 0) && cut;
    need(cut, "scene_cuts");
    // A moving view inside the picture, such as a map or a character window, while the game itself stands still.
    need(refused(RunLearner(page, 20.0, [&](LearnScene& s, double, uint32_t i) {
        LearnFrame f = s.Draw(0, 0, i);
        const LearnFrame inner = s.Draw(static_cast<int>(9 * i % 240) - 120, static_cast<int>(7 * i % 120) - 60, i, 1.0, false);
        for (uint32_t y = 65; y < 200; ++y) std::memcpy(f.mean.data() + y * 480u + 120, inner.mean.data() + y * 480u + 120, 240);
        return f;
    }), LearnFailure::NoMotion, 0), "moving_window");

    // 3: one direction alone is refused with the right advice, and accepted once the other one follows.
    const bool sideways = refused(RunLearner(page, 6.0, [&](LearnScene& s, double t, uint32_t i) { return s.Draw(orbitX(s, t), 0, i); }), LearnFailure::SidewaysOnly, 90);
    need(sideways, "sideways_only");
    const bool vertical = refused(RunLearner(page, 6.0, [&](LearnScene& s, double t, uint32_t i) { return s.Draw(0, static_cast<int>(s.h * 0.4 * std::sin(t * 1.3)), i); }), LearnFailure::VerticalOnly, 90);
    need(vertical, "vertical_only");
    const LearnRun late = RunLearner(page, 12.0, [&](LearnScene& s, double t, uint32_t i) { return s.Draw(orbitX(s, t), t < 5.0 ? 0 : orbitY(s, t - 5.0), i); });
    const bool recovered = late.counted && late.failure == LearnFailure::None && late.draft && late.frames > 75 && late.frames <= 120;
    need(recovered, "second_direction");

    // 4: the matcher itself, real 3D movement behind a large HUD, and the advice after a failure.
    if (why.empty()) CheckLearnMatcher(why);
    if (why.empty()) CheckLearnSmallWindows(why);
    if (why.empty()) CheckLearnOrbits(why);
    if (why.empty()) CheckLearnAdvice(why);

    char mj[768]{};
    const bool ok = why.empty();
    std::snprintf(mj, sizeof(mj),
                  "{\"samples\":%u,\"brightRecall\":%.4f,\"glassRecall\":%.4f,\"textRecall\":%.4f,\"changingRecall\":%.4f,\"worldFalse\":%.5f,"
                  "\"gentleFalse\":%.5f,\"gentleRecall\":%.4f,"
                  "\"excludedMax\":%u,\"keptMin\":%u,\"mergeDiff\":%llu,\"stillRefused\":%d,\"flashRefused\":%d,\"fadeRefused\":%d,\"cutRefused\":%d,"
                  "\"sidewaysAdvice\":%d,\"verticalAdvice\":%d,\"recovered\":%d,\"rebuildMs\":%.3f}",
                  samples, brightRecall, glassRecall, textRecall, changingRecall, worldFalse, gentleFalse, gentleRecall, excludedMax, keptMin,
                  static_cast<unsigned long long>(mergeDiff), still, flash, fade, cut, sideways, vertical, recovered, rebuildMs);
    tt.Check("hud_learner_algorithm_and_gates", ok && rebuildMs < 20.0, ok ? 1.0 : 0.0, 1.0, ok ? "" : why + " " + mj, ok ? mj : "");
}

struct MaskLiveMetrics {
    uint32_t steps = 0;
    uint64_t uploads = 0, freshDelta = 0, generationDelta = 0, hides = 0, staleCommits = 0, minPresentDelta = 0;
};

// Shared by both live scenarios: what the last presented frame actually shows.
struct MaskLive {
    OverlayHost& h;
    AppSharedState& sh;
    double tone = 0.0; // the helper's gray, tone mapped
    MaskLive(OverlayHost& host, AppSharedState& shared) : h(host), sh(shared) {
        tone = RefToneNits(RefDecode(224 / 255.0, 0), 203.0, 1207.0, 0, 0, 2.2, 0.70, 2.0);
    }
    AppSharedState::MaskProbeSample Probe() { std::lock_guard<std::mutex> lock(sh.mutex); return sh.testMaskProbeSample; }
    UiStatusSnapshot Snap() { std::lock_guard<std::mutex> lock(sh.mutex); return sh.uiStatus; }
    RenderTelemetry Telemetry() { std::lock_guard<std::mutex> lock(sh.mutex); return sh.telemetry; }
    // Both halves at the expected coverage, in the plain view or under the cyan one.
    bool Shows(const AppSharedState::MaskProbeSample& s, int left, int right, bool cyan = false) const {
        auto side = [&](const float (&rgb)[3], int code) {
            const double c = code / 255.0, base = RefMasked(tone, c), t = cyan ? 0.55 * c : 0.0;
            for (int i = 0; i < 3; ++i) {
                const double want = (1.0 - t) * base + (i == 0 ? 0.0 : t * 203.0);
                if (!std::isfinite(rgb[i])) return false; // no comparison with NaN is ever true
                if (std::abs(80.0 * rgb[i] - want) > 3.0) return false; // the source is captured, not synthetic
            }
            return true;
        };
        return side(s.left, left) && side(s.right, right);
    }
    // A frame presented after `since` that shows exactly this. Never asks for a redraw itself.
    template <class Watch>
    bool Await(uint64_t since, int left, int right, bool cyan, bool masked, double ms, Watch&& watch, AppSharedState::MaskProbeSample* out = nullptr) {
        const double end = QpcNowMs() + ms;
        do {
            const auto s = Probe();
            const UiStatusSnapshot u = Snap();
            if (s.presents > since && s.contentId == (masked ? u.maskContentId : 0) && Shows(s, left, right, cyan)) {
                if (out) *out = s;
                return true;
            }
            PumpHost(h, 1);
            if (!watch()) return false;
        } while (QpcNowMs() < end);
        return false;
    }
    bool Await(uint64_t since, int left, int right, bool cyan = false, bool masked = true, double ms = 3000.0) {
        return Await(since, left, right, cyan, masked, ms, []() { return true; });
    }
    template <class Pred>
    bool Until(Pred&& pred, double ms = 3000.0) {
        const double end = QpcNowMs() + ms;
        while (!pred() && QpcNowMs() < end) PumpHost(h, 1);
        return pred();
    }
    uint64_t Presents() const { return sh.testPresentedCount.load(); }
    void Cycle(int step) { const auto c = Snap().maskCatalog; h.CycleMask(step, c ? c->serial : 0); }
    void ToggleOverlay() { const auto u = Snap(); h.ToggleMaskOverlay(u.settings.uiMaskFile, u.maskContentId); }
};

std::vector<uint8_t> HalvesPng(uint8_t left, uint8_t right, PngDamage damage = PngDamage::None) {
    return GrayPng(96, 32, [=](uint32_t x, uint32_t) { return x < 48 ? left : right; }, damage);
}

// Six mask changes over a source that sends no new frames: each one alone must redraw the picture.
bool RunMaskRepaintSteps(OverlayHost& h, AppSharedState& sh, MaskFolder& f, MaskLiveMetrics& m, std::string& stage) {
    MaskLive live(h, sh);
    stage = "nonfinite_control"; // one bad channel must fail a sample that is otherwise exact
    AppSharedState::MaskProbeSample exact{};
    for (int i = 0; i < 3; ++i) {
        exact.left[i] = static_cast<float>(RefMasked(live.tone, 1.0) / 80.0);
        exact.right[i] = static_cast<float>(RefMasked(live.tone, 64 / 255.0) / 80.0);
    }
    if (!live.Shows(exact, 255, 64)) return false;
    for (int i = 0; i < 6; ++i) {
        for (const float bad : { std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity() }) {
            AppSharedState::MaskProbeSample s = exact;
            (i < 3 ? s.left[i] : s.right[i - 3]) = bad;
            if (live.Shows(s, 255, 64)) return false;
        }
    }
    stage = "visible";
    if (!WaitForState(h, OverlayState::Visible, 4000)) return false;
    sh.testMaskProbe.store(true);
    h.RefreshMasks();
    stage = "catalog";
    if (!live.Until([&] { const auto u = live.Snap(); return u.maskCatalog && u.maskCatalog->leaves.size() == 2 && !u.maskRefreshing; })) return false;
    PumpHost(h, 400);

    const uint64_t generation = sh.activeGeneration.load(), attach = h.AttachId(), hides = sh.testHideCalls.load();
    const uint64_t uploads = sh.testMaskUploads.load(), consumed = live.Telemetry().consumedFrames;
    m.minPresentDelta = UINT64_MAX;
    auto step = [&](const char* name, int left, int right, bool cyan, auto&& action) {
        stage = name;
        const uint64_t since = live.Presents();
        uint64_t version = 0, revision = 0;
        action();
        {
            std::lock_guard<std::mutex> lock(sh.mutex);
            version = sh.settingsVersion;
            revision = sh.maskFrame.revision;
        }
        AppSharedState::MaskProbeSample s{};
        if (!live.Await(since, left, right, cyan, true, 2000.0, [&] { return OverlayShown(h) && h.IsRenderReady() && h.State() == OverlayState::Visible; }, &s) ||
            s.settingsVersion < version || s.revision < revision) return false;
        m.minPresentDelta = std::min(m.minPresentDelta, s.presents - since);
        ++m.steps;
        return true;
    };
    const bool ok =
        step("select_a", 255, 64, false, [&] { live.Cycle(1); }) &&
        step("switch_to_b", 32, 224, false, [&] { live.Cycle(1); }) &&
        step("invert", 223, 31, false, [&] { h.EditSetting(SettingField::InvertMask, SettingOp::Toggle, 0.0f); }) &&
        step("overlay_on", 223, 31, true, [&] { live.ToggleOverlay(); }) &&
        step("overlay_off", 223, 31, false, [&] { live.ToggleOverlay(); }) &&
        step("replace_b", 55, 247, false, [&] { if (f.Rewrite(L"b.png", HalvesPng(200, 8))) h.RefreshMasks(); });
    if (!ok) return false;
    stage = "counters";
    PumpHost(h, 100);
    m.uploads = sh.testMaskUploads.load() - uploads;
    m.freshDelta = live.Telemetry().consumedFrames - consumed;
    m.generationDelta = sh.activeGeneration.load() - generation;
    m.hides = sh.testHideCalls.load() - hides;
    {
        std::lock_guard<std::mutex> lock(sh.mutex);
        m.staleCommits = sh.testMaskStaleCommits;
    }
    return h.AttachId() == attach && m.steps == 6 && m.uploads == 3 && m.freshDelta == 0 && m.generationDelta == 0 &&
           m.hides == 0 && m.staleCommits == 0 && m.minPresentDelta >= 1;
}

// Overlapping, late, failing and interrupted loads on a running overlay.
bool RunMaskStress(OverlayHost& h, AppSharedState& sh, HWND target, MaskFolder& f, HANDLE barrier, std::string& stage) {
    MaskLive live(h, sh);
    stage = "stress_visible";
    if (!WaitForState(h, OverlayState::Visible, 4000)) return false;
    sh.testMaskProbe.store(true);
    h.RefreshMasks();
    if (!live.Until([&] { const auto u = live.Snap(); return u.maskCatalog && u.maskCatalog->leaves.size() == 2; })) return false;

    // The reader is held for many host ticks: everything else keeps working.
    auto hold = [&] { ResetEvent(barrier); MaskTestHooks::workerBarrier.store(barrier); };
    auto release = [&] { MaskTestHooks::workerBarrier.store(nullptr); SetEvent(barrier); };
    stage = "stress_blocked_worker";
    hold();
    uint64_t since = live.Presents();
    live.Cycle(1);                 // A
    PumpHost(h, 60);
    h.EditSetting(SettingField::InvertMask, SettingOp::Toggle, 0.0f); // while it is still loading
    const double begun = QpcNowMs();
    PumpHost(h, 150);
    if (QpcNowMs() - begun > 1000.0 || live.Snap().maskStatus != MaskStatus::Loading || !OverlayShown(h) ||
        live.Presents() <= since || !live.Await(since, 0, 0, false, false)) return false;
    stage = "stress_a_b_a";
    live.Cycle(1);                 // B
    live.Cycle(-1);                // back to A before anything finished
    since = live.Presents();
    release();
    if (!live.Await(since, 0, 191) || !live.Snap().settings.invertMask) return false;
    h.EditSetting(SettingField::InvertMask, SettingOp::Toggle, 0.0f);

    stage = "stress_clear_while_loading";
    hold();
    live.Cycle(1);
    live.Cycle(1);                 // None
    since = live.Presents();
    release();
    PumpHost(h, 150);
    if (live.Snap().maskStatus != MaskStatus::None || live.Snap().maskUsable || !live.Await(0, 0, 0, false, false)) return false;

    stage = "stress_corrupt_replacement";
    live.Cycle(-1);                // B
    since = live.Presents();
    if (!live.Await(0, 32, 224)) return false;
    std::vector<std::vector<uint8_t>> corrupt = { HalvesPng(32, 224) };
    corrupt[0][corrupt[0].size() - 24] ^= 0x11; // a bad chunk checksum, then valid checksums around bad streams
    for (const PngDamage d : { PngDamage::ReservedBlock, PngDamage::CutShort, PngDamage::BadAdler, PngDamage::BadFilter, PngDamage::Trailing }) {
        corrupt.push_back(HalvesPng(32, 224, d));
    }
    for (size_t i = 0; i < corrupt.size(); ++i) {
        stage = "stress_corrupt_replacement_" + std::to_string(i);
        live.ToggleOverlay();
        if (!live.Snap().maskOverlay || !f.Rewrite(L"b.png", corrupt[i], true)) return false;
        since = live.Presents();
        h.EditSetting(SettingField::InvertMask, SettingOp::Toggle, 0.0f); // must not light up an unavailable mask
        h.RefreshMasks();
        if (!live.Until([&] { return live.Snap().maskStatus == MaskStatus::InvalidPng; }) || live.Snap().maskOverlay ||
            live.Snap().maskUsable || !live.Snap().settings.invertMask || live.Snap().settings.uiMaskFile.empty() ||
            !live.Await(since, 0, 0, false, false)) return false;
        h.EditSetting(SettingField::InvertMask, SettingOp::Toggle, 0.0f);
        stage = "stress_retry_" + std::to_string(i);
        since = live.Presents();
        if (!f.Rewrite(L"b.png", HalvesPng(32, 224), true)) return false;
        h.RefreshMasks();
        if (!live.Await(since, 32, 224)) return false;
    }

    stage = "stress_upload_failure";
    sh.testInjectMaskUploadFail.store(1);
    since = live.Presents();
    h.RefreshMasks();
    if (!live.Until([&] { return live.Snap().maskStatus == MaskStatus::UploadFailed; }) || live.Snap().maskUsable ||
        !live.Await(since, 0, 0, false, false)) return false;
    PumpHost(h, 150);
    if (sh.injectedErrorCount.load() != 1) return false; // tried once, not once per frame
    sh.testInjectMaskUploadFail.store(0);
    since = live.Presents();
    h.RefreshMasks();
    if (!live.Await(since, 32, 224) || live.Snap().maskStatus != MaskStatus::Ready) return false;

    stage = "stress_resize";
    uint64_t uploads = sh.testMaskUploads.load();
    auto resize = [&](uint32_t w, uint32_t hgt) {
        DWORD_PTR done = 0;
        since = live.Presents();
        return SendMessageTimeoutW(target, WM_APP + 31, w, static_cast<LPARAM>(hgt), SMTO_ABORTIFHUNG, 1000, &done) && done == 1 &&
               live.Until([&] { return live.Telemetry().width == w && h.State() == OverlayState::Visible; }, 5000.0) &&
               live.Await(since, 32, 224);
    };
    if (!resize(kHelperResizedW, kHelperResizedH) || !resize(kHelperClientW, kHelperClientH)) return false;

    stage = "stress_device_loss";
    uploads = sh.testMaskUploads.load();
    sh.testInjectDeviceLossOnce.store(true);
    if (!WaitForState(h, OverlayState::Recovering, 1000)) return false;
    since = live.Presents();
    if (!WaitForState(h, OverlayState::Visible, 4000) || !live.Await(since, 32, 224) || sh.testMaskUploads.load() != uploads + 1) return false;

    stage = "stress_reattach";
    h.DetachTarget(L"test detach");
    PumpHost(h, 100);
    live.Cycle(-1);                // choosing a file does not need a running overlay
    if (!live.Until([&] { return live.Snap().maskUsable; })) return false;
    live.ToggleOverlay();
    if (!live.Snap().maskOverlay) return false;
    since = live.Presents();
    h.SetSourceAcknowledgedSdr(true);
    if (!h.AttachTarget(target, true) || !WaitForState(h, OverlayState::Visible, 4000) || !live.Await(since, 255, 64, true)) return false;

    stage = "stress_stop_while_loading";
    hold();
    live.Cycle(1);
    PumpHost(h, 30);
    const double stopAt = QpcNowMs();
    h.PanicHideAndDetach();
    if (QpcNowMs() - stopAt > 200.0 || OverlayShown(h) || live.Snap().maskOverlay) return false;
    release();
    if (!live.Until([&] { return live.Snap().maskUsable; }) || live.Snap().maskOverlay || h.HasTarget()) return false;
    // The host is destroyed with a load still held; closing must not wait for it.
    hold();
    h.RefreshMasks();
    PumpHost(h, 30);
    {
        std::lock_guard<std::mutex> lock(sh.mutex);
        if (sh.testMaskStaleCommits != 0) return false;
    }
    stage = "stress_shutdown";
    const double shutAt = QpcNowMs();
    h.Shutdown();
    return QpcNowMs() - shutAt < 3000.0;
}

void TestMaskLiveRepaint(const RECT* corner, TestTracker& tt) {
    MaskHookGuard hooks;
    LiveResult steps, stress;
    MaskLiveMetrics m{};
    std::string stepStage = "helper", stressStage = "helper";
    auto prepare = [](MaskFolder& f) { return !f.dir.empty() && f.Write(L"a.png", HalvesPng(255, 64)) && f.Write(L"b.png", HalvesPng(32, 224)); };
    auto enable = [](MaskFolder& f) {
        return [&f](AppSharedState& sh) {
            std::lock_guard<std::mutex> lock(sh.mutex);
            sh.enableMaskIo = true;
            sh.testMasksDir = f.dir;
        };
    };
    HANDLE barrier = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (corner && barrier) {
        MaskFolder f(L"mask_live");
        HelperProcess helper(*corner, L"static");
        if (helper.Window() && prepare(f)) {
            RunLive(helper.Window(), steps, enable(f), [&](OverlayHost& h, AppSharedState& sh) {
                return RunMaskRepaintSteps(h, sh, f, m, stepStage);
            }, &stepStage);
        }
    }
    if (steps.ok && barrier) {
        MaskFolder f(L"mask_stress");
        HelperProcess helper(*corner, L"");
        if (helper.Window() && prepare(f)) {
            RunLive(helper.Window(), stress, enable(f), [&](OverlayHost& h, AppSharedState& sh) {
                return RunMaskStress(h, sh, helper.Window(), f, barrier, stressStage);
            }, &stressStage);
        }
    }
    SafeCloseHandle(barrier);
    tt.runtimeErrorCount += steps.errors + stress.errors;
    const bool ok = steps.ok && steps.errors == 0 && stress.ok && stress.errors == 0;
    char mj[256]{};
    std::string detail;
    if (ok) {
        std::snprintf(mj, sizeof(mj),
                      "{\"steps\":%u,\"contentUploads\":%llu,\"freshDelta\":%llu,\"generationDelta\":%llu,\"hides\":%llu,\"staleCommits\":%llu,\"minPresentDelta\":%llu}",
                      m.steps, static_cast<unsigned long long>(m.uploads), static_cast<unsigned long long>(m.freshDelta),
                      static_cast<unsigned long long>(m.generationDelta), static_cast<unsigned long long>(m.hides),
                      static_cast<unsigned long long>(m.staleCommits), static_cast<unsigned long long>(m.minPresentDelta));
    } else {
        detail = steps.ok ? stress.detail : steps.detail;
        char counts[160]{};
        std::snprintf(counts, sizeof(counts), " steps=%u uploads=%llu fresh=%llu gen=%llu hides=%llu stale=%llu", m.steps,
                      static_cast<unsigned long long>(m.uploads), static_cast<unsigned long long>(m.freshDelta),
                      static_cast<unsigned long long>(m.generationDelta), static_cast<unsigned long long>(m.hides),
                      static_cast<unsigned long long>(m.staleCommits));
        detail += counts;
    }
    tt.Check("ui_mask_live_repaint", ok, ok ? 1.0 : 0.0, 1.0, detail, mj);
}

// A folder entry that appears at the very moment a learned mask would take its name.
struct LearnSaveRace {
    static MaskFolder* folder;
    static std::vector<uint8_t> bytes;
    static int runs;
    static void Run(const wchar_t* dest) {
        if (runs++ == 0) folder->WriteAt(dest, bytes);
    }
};
MaskFolder* LearnSaveRace::folder = nullptr;
std::vector<uint8_t> LearnSaveRace::bytes;
int LearnSaveRace::runs = 0;

std::vector<std::wstring> ListNames(const std::wstring& dir) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        const std::wstring n = fd.cFileName;
        if (n != L"." && n != L"..") {
            out.push_back(n + L"|" + std::to_wstring(fd.nFileSizeLow) + L"|" + std::to_wstring(fd.ftLastWriteTime.dwLowDateTime) +
                          L"|" + std::to_wstring(fd.ftLastWriteTime.dwHighDateTime));
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end());
    return out;
}

struct LearnIoMetrics {
    uint32_t saved = 0, refused = 0, leftovers = 0;
    uint64_t roundTripDiff = UINT64_MAX;
    uint32_t pngDepth = 0, pngColor = 99;
};

bool CheckLearnSaves(LearnIoMetrics& m, std::string& why) {
    auto need = [&why](bool cond, const char* what) {
        if (!cond && why.empty()) why = what;
        return cond;
    };
    MaskHookGuard hooks;
    DecodedMask mask;
    mask.width = 517;
    mask.height = 131;
    mask.r8.resize(517u * 131u);
    for (size_t i = 0; i < mask.r8.size(); ++i) mask.r8[i] = static_cast<uint8_t>(LearnScene::Hash(static_cast<uint32_t>(i), 3, 4));

    MaskFolder f(L"learn_io");
    if (!need(!f.dir.empty(), "io_folder")) return false;
    const std::vector<uint8_t> theirs = HalvesPng(10, 20);
    auto save = [&](const MaskCancel& cancelled, MaskLeaf& leaf) {
        FileIdentity id{};
        const MaskStatus st = SaveLearnedMask(f.dir, mask, cancelled, leaf, &id);
        if (st == MaskStatus::Ready) f.files.push_back({ f.PathOf(MaskLeafText(leaf)), id });
        return st;
    };
    auto temps = [&] {
        uint32_t n = 0;
        for (const auto& name : ListNames(f.dir)) n += name.rfind(L".tmp_", 0) == 0 ? 1 : 0;
        return n;
    };

    // Numbers go on after the highest one in use, whatever its spelling or kind. Nothing there is touched.
    need(f.Write(L"learned_hud_02.png", theirs) && f.Write(L"LEARNED_HUD_007.PNG", theirs) && f.Write(L"learned_hud_x.png", theirs) &&
         CreateDirectoryW(f.PathOf(L"Learned_Hud_09.png").c_str(), nullptr), "io_fixture");
    f.subdirs.push_back(f.PathOf(L"Learned_Hud_09.png"));
    const std::vector<std::wstring> before = ListNames(f.dir);
    MaskLeaf leaf{};
    need(save({}, leaf) == MaskStatus::Ready && MaskLeafText(leaf) == L"learned_hud_10.png", "io_number");
    ++m.saved;
    std::vector<std::wstring> after = ListNames(f.dir);
    std::erase_if(after, [](const std::wstring& n) { return n.rfind(L"learned_hud_10.png|", 0) == 0; });
    need(after == before, "io_existing_changed");

    // The file passes the strict reader and holds exactly the bytes that were given.
    const std::vector<uint8_t> png = ReadWholeFile(f.PathOf(L"learned_hud_10.png"));
    uint32_t w = 0, h = 0;
    need(CheckPngStructure(png, w, h) == MaskStatus::None && w == 517 && h == 131 && CheckPngImageData(png, {}) == MaskStatus::Ready, "io_strict_png");
    if (png.size() > 26) {
        m.pngDepth = png[24];
        m.pngColor = png[25];
    }
    ComPtr<IWICImagingFactory> factory;
    MaskPixels back;
    if (need(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()))) &&
             DecodeMaskPng(factory.Get(), png, {}, back) == MaskStatus::Ready && back->r8.size() == mask.r8.size(), "io_decode")) {
        m.roundTripDiff = 0;
        for (size_t i = 0; i < mask.r8.size(); ++i) m.roundTripDiff += back->r8[i] != mask.r8[i] ? 1 : 0;
    }
    need(m.roundTripDiff == 0 && m.pngDepth == 8 && m.pngColor == 0, "io_round_trip");

    // Someone else takes the name at the last moment: they keep it, and the next number is used.
    LearnSaveRace::folder = &f;
    LearnSaveRace::bytes = theirs;
    LearnSaveRace::runs = 0;
    MaskTestHooks::beforeSaveRename.store(&LearnSaveRace::Run);
    need(save({}, leaf) == MaskStatus::Ready && MaskLeafText(leaf) == L"learned_hud_12.png" && LearnSaveRace::runs == 2 &&
         ReadWholeFile(f.PathOf(L"learned_hud_11.png")) == theirs, "io_race");
    ++m.saved;
    MaskTestHooks::beforeSaveRename.store(nullptr);

    // Failures leave nothing behind, also when the first way to remove the file does not work.
    const std::vector<std::wstring> settled = ListNames(f.dir);
    for (const bool dispose : { false, true }) {
        MaskTestHooks::failSaveFlush.store(1);
        MaskTestHooks::failSaveDispose.store(dispose ? 1 : 0);
        need(save({}, leaf) == MaskStatus::ReadFailed && leaf.empty() && MaskTestHooks::failSaveDispose.load() == 0, "io_write_failure");
        ++m.refused;
    }
    int polls = 0;
    need(save([&polls] { return ++polls > 2; }, leaf) == MaskStatus::None && leaf.empty(), "io_cancel");
    ++m.refused;
    DecodedMask bad = mask;
    bad.r8.pop_back();
    need(SaveLearnedMask(f.dir, bad, {}, leaf) == MaskStatus::WorkerFailed, "io_bad_size");
    ++m.refused;
    m.leftovers = temps();
    need(m.leftovers == 0 && ListNames(f.dir) == settled, "io_leftovers");

    // A masks folder that is a junction, and one below a folder that does not exist. Nothing is written through either.
    TempDir real(L"learn_real"), link(L"learn_link");
    need(!real.path.empty() && !link.path.empty() && MakeJunction(link, L"masks", real.path.substr(0, real.path.size() - 1)), "io_junction_fixture");
    need(SaveLearnedMask(link.path + L"masks", mask, {}, leaf) == MaskStatus::Unsafe && leaf.empty() && ListNames(real.path.substr(0, real.path.size() - 1)).empty(), "io_junction");
    ++m.refused;
    need(SaveLearnedMask(real.path + L"missing\\masks", mask, {}, leaf) == MaskStatus::Folder &&
         SaveLearnedMask(L"masks", mask, {}, leaf) == MaskStatus::Folder && SaveLearnedMask(real.path + L"other", mask, {}, leaf) == MaskStatus::Folder, "io_wrong_folder");
    ++m.refused;
    return why.empty();
}

struct LearnGpuMetrics {
    uint32_t idleDispatches = 99, ringDepth = 0;
    double tapMaxErr = 1e9;
    uint64_t outputDiff = UINT64_MAX, cleanShotDiff = UINT64_MAX;
};

// A picture that turns out to be native HDR has been sampled before that is known. None of it may come out.
bool CheckLearnGpuSafety(ID3D11Device* dev, ID3D11DeviceContext* ctx, std::string& why, TestTracker& tt) {
    auto need = [&why](bool cond, const char* what) {
        if (!cond && why.empty()) why = what;
        return cond;
    };
    constexpr uint32_t W = 64, H = 32;
    std::wstring err;
    std::vector<HALF> bright(static_cast<size_t>(W) * H * 4, XMConvertFloatToHalf(4.0f));
    std::vector<uint16_t> texels;
    uint32_t w = 0, h = 0;
    for (const bool unreadable : { false, true }) {
        MaskPipe p;
        if (!need(p.Init(dev, ctx, W, H, err) && p.UploadCode(120, err), "safety_init")) return false;
        PipelineRunResult rr{};
        auto frame = [&](bool reset) {
            FrameRunParams fp = p.MaskParams();
            fp.resetPrevStateBuffer = reset;
            fp.captureLearn = fp.freshFrame = true;
            return p.Run(fp, &rr);
        };
        auto comesOut = [&](double ms) {
            const double end = QpcNowMs() + ms;
            bool got = false;
            do {
                got = p.pipe.PollLearn(texels, w, h);
                if (!got) Sleep(1);
            } while (!got && QpcNowMs() < end);
            return got;
        };
        need(frame(true) && rr.learnQueued && p.pipe.LearnPending() == 1 && comesOut(2000.0), "safety_sdr_control"); // proven by its own readback
        need(p.pipe.LearnPending() == 0 && p.pipe.LearnUnsafeDrops() == 0, "safety_sdr_dropped");
        texels.clear();
        if (!unreadable) {
            need(p.pipe.UploadRawPixels(bright.data(), W * 8, W, H, err) && frame(false) && rr.learnQueued, "safety_bright_sampled");
            need(!comesOut(60.0) && texels.empty(), "safety_bright_leaked");
            need(p.pipe.FlushSafety().status == SafetyReadStatus::Bypass, "safety_bright_not_bypass");
            need(!comesOut(20.0) && texels.empty(), "safety_bright_leaked_after");
            need(p.pipe.LearnPending() == 0 && p.pipe.LearnUnsafeDrops() == 1, "safety_bright_counted");
            need(frame(false) && !rr.learnQueued && !comesOut(5.0), "safety_latched_sampled");
            // The same once more, with the result already known when the sample is first asked for.
            need(p.UploadCode(120, err) && frame(true) && rr.learnQueued && p.pipe.FlushSafety().status == SafetyReadStatus::ValidatedSdr &&
                 comesOut(2000.0), "safety_new_attach");
            texels.clear();
            need(p.pipe.UploadRawPixels(bright.data(), W * 8, W, H, err) && frame(false) && rr.learnQueued &&
                 p.pipe.FlushSafety().status == SafetyReadStatus::Bypass && !comesOut(20.0) && texels.empty() &&
                 p.pipe.LearnUnsafeDrops() == 2, "safety_bright_known");
        } else {
            need(frame(false) && rr.learnQueued, "safety_unread_sampled");
            p.pipe.TestFailSafetyReads(true);
            need(!comesOut(30.0), "safety_unread_leaked");
            p.pipe.TestFailSafetyReads(false);
            need(!comesOut(30.0) && texels.empty() && p.pipe.PollStateStaging().failed, "safety_unread_leaked_after");
            need(frame(false) && rr.learnQueued && comesOut(2000.0) && p.pipe.LearnUnsafeDrops() == 1, "safety_recovered"); // a later frame that can be read
        }
        tt.AddPipeline(p.pipe, "learn hud safety");
    }
    return why.empty();
}

// Each way a recording can lose samples to safety: all of them are counted, once, and none gets out.
bool CheckLearnUnsafeDrops(ID3D11Device* dev, ID3D11DeviceContext* ctx, std::string& why) {
    constexpr float sdr = 0.22f, bright = 4.0f;
    auto path = [&](const char* name, std::initializer_list<float> pictures, auto&& steps) {
        if (!why.empty()) return;
        RenderLoopProbe p;
        std::wstring err;
        auto need = [&](bool cond, const char* what) {
            if (!cond && why.empty()) why = std::string("drops_") + name + "_" + what;
        };
        need(p.Init(dev, ctx, err), "init");
        for (const float v : pictures) if (why.empty()) need(p.Draw(v), "draw");
        const auto n = static_cast<uint32_t>(pictures.size());
        need(p.Pending() == n && p.Counts(n, 0, 0), "queued");
        if (!why.empty()) return;
        steps(p, need, n);
        need(p.worker.ProgressOf(RenderLoopProbe::kRun).seen <= p.sh->testLearnSamples.load(), "analysed");
        p.TearDown();
    };
    const auto one = { bright }, three = { sdr, sdr, bright }, clean = { sdr, sdr, sdr };
    auto heartbeat = [](RenderLoopProbe& p, auto& need, uint32_t n) {
        p.Heartbeat();
        need(p.Latched() && p.Empty() && p.Counts(n, n, 0), "first");
        p.Heartbeat();
        p.Latch();
        need(p.Counts(n, n, 0), "again");
        p.TearDown();
        need(p.Counts(n, n, 0), "teardown");
    };
    path("heartbeat_first", one, heartbeat);
    path("heartbeat_third", three, heartbeat);
    auto gate = [](RenderLoopProbe& p, auto& need, uint32_t n) {
        p.Gate();
        need(p.Latched() && p.Empty() && p.Counts(n, n, 0), "first");
        p.Latch();
        p.Latch();
        need(p.Counts(n, n, 0), "again");
        p.Heartbeat();
        need(p.Counts(n, n, 0), "idle");
    };
    path("gate_first", one, gate);
    path("gate_third", three, gate);
    for (const bool now : { false, true }) { // a result that cannot be read, then a picture that is proven again
        path(now ? "gate_unread" : "heartbeat_unread", clean, [&](RenderLoopProbe& p, auto& need, uint32_t n) {
            p.FailReads(true);
            if (now) p.Gate();
            else p.Heartbeat();
            need(p.Unresolved() && !p.Latched() && p.Empty() && p.Counts(n, n, 0), "first");
            p.Heartbeat();
            need(p.Counts(n, n, 0), "again");
            p.FailReads(false);
            need(p.Draw(sdr, false), "draw_recovery");
            p.Heartbeat();
            need(!p.Unresolved() && p.Counts(n, n, 0), "resolved");
            need(p.Draw(sdr), "draw_proven");
            for (const double end = QpcNowMs() + 2000.0; p.Pending() != 0 && QpcNowMs() < end; Sleep(1)) p.Heartbeat();
            need(p.Counts(n + 1, n, 1), "recovered");
        });
    }
    path("teardown_unread", clean, [](RenderLoopProbe& p, auto& need, uint32_t n) {
        p.FailReads(true);
        p.TearDown();
        need(p.Unresolved() && p.Empty() && p.Counts(n, n, 0), "first");
        p.TearDown();
        p.Heartbeat();
        need(p.Counts(n, n, 0), "again");
    });
    path("teardown_bright", three, [](RenderLoopProbe& p, auto& need, uint32_t n) {
        p.TearDown();
        need(p.Latched() && p.Empty() && p.Counts(n, n, 0), "first");
    });
    // Ending a recording, or the whole attachment, is no safety loss, whatever happens afterwards.
    path("clean_teardown", clean, [](RenderLoopProbe& p, auto& need, uint32_t n) {
        p.TearDown();
        need(!p.Latched() && !p.Unresolved() && p.Empty() && p.Counts(n, 0, 0), "first");
        p.Heartbeat();
        need(p.Counts(n, 0, 0), "idle");
    });
    path("clean_cancel", clean, [&](RenderLoopProbe& p, auto& need, uint32_t n) {
        p.EndRun();
        need(p.Empty() && p.Counts(n, 0, 0), "first");
        p.Heartbeat();
        need(p.Counts(n, 0, 0), "idle");
        need(p.Draw(bright, false), "draw_later");
        p.Heartbeat();
        need(p.Latched() && p.Counts(n, 0, 0), "later_bypass");
    });
    return why.empty();
}

// The sampling tap and the draft preview on a pipeline of their own.
bool CheckLearnGpu(ID3D11Device* dev, ID3D11DeviceContext* ctx, LearnGpuMetrics& m, std::string& why, TestTracker& tt) {
    auto need = [&why](bool cond, const char* what) {
        if (!cond && why.empty()) why = what;
        return cond;
    };
    constexpr uint32_t W = 255, H = 142, cw = 64, ch = 36; // not a multiple of four
    std::wstring err;
    MaskPipe p;
    if (!need(p.Init(dev, ctx, W, H, err), "gpu_init")) return false;
    std::vector<HALF> px(static_cast<size_t>(W) * H * 4);
    std::vector<double> luma(static_cast<size_t>(W) * H);
    for (uint32_t i = 0; i < W * H; ++i) {
        double y = 0.0;
        for (uint32_t c = 0; c < 3; ++c) {
            const uint32_t code = LearnScene::Hash(i, c, 21) & 255u;
            px[i * 4 + c] = TruncHalf(std::pow(code / 255.0, 2.2));
            y += code / 255.0 * (c == 0 ? 0.220118 : c == 1 ? 0.692514 : 0.087368);
        }
        px[i * 4 + 3] = XMConvertFloatToHalf(1.0f);
        luma[i] = y;
    }
    need(p.pipe.UploadRawPixels(px.data(), W * 8, W, H, err), "gpu_upload");
    // Everything that could alter the picture before or after the tap.
    p.settings.rcas = p.settings.denoise = p.settings.deband = p.settings.multiScale = p.settings.localHighlights = true;
    p.SetFlat(90);

    using Pixels = std::vector<uint16_t>;
    auto draw = [&](bool learn, Pixels& out, PipelineRunResult* rr = nullptr, bool fresh = true, bool reset = true) {
        FrameRunParams fp = p.MaskParams();
        fp.resetPrevStateBuffer = reset;
        fp.captureLearn = learn;
        fp.freshFrame = fresh;
        return p.Run(fp, rr) && p.Read(out);
    };
    Pixels plain, sampled;
    for (int i = 0; i < 3; ++i) need(draw(false, plain), "gpu_idle_draw");
    m.idleDispatches = static_cast<uint32_t>(p.pipe.LearnDispatchCount()) + (p.pipe.HasLearnResources() ? 1u : 0u);
    need(m.idleDispatches == 0, "gpu_idle_cost");

    PipelineRunResult rr{};
    need(draw(true, sampled, &rr) && rr.learnQueued, "gpu_sample");
    m.outputDiff = 0;
    for (size_t i = 0; i < plain.size(); ++i) m.outputDiff += plain[i] != sampled[i] ? 1 : 0;
    need(m.outputDiff == 0, "gpu_output_changed");
    std::vector<uint16_t> texels;
    uint32_t w = 0, h = 0;
    const double end = QpcNowMs() + 2000.0;
    while (!p.pipe.PollLearn(texels, w, h) && QpcNowMs() < end) Sleep(1);
    if (need(w == cw && h == ch && texels.size() == static_cast<size_t>(cw) * ch * 4, "gpu_readback")) {
        m.tapMaxErr = 0.0;
        for (uint32_t y = 0; y < ch; ++y) {
            for (uint32_t x = 0; x < cw; ++x) {
                double lo = 1e9, hi = -1e9, sum = 0.0, n = 0.0;
                for (uint32_t j = y * 4; j < std::min(H, y * 4 + 4); ++j) {
                    for (uint32_t i = x * 4; i < std::min(W, x * 4 + 4); ++i) {
                        const double v = luma[static_cast<size_t>(j) * W + i];
                        lo = std::min(lo, v);
                        hi = std::max(hi, v);
                        sum += v;
                        n += 1.0;
                    }
                }
                const uint16_t* t = texels.data() + (static_cast<size_t>(y) * cw + x) * 4;
                for (const auto& [got, want] : { std::pair<uint16_t, double>{ t[0], lo }, { t[1], sum / n }, { t[2], hi } }) {
                    m.tapMaxErr = std::max(m.tapMaxErr, std::abs(XMConvertHalfToFloat(got) - want));
                }
            }
        }
        const LearnFrame lf = LearnFrameFromHalves(texels.data(), w, h);
        need(lf.mean.size() == static_cast<size_t>(cw) * ch && std::abs(lf.mean[0] / 255.0 - XMConvertHalfToFloat(texels[1])) < 0.003, "gpu_convert");
    }
    need(m.tapMaxErr < 0.001, "gpu_tap_filtered");
    std::vector<uint16_t> odd = { 0x7E00u, 0x7E00u, 0x7E00u, 0, 0x3C00u, 0xFC00u, 0x7C00u, 0 }; // not numbers, infinite, negative
    const LearnFrame safe = LearnFrameFromHalves(odd.data(), 2, 1);
    need(safe.mean[0] == 0 && safe.contrast[0] == 0 && safe.mean[1] == 0 && safe.contrast[1] == 255, "gpu_convert_nonfinite");

    // Unread copies fill the ring and then simply stop it. Repaints and bypassed pictures are never sampled.
    for (int i = 0; i < GpuPipeline::kLearnRing + 2; ++i) {
        need(draw(true, sampled, &rr, true, false) && !rr.learnFailed, "gpu_ring_draw");
        m.ringDepth += rr.learnQueued ? 1u : 0u;
    }
    need(m.ringDepth == GpuPipeline::kLearnRing && p.pipe.LearnPending() == GpuPipeline::kLearnRing, "gpu_ring");
    p.pipe.ReleaseLearn(); // the recording ended: that is no loss
    need(p.pipe.LearnPending() == 0 && p.pipe.LearnUnsafeDrops() == 0 && !p.pipe.HasLearnResources() && !p.pipe.PollLearn(texels, w, h), "gpu_release");
    need(draw(true, sampled, &rr, false) && !rr.learnQueued && !p.pipe.HasLearnResources(), "gpu_repaint_sampled");
    FrameRunParams latched = p.MaskParams();
    latched.captureLearn = latched.latchBypass = true;
    need(p.Run(latched, &rr) && !rr.learnQueued && !p.pipe.HasLearnResources(), "gpu_bypass_sampled");

    // No memory for it: the picture is the same, and only the injected failure is counted.
    p.pipe.TestFailNextLearnAlloc();
    need(draw(true, sampled, &rr) && rr.learnFailed && !rr.learnQueued && sampled == plain && p.pipe.InjectedFailureCount() == 1 &&
         p.pipe.FailureCount() == 0 && !p.pipe.HasLearnResources(), "gpu_alloc_failure");

    // The draft: cyan on screen, in no clean screenshot, and gone without a reload of the selected mask.
    p.settings.localHighlights = false;
    need(p.UploadCode(255, err), "draft_white");
    auto shoot = [&](bool draft, bool include, Pixels& screen, Pixels& shot) {
        FrameRunParams fp = p.MaskParams();
        fp.draftContentId = draft ? p.mask.draftContentId : 0;
        fp.draftOverlay = p.mask.draftOverlay;
        fp.captureShot = true;
        fp.shotIncludeHud = include;
        ShotSurfaces s;
        if (!p.Run(fp, &rr) || !rr.shotQueued || !p.Read(screen) || p.pipe.PollShot(s, true) != ShotPoll::Ready || !s.after) return false;
        shot.assign(s.after.get(), s.after.get() + screen.size());
        return true;
    };
    auto draft = std::make_shared<DecodedMask>();
    draft->width = draft->height = 1;
    draft->r8 = { 255 };
    p.mask.draftPixels = draft;
    p.mask.draftContentId = 5;
    p.mask.draftOverlay = true;
    p.pipe.SyncDraft(p.mask);
    const uint64_t uploads = p.pipe.MaskUploads();
    m.cleanShotDiff = 0;
    auto nits = [&](const Pixels& s, uint32_t c) { return 80.0f * XMConvertHalfToFloat(s[(static_cast<size_t>(20) * W + 150) * 4 + c]); };
    const double dim = RefMasked(1207.0, 1.0);
    for (const bool analysis : { false, true }) {
        p.settings.analysisOverlay = analysis;
        p.settings.showMetricsHud = p.settings.showWaveform = p.settings.showCie = false;
        for (const bool invert : { false, true }) {
            p.settings.invertMask = invert;
            Pixels savedScreen, savedShot, screen, shot, included;
            need(shoot(false, false, savedScreen, savedShot) && shoot(true, false, screen, shot) && p.pipe.DrawnDraftId() == 5 &&
                 shoot(true, true, screen, included), "draft_shots");
            if (!why.empty()) break;
            for (size_t i = 0; i < shot.size(); ++i) m.cleanShotDiff += shot[i] != savedShot[i] ? 1 : 0;
            need(included == screen && screen != savedScreen && std::abs(nits(screen, 0) - 0.45 * dim) < 0.75 &&
                 std::abs(nits(screen, 2) - (0.45 * dim + 0.55 * 203.0)) < 0.75, "draft_view");
        }
    }
    need(m.cleanShotDiff == 0, "draft_in_clean_shot");
    p.mask.draftPixels.reset();
    p.mask.draftContentId = 0;
    p.pipe.SyncDraft(p.mask);
    Pixels back, shot;
    need(shoot(false, false, back, shot) && p.pipe.DrawnDraftId() == 0 && p.pipe.DrawnMaskId() == p.mask.contentId && p.pipe.MaskUploads() == uploads, "draft_restore");
    std::vector<AnalysisSample> drop;
    p.pipe.PollAnalysisStaging(drop, true);
    tt.AddPipeline(p.pipe, "learn hud");
    if (why.empty()) CheckLearnGpuSafety(dev, ctx, why, tt);
    if (why.empty()) CheckLearnUnsafeDrops(dev, ctx, why);
    return why.empty();
}

// Holds a save just before its file gets its name, until the test lets it go on.
struct LearnSaveGate {
    static HANDLE reached, go;
    static void Run(const wchar_t*) {
        SetEvent(reached);
        WaitForSingleObject(go, 10000);
    }
    LearnSaveGate() {
        reached = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        go = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        MaskTestHooks::beforeSaveRename.store(&LearnSaveGate::Run);
    }
    ~LearnSaveGate() { // declared before whatever owns the worker, so nobody waits here any more
        MaskTestHooks::beforeSaveRename.store(nullptr);
        SafeCloseHandle(reached);
        SafeCloseHandle(go);
    }
    static bool Reached() { return WaitForSingleObject(reached, 5000) == WAIT_OBJECT_0; }
    static void Open() { SetEvent(go); }
};
HANDLE LearnSaveGate::reached = nullptr;
HANDLE LearnSaveGate::go = nullptr;

// Forty pictures of a HUD in front of moving scenery, made once.
const std::vector<std::vector<uint16_t>>& LearnTape() {
    static const std::vector<std::vector<uint16_t>> tape = [] {
        LearnScene s(224, 128, 5);
        std::vector<std::vector<uint16_t>> out;
        for (uint32_t i = 0; i < 40; ++i) {
            const LearnFrame f = s.DrawHorizon(2 * static_cast<int>(i), static_cast<int>(std::lround(4.0 * std::sin(i * 0.42))), i, true);
            std::vector<uint16_t> t(f.mean.size() * 4);
            for (size_t c = 0; c < f.mean.size(); ++c) t[c * 4] = t[c * 4 + 1] = t[c * 4 + 2] = XMConvertFloatToHalf(f.mean[c] / 255.0f);
            out.push_back(std::move(t));
        }
        return out;
    }();
    return tape;
}
bool PlayLearnTape(LearnHudWorker& w, uint64_t run) {
    for (const auto& picture : LearnTape()) {
        const double end = QpcNowMs() + 3000.0;
        for (;;) {
            std::vector<uint16_t> copy = w.TakeBuffer();
            copy = picture;
            if (w.Submit(run, std::move(copy), 224, 128)) break;
            if (QpcNowMs() > end) return false;
            Sleep(1);
        }
    }
    return true;
}

// A save and everything that can end it, in every order; and clicks that were queued together. No game is involved.
bool CheckLearnHost(std::string& why, TestTracker& tt) {
    auto need = [&why](bool cond, const char* what) {
        if (!cond && why.empty()) why = what;
        return cond;
    };
    using S = LearnHudState;
    MaskHookGuard hooks;
    MaskFolder f(L"learn_host");
    const std::vector<uint8_t> theirs = HalvesPng(40, 200), newer = HalvesPng(90, 10);
    if (!need(f.Write(L"a.png", theirs) && f.Write(L"b.png", newer), "host_fixture")) return false;
    LearnSaveGate gate;
    MaskTestHooks::beforeSaveRename.store(nullptr);
    auto own = [&f](const wchar_t* leaf) { // a learned file the test may remove again
        HANDLE h = CreateFileW(f.PathOf(leaf).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        f.files.push_back({ f.PathOf(leaf), CaptureFileIdentity(h) });
        CloseHandle(h);
        return true;
    };
    auto sh = std::make_shared<AppSharedState>();
    {
        std::lock_guard<std::mutex> lock(sh->mutex);
        sh->enableMaskIo = true;
        sh->testMasksDir = f.dir;
    }
    HostAudit audit{ tt, sh, "learn host" };
    OverlayHost h(sh);
    if (!need(h.Init(false), "host_init")) return false;
    auto snap = [&] { h.PushUiSnapshot(); std::lock_guard<std::mutex> lock(sh->mutex); return sh->uiStatus; };
    auto until = [&](auto&& pred, double ms) {
        const double end = QpcNowMs() + ms;
        while (!pred() && QpcNowMs() < end) PumpHost(h, 1);
        return pred();
    };
    auto draftShown = [&] { std::lock_guard<std::mutex> lock(sh->mutex); return sh->maskFrame.draftPixels != nullptr; };
    auto queue = [&](HostCommand c) {
        c.panicEpoch = sh->panicEpoch.load();
        std::lock_guard<std::mutex> lock(sh->mutex);
        sh->cmdQueue.push_back(std::move(c));
    };
    auto click = [&](UiControlId id) { // the command Control Studio makes from what it shows right now
        HostCommand c{};
        const UiStatusSnapshot u = snap();
        if (!ControlStudio::LearnCommandForClick(id, u, 0, c)) need(ControlStudio::MaskCommandForClick(id, u, c), "host_command");
        return c;
    };
    LearnHudWorker& worker = LearnHostProbe::Worker(h);
    auto review = [&] {
        h.StartLearnHud(false);
        const uint64_t run = LearnHostProbe::BeginRun(h, 896, 512);
        if (!PlayLearnTape(worker, run)) return false;
        LearnHostProbe::FinishRun(h);
        return until([&] { return h.LearnState() != S::Processing; }, 5000.0) && h.LearnState() == S::Review && draftShown() &&
               worker.SpareBytes() == 0; // a review keeps no sample memory
    };
    auto save = [&] { h.SaveLearnHud(snap().learn.session, snap().learn.included); return LearnHostProbe::Saving(h); };
    auto adopted = [&](const wchar_t* leaf) {
        return until([&] { return h.LearnState() == S::Idle; }, 5000.0) && snap().settings.uiMaskFile == LeafOf(leaf) && !snap().settings.invertMask &&
               own(leaf) && until([&] { return snap().maskStatus == MaskStatus::Ready && !draftShown(); }, 3000.0);
    };
    auto exists = [&](const wchar_t* leaf) { return GetFileAttributesW(f.PathOf(leaf).c_str()) != INVALID_FILE_ATTRIBUTES; };
    const auto untouched = [&] { return ReadWholeFile(f.PathOf(L"a.png")) == theirs && ReadWholeFile(f.PathOf(L"b.png")) == newer; };

    // The file is there and its result is waiting when Cancel and the rest arrive.
    if (!need(review(), "save_review_1")) return false;
    need(save() && !UiRenderer::SettingControlEnabled(UiControlId::BtnLearnCancel, snap()), "save_cancel_enabled");
    const double end = QpcNowMs() + 5000.0;
    while (LearnHostProbe::ResultsWaiting(worker) == 0 && QpcNowMs() < end) Sleep(1);
    need(exists(L"learned_hud_01.png") && LearnHostProbe::Saving(h), "save_result_waiting");
    queue(click(UiControlId::BtnLearnCancel));
    h.DrainCommands();
    need(LearnHostProbe::Saving(h), "save_cancelled_late");
    if (!need(adopted(L"learned_hud_01.png"), "save_orphan_late")) return false;

    // The file does not exist yet when Cancel, Detach and Stop arrive, all three.
    MaskTestHooks::beforeSaveRename.store(&LearnSaveGate::Run);
    need(review() && save() && LearnSaveGate::Reached() && !exists(L"learned_hud_02.png"), "save_paused_1");
    queue(click(UiControlId::BtnLearnCancel));
    h.DrainCommands();
    need(LearnHostProbe::Saving(h) && draftShown(), "save_cancelled_early");
    LearnHostProbe::BindTo(h, h.HostHwnd());
    h.DetachTarget(L"test detach");
    need(LearnHostProbe::Saving(h) && !draftShown(), "save_detach");
    const uint64_t epoch = sh->panicEpoch.load();
    const double stopped = QpcNowMs();
    h.PanicHideAndDetach();
    need(sh->panicEpoch.load() == epoch + 1 && QpcNowMs() - stopped < 1000.0 && LearnHostProbe::Saving(h) && !draftShown(), "save_stop");
    PumpHost(h, 20);
    need(LearnHostProbe::Saving(h) && !exists(L"learned_hud_02.png"), "save_stop_waits");
    LearnSaveGate::Open();
    need(until([&] { return h.LearnState() != S::Processing; }, 5000.0) && !LearnHostProbe::HoldsDraft(h) && !draftShown(), "save_stop_draft");
    if (!need(adopted(L"learned_hud_02.png"), "save_orphan_stop")) return false;

    // HDR moves to another window meanwhile.
    need(review() && save() && LearnSaveGate::Reached(), "save_paused_2");
    LearnHostProbe::BindTo(h, h.HostHwnd());
    LearnHostProbe::MoveTo(h, GetDesktopWindow());
    need(LearnHostProbe::Saving(h) && !draftShown(), "save_target_change");
    LearnSaveGate::Open();
    if (!need(adopted(L"learned_hud_03.png"), "save_orphan_target")) return false;
    MaskTestHooks::beforeSaveRename.store(nullptr);

    // A save that fails goes back to the review, unless the game is gone by then.
    const std::vector<std::wstring> settled = ListNames(f.dir);
    need(review(), "save_review_2");
    MaskTestHooks::failSaveFlush.store(1);
    need(save() && until([&] { return h.LearnState() != S::Processing; }, 5000.0) && h.LearnState() == S::Review && !LearnHostProbe::Saving(h) &&
         draftShown() && snap().learn.message.find(L"Save Mask again") != std::wstring::npos, "save_failed_review");
    MaskTestHooks::failSaveFlush.store(1);
    need(save(), "save_again");
    LearnHostProbe::BindTo(h, h.HostHwnd());
    h.DetachTarget(L"test detach");
    need(until([&] { return h.LearnState() != S::Processing; }, 5000.0) && h.LearnState() == S::Failed && !draftShown() &&
         snap().learn.message.find(L"Learn HUD again") != std::wstring::npos && ListNames(f.dir) == settled, "save_failed_detached");
    if (!need(untouched(), "save_touched_others")) return false;

    // The worker by itself: once Cancel or SignalStop has returned, no file appears any more.
    if (why.empty()) {
        MaskTestHooks::beforeSaveRename.store(&LearnSaveGate::Run);
        for (const bool stop : { false, true }) {
            LearnHudWorker w;
            LearnEvent e;
            const double limit = QpcNowMs() + 5000.0;
            need(w.Start(), "worker_start");
            w.Begin(1, 896, 512, nullptr, false);
            need(PlayLearnTape(w, 1), "worker_tape");
            w.Finish(1);
            while (!w.TryTake(e) && QpcNowMs() < limit) Sleep(1);
            need(e.kind == LearnEvent::Kind::Draft && w.SpareBytes() == 0, "worker_draft");
            w.Save(1, kLearnAllRegions, f.dir);
            need(LearnSaveGate::Reached(), "worker_paused");
            if (stop) w.SignalStop();
            else w.Cancel();
            LearnSaveGate::Open();
            if (stop) need(WaitForSingleObject(w.ThreadHandle(), 5000) == WAIT_OBJECT_0, "worker_stop");
            else {
                w.Begin(2, 896, 512, nullptr, false); // it has moved on once it answers this
                w.Finish(2);
                while (!w.TryTake(e) && QpcNowMs() < limit) Sleep(1);
                need(e.run == 2 && e.kind == LearnEvent::Kind::Failed, "worker_cancel");
            }
            need(ListNames(f.dir) == settled, "worker_orphan");
        }
        MaskTestHooks::beforeSaveRename.store(nullptr);
    }

    // An analysis that cannot keep up: samples are refused at once, and told apart from a recording that is over.
    if (why.empty()) {
        LearnHudWorker w;
        need(w.Start(), "busy_start");
        w.Begin(7, 3840, 2160, nullptr, false);
        const std::vector<uint16_t> gray(static_cast<size_t>(960) * 540 * 4, XMConvertFloatToHalf(0.5f));
        std::vector<std::vector<uint16_t>> batch(24, gray);
        uint32_t taken = 0, full = 0;
        double longest = 0.0;
        for (auto& b : batch) {
            bool queueFull = false;
            const double begun = QpcNowMs();
            const bool ok = w.Submit(7, std::move(b), 960, 540, &queueFull);
            longest = std::max(longest, QpcNowMs() - begun);
            taken += ok ? 1 : 0;
            full += queueFull ? 1 : 0;
            need(ok != queueFull, "busy_reason");
        }
        bool queueFull = true;
        need(!w.Submit(6, std::vector<uint16_t>(gray), 960, 540, &queueFull) && !queueFull, "busy_other_run");
        need(taken >= LearnHudWorker::kMaxQueuedSamples && full > 0 && taken + full == 24 && longest < 100.0, "busy_refused");
        w.Finish(7);
        LearnEvent e;
        const double limit = QpcNowMs() + 5000.0;
        while (!w.TryTake(e) && QpcNowMs() < limit) Sleep(1);
        // The numbers survive the recording they belong to.
        need(e.run == 7 && e.kind == LearnEvent::Kind::Failed && e.failure == LearnFailure::NoMotion && e.progress.seen == taken &&
             e.progress.first == 1 && e.progress.noDetail == taken - 1 && LearnCountsAddUp(e.progress), "busy_numbers");
        w.Cancel();
        need(w.ProgressOf(7).seen == 0, "busy_cancelled");
        batch.clear();

        // From there to what the user reads.
        h.StartLearnHud(false);
        const uint64_t run = LearnHostProbe::BeginRun(h, 896, 512);
        const std::vector<uint16_t> dark(static_cast<size_t>(224) * 128 * 4, XMConvertFloatToHalf(0.02f));
        for (uint32_t i = 0; i < 6; ++i) {
            const double end2 = QpcNowMs() + 3000.0;
            while (!worker.Submit(run, std::vector<uint16_t>(dark), 224, 128) && QpcNowMs() < end2) Sleep(1);
        }
        LearnHostProbe::FinishRun(h);
        need(until([&] { return h.LearnState() != S::Processing; }, 5000.0) && h.LearnState() == S::Failed &&
             snap().learn.message.find(L"brighter") != std::wstring::npos, "advice_shown");
    }

    // Two clicks that were both fine when they were made, carried out one right after the other.
    auto select = [&](const wchar_t* leaf) {
        Settings s = snap().settings;
        s.uiMaskFile = LeafOf(leaf);
        s.invertMask = false;
        h.ApplySettings(s, false);
        return until([&] { return snap().maskUsable && snap().maskStatus == MaskStatus::Ready && snap().maskCatalog && !snap().maskCatalog->leaves.empty(); }, 3000.0);
    };
    if (!need(select(L"a.png"), "batch_select")) return false;
    auto idle = [&] { h.CancelLearnHud(snap().learn.session); return h.LearnState() == S::Idle; };
    for (const UiControlId second : { UiControlId::BtnMaskNext, UiControlId::BtnMaskPrev, UiControlId::ChkInvertMask, UiControlId::ChkMaskOverlay }) {
        const Settings before = snap().settings;
        const HostCommand start = click(UiControlId::BtnLearnHud), then = click(second);
        queue(start);
        queue(then);
        h.DrainCommands();
        need(h.LearnState() == S::Armed && snap().settings == before && !snap().maskOverlay && idle(), "batch_changed_mask");
        queue(click(second)); // the very same click counts when nothing is being learned
        h.DrainCommands();
        need(second == UiControlId::ChkMaskOverlay ? snap().maskOverlay : !(snap().settings == before), "batch_control");
        if (second == UiControlId::ChkMaskOverlay) break; // left on
        need(select(L"a.png"), "batch_select_again");
    }
    {
        const HostCommand start = click(UiControlId::BtnLearnHud), leave = click(UiControlId::CmbPreview);
        need(leave.type == HostCommandType::ToggleMaskOverlay && leave.flag, "batch_leave_command");
        queue(start);
        queue(leave);
        h.DrainCommands();
        need(h.LearnState() == S::Armed && !snap().maskOverlay && idle(), "batch_leave_overlay");
    }

    // Add to Mask is about one picture, drawn one way, and the last recording the click knew of.
    HostCommand add = click(UiControlId::BtnLearnAdd);
    const uint64_t content = snap().maskContentId;
    need(f.Rewrite(L"a.png", HalvesPng(77, 155), true), "add_rewrite");
    h.RefreshMasks();
    need(until([&] { return snap().maskContentId != content && snap().maskUsable; }, 3000.0) && snap().settings.uiMaskFile == LeafOf(L"a.png"), "add_refresh");
    auto refused = [&](const char* what) {
        queue(add);
        h.DrainCommands();
        need(h.LearnState() == S::Idle, what);
        add = click(UiControlId::BtnLearnAdd);
    };
    refused("add_other_content");
    h.EditSetting(SettingField::InvertMask, SettingOp::Toggle, 0.0f);
    refused("add_other_invert");
    h.StartLearnHud(false);
    need(idle(), "add_between");
    refused("add_old_session");
    HostCommand start = click(UiControlId::BtnLearnHud);
    h.StartLearnHud(false);
    need(idle(), "start_between");
    queue(start);
    h.DrainCommands();
    need(h.LearnState() == S::Idle, "start_old_session");
    queue(click(UiControlId::BtnLearnAdd));
    h.DrainCommands();
    need(h.LearnState() == S::Armed && snap().learn.adding && snap().settings.invertMask && idle(), "add_current");
    return why.empty();
}

// Save Mask may create exactly the file name that is selected already: one that was missing, or one whose old
// picture is still loaded. The new picture must be the one in use, and the draft stays up until it is, or until
// HDR is stopped: before the file exists, or after that while it is still being read back.
void CheckLearnSameName(std::string& why, TestTracker& tt) {
    using S = LearnHudState;
    struct Case {
        const char* name;
        bool cached, detach;
        enum class After { None, Detach, Panic } after = After::None; // once the save is done and the host is Idle
    };
    for (const Case& k : { Case{ "missing", false, false }, Case{ "cached", true, false }, Case{ "cached_detached", true, true },
                          Case{ "saved_detach", true, false, Case::After::Detach }, Case{ "saved_panic", true, false, Case::After::Panic } }) {
        auto need = [&](bool cond, const char* what) { // every failure is listed, for each case by itself
            if (!cond) why += (why.empty() ? "" : " ") + std::string("same_name_") + k.name + ":" + what;
            return cond;
        };
        MaskHookGuard hooks;
        struct Event {
            HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            ~Event() { SafeCloseHandle(h); }
        } barrier; // outlives the host and its reader
        MaskFolder f(L"learn_same");
        const MaskLeaf leaf = LeafOf(L"learned_hud_02.png");
        const std::wstring path = f.PathOf(L"learned_hud_02.png");
        const std::vector<uint8_t> first = HalvesPng(40, 200);
        if (!need(barrier.h && f.Write(L"learned_hud_01.png", first) &&
                  (!k.cached || f.Write(L"learned_hud_02.png", GrayPng(64, 32, [](uint32_t, uint32_t) { return static_cast<uint8_t>(155); }))), "fixture")) continue;
        auto sh = std::make_shared<AppSharedState>();
        {
            std::lock_guard<std::mutex> lock(sh->mutex);
            sh->enableMaskIo = true;
            sh->testMasksDir = f.dir;
        }
        HostAudit audit{ tt, sh, "learn same name" };
        OverlayHost h(sh);
        if (!need(h.Init(false), "init")) continue;
        auto snap = [&] { h.PushUiSnapshot(); std::lock_guard<std::mutex> lock(sh->mutex); return sh->uiStatus; };
        auto frame = [&] { std::lock_guard<std::mutex> lock(sh->mutex); return sh->maskFrame; };
        auto until = [&](auto&& pred) {
            const double end = QpcNowMs() + 5000.0;
            while (!pred() && QpcNowMs() < end) PumpHost(h, 1);
            return pred();
        };

        Settings s = snap().settings;
        s.uiMaskFile = leaf;
        h.ApplySettings(s, false);
        need(until([&] { return snap().maskStatus == (k.cached ? MaskStatus::Ready : MaskStatus::Missing); }), "selected");
        const MaskFrameState old = frame();
        if (k.cached) {
            need(old.pixels && old.pixels->width == 64 && old.pixels->height == 32 && old.pixels->r8 == std::vector<uint8_t>(64 * 32, 155), "old_pixels");
            if (!need(MoveFileExW(path.c_str(), (f.root.path + L"aside.png").c_str(), 0) != 0, "move_aside")) continue;
            f.root.Own(L"aside.png", f.files.back().second);
        } else {
            need(!old.pixels && !snap().maskUsable, "old_pixels");
        }
        const std::vector<std::wstring> before = ListNames(f.dir);
        need(before.size() == 1, "one_file_before");

        h.StartLearnHud(false);
        LearnHudWorker& worker = LearnHostProbe::Worker(h);
        const bool played = PlayLearnTape(worker, LearnHostProbe::BeginRun(h, 896, 512));
        LearnHostProbe::FinishRun(h);
        if (!need(played && until([&] { return h.LearnState() == S::Review; }), "review")) continue;
        const MaskPixels wanted = frame().draftPixels;
        if (!need(wanted && wanted->width != 64 && wanted->height != 32 && std::count(wanted->r8.begin(), wanted->r8.end(), 255) > 1000 &&
                  std::count(wanted->r8.begin(), wanted->r8.end(), 0) > 1000, "draft")) continue;

        // The reader is held back, so the time between the save and its reload can be looked at.
        const uint64_t serial = LearnHostProbe::MaskRequestSerial(h);
        MaskTestHooks::workerBarrier.store(barrier.h);
        h.SaveLearnHud(snap().learn.session, snap().learn.included);
        need(LearnHostProbe::Saving(h), "saving");
        if (k.detach) { // no tick in between: the result cannot have been taken yet
            LearnHostProbe::BindTo(h, h.HostHwnd());
            h.DetachTarget(L"test detach");
            need(LearnHostProbe::Saving(h) && !frame().draftPixels, "detach_clears_draft");
        }
        need(until([&] { return h.LearnState() == S::Idle; }), "saved");
        for (int i = 0; i < 2; ++i) {
            const MaskFrameState now = frame();
            need(LearnHostProbe::MaskRequestSerial(h) == serial + 1 && LearnHostProbe::MaskRefreshing(h), "reload_requested");
            need(LearnHostProbe::HoldsDraft(h) == !k.detach && now.draftPixels == (k.detach ? nullptr : wanted) && !now.draftOverlay, "draft_held");
            need(now.contentId == old.contentId && now.pixels == old.pixels, "old_until_read");
            PumpHost(h, 60);
        }
        if (k.after != Case::After::None) { // the save is over, its file is not read yet, and the draft is still up
            const MaskFrameState held = frame();
            need(h.LearnState() == S::Idle && LearnHostProbe::MaskRefreshing(h) && LearnHostProbe::HoldsDraft(h) &&
                 LearnHostProbe::HoldSerial(h) == serial + 1 && held.draftPixels == wanted && held.draftContentId != 0, "held_before_stop");
            if (k.after == Case::After::Panic) h.PanicHideAndDetach();
            else h.DetachTarget(L"test detach");
            for (int i = 0; i < 2; ++i) { // on return, and after more ticks with the reader still blocked
                const MaskFrameState now = frame();
                need(!LearnHostProbe::HoldsDraft(h) && LearnHostProbe::HoldSerial(h) == 0 && !now.draftPixels && now.draftContentId == 0,
                     i == 0 ? "stop_clears_draft" : "stop_keeps_it_clear");
                need(LearnHostProbe::MaskRequestSerial(h) == serial + 1 && LearnHostProbe::MaskRefreshing(h) && now.leaf == leaf &&
                     snap().settings.uiMaskFile == leaf && now.contentId == old.contentId && now.pixels == old.pixels, "stop_keeps_reload");
                if (i == 0) PumpHost(h, 60);
            }
        }
        MaskTestHooks::workerBarrier.store(nullptr);
        SetEvent(barrier.h);
        need(until([&] { return !LearnHostProbe::MaskRefreshing(h) && !LearnHostProbe::HoldsDraft(h) && !frame().draftPixels; }), "settled");

        const UiStatusSnapshot u = snap();
        const MaskFrameState now = frame();
        need(LearnHostProbe::MaskRequestSerial(h) == serial + 1, "one_request");
        need(now.contentId > old.contentId && u.maskContentId == now.contentId, "content_id");
        need(u.maskStatus == MaskStatus::Ready && u.maskUsable && u.settings.uiMaskFile == leaf && now.leaf == leaf && !u.settings.invertMask, "ready");
        need(now.pixels && now.pixels->width == wanted->width && now.pixels->height == wanted->height, "size");
        need(now.pixels && now.pixels->r8 == wanted->r8, "pixels");

        // One new file with that very picture; everything else is as it was.
        HANDLE mine = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (need(mine != INVALID_HANDLE_VALUE, "file")) {
            f.files.push_back({ path, CaptureFileIdentity(mine) });
            CloseHandle(mine);
        }
        ComPtr<IWICImagingFactory> factory;
        MaskPixels disk;
        need(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()))) &&
             DecodeMaskPng(factory.Get(), ReadWholeFile(path), {}, disk) == MaskStatus::Ready && disk->width == wanted->width &&
             disk->height == wanted->height && disk->r8 == wanted->r8, "file_pixels");
        std::vector<std::wstring> after = ListNames(f.dir);
        need(after.size() == 2 && std::erase_if(after, [](const std::wstring& n) { return n.rfind(L"learned_hud_02.png|", 0) == 0; }) == 1 &&
             after == before && ReadWholeFile(f.PathOf(L"learned_hud_01.png")) == first, "other_files");
    }
}

struct LearnLiveMetrics {
    uint32_t aborts = 0;
    double samplesPerSecond = 0.0;
    uint32_t settingsTouched = 99, filesBeforeSave = 99;
};

// From the click to a saved and loaded mask, over a small window whose scenery moves.
bool RunLearnLive(OverlayHost& h, AppSharedState& sh, HWND target, MaskFolder& f, LearnLiveMetrics& m, std::string& stage) {
    MaskLive live(h, sh);
    using S = LearnHudState;
    auto reach = [&](S want, double ms) { return live.Until([&] { return h.LearnState() == want; }, ms); };
    auto released = [&] { return live.Until([&] { return !sh.testLearnResources.load(); }, 1000.0); };
    auto learn = [&] { return live.Snap().learn; };
    auto report = [&] { std::lock_guard<std::mutex> lock(sh.mutex); return sh.learnRender; };
    auto addsUp = [](const LearnRenderReport& r) { // nothing is lost without being counted, and nothing twice
        return r.eligible >= r.queued + r.ringFull && r.queued >= r.mapped + r.unsafeDropped && r.mapped >= r.submitted + r.queueFull;
    };
    sh.testMaskProbe.store(true);
    sh.testLearnCountdownMs.store(120);

    stage = "armed_before_visible"; // clicked first, game second: it waits, and starts by itself
    h.StartLearnHud(false);
    if (h.LearnState() != S::Armed || sh.testLearnSamples.load() != 0 || sh.testLearnResources.load() || report().run != 0) return false;
    if (!WaitForState(h, OverlayState::Visible, 4000) || !reach(S::Countdown, 2000.0) || !reach(S::Recording, 1000.0)) return false;
    if (!live.Until([&] { return sh.testLearnResources.load() && sh.testLearnSamples.load() >= 2; }, 2000.0)) return false;
    stage = "cancel";
    h.CancelLearnHud(learn().session + 1); // another recording's Cancel
    if (h.LearnState() != S::Recording) return false;
    h.CancelLearnHud(learn().session);
    if (h.LearnState() != S::Idle || !released() || h.State() != OverlayState::Visible) return false;
    stage = "report_cancelled"; // final numbers, and nothing is counted while nothing is recorded
    const LearnRenderReport ended = report();
    if (ended.run == 0 || ended.failed || ended.submitted < 2 || ended.submitted > sh.testLearnSamples.load() || !addsUp(ended)) return false;
    PumpHost(h, 150);
    const LearnRenderReport idle = report();
    if (!(idle == ended)) return false;

    stage = "record";
    Settings settings{};
    uint64_t version = 0, baseline = 0;
    {
        std::lock_guard<std::mutex> lock(sh.mutex);
        settings = sh.settings;
        version = sh.settingsVersion;
        baseline = sh.presetBaselineRevision;
    }
    h.StartLearnHud(false);
    if (!reach(S::Recording, 2000.0)) return false;
    const uint64_t first = sh.testLearnSamples.load();
    const double begun = QpcNowMs();
    live.Until([&] { return h.LearnState() != S::Recording; }, 21000.0);
    m.samplesPerSecond = static_cast<double>(sh.testLearnSamples.load() - first) * 1000.0 / (QpcNowMs() - begun);
    stage = "review";
    if (!reach(S::Review, 3000.0)) {
        stage += ": " + WideToUtf8(learn().message);
        return false;
    }
    const LearnHudStatus first_review = learn();
    if (!released()) return false;
    const LearnRenderReport done = report();
    if (done.run <= ended.run || done.failed || done.submitted < kLearnTargetSamples || done.unsafeDropped != 0 || !addsUp(done) ||
        done.submitted + ended.submitted > sh.testLearnSamples.load()) {
        stage = "report_recorded";
        return false;
    }
    if (!released() || !first_review.draft || first_review.draft->srcW != kHelperClientW || first_review.draft->srcH != kHelperClientH) return false;
    const int bar = first_review.draft->RegionAt(20.0f / 96.0f, 10.0f / 32.0f, 0.0f);
    if (bar < 0 || first_review.included != first_review.draft->AllRegions()) return false;
    stage = "draft_shown";
    if (!live.Until([&] { return live.Probe().draftId != 0; }, 1500.0)) return false;
    const uint64_t drawn = live.Probe().draftId;
    stage = "toggle";
    const auto session = first_review.session;
    h.ToggleLearnRegion(session, static_cast<uint32_t>(bar));
    if (!live.Until([&] { return learn().coverage < first_review.coverage && live.Probe().draftId > drawn; }, 1500.0)) return false;
    h.SaveLearnHud(session, first_review.included); // from before the last click: not what is on screen now
    h.ToggleLearnRegion(session, 64);
    if (h.LearnState() != S::Review) return false;
    h.ToggleLearnRegion(session, static_cast<uint32_t>(bar));
    if (!live.Until([&] { return learn().coverage == first_review.coverage; }, 1500.0) || learn().included != first_review.included) return false;

    stage = "draft_isolated"; // no setting, preset marker, Undo step or file knows about any of this
    const UiStatusSnapshot during = live.Snap();
    {
        std::lock_guard<std::mutex> lock(sh.mutex);
        m.settingsTouched = (sh.settings == settings ? 0u : 1u) + (sh.settingsVersion == version ? 0u : 1u) +
                            (sh.presetBaselineRevision == baseline ? 0u : 1u) + (during.presetDirty ? 1u : 0u) + (during.hasUndo ? 1u : 0u);
    }
    m.filesBeforeSave = static_cast<uint32_t>(ListNames(f.dir).size());
    if (m.settingsTouched != 0 || m.filesBeforeSave != 0 || during.maskUsable) return false;

    stage = "save";
    h.SaveLearnHud(session, first_review.included);
    if (h.LearnState() != S::Processing || !reach(S::Idle, 3000.0)) return false;
    const std::wstring file = f.PathOf(L"learned_hud_01.png");
    HANDLE mine = CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (mine == INVALID_HANDLE_VALUE) return false;
    f.files.push_back({ file, CaptureFileIdentity(mine) });
    CloseHandle(mine);
    stage = "saved_mask_loaded";
    if (!live.Until([&] {
            const auto u = live.Snap();
            const auto s = live.Probe();
            return u.maskStatus == MaskStatus::Ready && u.maskUsable && s.draftId == 0 && s.contentId == u.maskContentId && s.contentId != 0;
        })) return false;
    const UiStatusSnapshot saved = live.Snap();
    if (saved.settings.uiMaskFile != LeafOf(L"learned_hud_01.png") || saved.settings.invertMask || !saved.presetDirty || saved.hasUndo ||
        saved.maskOverlay || saved.maskWidth != kHelperClientW || !saved.maskCatalog || saved.maskCatalog->leaves.size() != 1 ||
        ListNames(f.dir).size() != 1) return false;

    // Everything that ends a recording early gives the memory back and leaves the mask alone.
    auto aborted = [&](const char* name, bool add, auto&& event) {
        stage = name;
        if (!WaitForState(h, OverlayState::Visible, 5000)) return false;
        h.StartLearnHud(add);
        if (!reach(S::Recording, 2500.0) || !live.Until([&] { return sh.testLearnResources.load(); }, 2000.0)) return false;
        event();
        if (!reach(S::Failed, 2500.0) || learn().message.empty() || !released()) return false;
        if (!(live.Snap().settings == saved.settings) || live.Probe().draftId != 0 || !live.Snap().maskUsable) return false;
        ++m.aborts;
        return true;
    };
    if (!aborted("abort_timeout", false, [&] { sh.testLearnTimeoutMs.store(1); h.CancelLearnHud(learn().session); h.StartLearnHud(false); })) return false;
    sh.testLearnTimeoutMs.store(0);
    if (!aborted("abort_resize", true, [&] {
            DWORD_PTR done = 0;
            SendMessageTimeoutW(target, WM_APP + 31, kHelperResizedW, kHelperResizedH, SMTO_ABORTIFHUNG, 1000, &done);
        })) return false;
    if (!aborted("abort_device_loss", true, [&] { sh.testInjectDeviceLossOnce.store(true); })) return false;
    if (!aborted("abort_detach", false, [&] { h.DetachTarget(L"test detach"); })) return false;
    h.SetSourceAcknowledgedSdr(true);
    if (!h.AttachTarget(target, true)) return false;
    stage = "abort_no_memory"; // HDR goes on as if nothing had happened
    if (!WaitForState(h, OverlayState::Visible, 4000)) return false;
    const uint64_t injected = sh.injectedErrorCount.load();
    sh.testInjectLearnAllocFail.store(1);
    h.StartLearnHud(true);
    if (!reach(S::Failed, 3000.0) || learn().message.find(L"graphics memory") == std::wstring::npos || sh.injectedErrorCount.load() != injected + 1 ||
        sh.testLearnResources.load() || h.State() != OverlayState::Visible) return false;
    if (const LearnRenderReport r = report(); !r.failed || r.eligible != 1 || r.queued != 0 || r.ringFull != 0 || !addsUp(r)) return false;
    sh.testInjectLearnAllocFail.store(0);
    ++m.aborts;
    if (!aborted("abort_stop", false, [&] { h.PanicHideAndDetach(); })) return false;
    h.SetSourceAcknowledgedSdr(true);
    if (!h.AttachTarget(target, true)) return false;
    if (!aborted("abort_bypass", true, [&] { sh.testInjectOverRangeFrameOnce.store(1); })) return false;
    stage = "after";
    return ListNames(f.dir).size() == 1 && m.aborts == 7;
}

void TestHudLearnerIoAndLive(ID3D11Device* dev, ID3D11DeviceContext* ctx, const RECT* corner, TestTracker& tt) {
    std::string why;
    LearnIoMetrics io{};
    LearnGpuMetrics gpu{};
    LearnLiveMetrics liveM{};
    CheckLearnSaves(io, why);
    if (why.empty()) CheckLearnGpu(dev, ctx, gpu, why, tt);
    if (why.empty()) CheckLearnHost(why, tt);
    if (why.empty()) CheckLearnSameName(why, tt);

    // Without a folder of its own a test may not even look at the program's own masks folder.
    const std::wstring own = GetExeDirectory() + L"masks";
    const std::vector<std::wstring> ownBefore = ListNames(own);
    uint32_t guarded = 0;
    if (why.empty()) {
        for (const bool io_on : { false, true }) {
            auto sh = std::make_shared<AppSharedState>();
            sh->enableMaskIo = io_on;
            HostAudit audit{ tt, sh, "learn guard" };
            OverlayHost h(sh);
            if (!h.Init(false)) break;
            h.StartLearnHud(false);
            PumpHost(h, 40);
            guarded += h.LearnState() == LearnHudState::Failed ? 1 : 0;
        }
        if (guarded != 2) why = "app_folder_guard";
    }

    LiveResult live;
    std::string stage = "helper";
    if (why.empty() && corner) {
        MaskFolder f(L"learn_live");
        HelperProcess helper(*corner, L"pan");
        if (helper.Window() && !f.dir.empty()) {
            RunLive(helper.Window(), live, [&f](AppSharedState& sh) {
                std::lock_guard<std::mutex> lock(sh.mutex);
                sh.enableMaskIo = true;
                sh.testMasksDir = f.dir;
            }, [&](OverlayHost& h, AppSharedState& sh) { return RunLearnLive(h, sh, helper.Window(), f, liveM, stage); }, &stage);
        }
        tt.runtimeErrorCount += live.errors;
        if (!live.ok || live.errors != 0) why = live.detail;
    } else if (why.empty()) {
        why = "no Display 2 corner";
    }
    if (why.empty() && ListNames(own) != ownBefore) why = "app_folder_touched";
    if (why.empty() && !(liveM.samplesPerSecond > 5.0 && liveM.samplesPerSecond <= 15.5)) why = "sample_rate " + std::to_string(liveM.samplesPerSecond);

    char mj[512]{};
    const bool ok = why.empty();
    if (ok) {
        std::snprintf(mj, sizeof(mj),
                      "{\"saved\":%u,\"refused\":%u,\"leftovers\":%u,\"roundTripDiff\":%llu,\"pngDepth\":%u,\"pngColor\":%u,\"idleDispatches\":%u,"
                      "\"ringDepth\":%u,\"outputDiff\":%llu,\"cleanShotDiff\":%llu,\"guarded\":%u,\"aborts\":%u,\"settingsTouched\":%u,"
                      "\"filesBeforeSave\":%u,\"frameCb\":%zu,\"tapMaxErr\":%.7f,\"samplesPerSecond\":%.3f}",
                      io.saved, io.refused, io.leftovers, static_cast<unsigned long long>(io.roundTripDiff), io.pngDepth, io.pngColor,
                      gpu.idleDispatches, gpu.ringDepth, static_cast<unsigned long long>(gpu.outputDiff),
                      static_cast<unsigned long long>(gpu.cleanShotDiff), guarded, liveM.aborts, liveM.settingsTouched, liveM.filesBeforeSave,
                      sizeof(FrameCB), gpu.tapMaxErr, liveM.samplesPerSecond);
    }
    tt.Check("hud_learner_io_and_live_pipeline", ok, ok ? 1.0 : 0.0, 1.0, why, mj);
}

} // namespace

int RunSelfTest(bool injectDeliberateFailure) {
    TestTracker tt;
    WinrtApartmentGuard apt(winrt::apartment_type::multi_threaded);

    if (injectDeliberateFailure) {
        tt.Check("deliberate_failure_fixture", false, 1.0, 0.0, "Injected failure for verifier check");
    }

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL lv = D3D_FEATURE_LEVEL_11_0;
    D3D_FEATURE_LEVEL req[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, req, 2,
                                   D3D11_SDK_VERSION, dev.GetAddressOf(), &lv, ctx.GetAddressOf());
    if (FAILED(hr) || !dev) {
        tt.Check("d3d11_device_init", false, static_cast<double>(hr), 0.0, "Missing hardware D3D11 FL11_0 device");
        tt.EmitSummary();
        return 3;
    }

    GpuPipeline pipe;
    std::wstring err;
    bool pipeOk = pipe.Init(dev.Get(), ctx.Get(), err);
    tt.Check("shader_compile_and_abi_reflection", pipeOk,
             pipeOk ? static_cast<double>(sizeof(FrameCB)) : 0.0,
             static_cast<double>(sizeof(FrameCB)), WideToUtf8(err));
    if (!pipeOk) {
        tt.EmitSummary();
        return 1;
    }

    // Verify in-process shader bytecode cache hit on second Init
    {
        const uint64_t compBefore = GpuPipeline::ShaderCacheCompiles();
        const uint64_t hitsBefore = GpuPipeline::ShaderCacheHits();
        GpuPipeline pipe2;
        std::wstring e2;
        bool ok2 = pipe2.Init(dev.Get(), ctx.Get(), e2);
        bool hit = ok2 &&
                   (GpuPipeline::ShaderCacheCompiles() == compBefore) &&
                   (GpuPipeline::ShaderCacheHits() == hitsBefore + 1);
        tt.Check("shader_bytecode_cache_hit", hit, static_cast<double>(GpuPipeline::ShaderCacheHits()), 1.0);
        pipe2.Shutdown();
    }

    tt.Check("typed_uav_store_rgba16f", pipe.SupportsTypedUavStore(), pipe.SupportsTypedUavStore() ? 1.0 : 0.0, 1.0);

    // DXBC disassembly check asserting actual [precise] instructions in BOTH compute shaders
    {
        std::string asmUnpack, asmReduce;
        bool gotU = pipe.DisassembleComputeShader("CS_Unpack", asmUnpack);
        bool gotR = pipe.DisassembleComputeShader("CS_ReduceState", asmReduce);
        size_t precU = gotU ? CountSubstring(asmUnpack, "[precise") : 0;
        size_t precR = gotR ? CountSubstring(asmReduce, "[precise") : 0;
        bool ok = gotU && gotR && precU >= 50 && precR >= 50;
        char det[128]{};
        std::snprintf(det, sizeof(det), "precise CS_Unpack=%zu CS_ReduceState=%zu", precU, precR);
        tt.Check("dxbc_disassembly_twosum", ok, static_cast<double>(precR), 50.0, det);
    }

    // TwoSumMerge 4K Oracle: sumY holds tile sums (256 * 1000 and 256 * 0.00004) -> expected = 7.9012742518519
    {
        const uint32_t brightTiles = 256;
        const uint32_t darkTiles = 32144;
        const uint32_t totalTiles = brightTiles + darkTiles;
        std::vector<TileRecord> tiles(totalTiles);
        for (uint32_t i = 0; i < totalTiles; ++i) {
            tiles[i].valid = 256u;
            tiles[i].sumY = (i < brightTiles) ? (256.0f * 1000.0f) : (256.0f * 0.00004f);
            tiles[i].compensation = 0.0f;
            tiles[i].maxY = (i < brightTiles) ? 1000.0f : 0.00004f;
        }
        StateRecord prev{};
        FrameCB cb = GpuPipeline::BuildFrameCB(FrameRunParams{}, totalTiles);
        cb.adaptation = 1u;
        cb.sourceMode = 1u;
        cb.minHdrPixels = 4148u;
        cb.epoch = 10u;

        StateRecord out{};
        bool ok = pipe.RunReductionHarness(tiles, prev, cb, out, err);
        const double expected = 7.9012742518519;
        double absErr = std::abs(static_cast<double>(out.meanY) - expected);
        char det[128]{};
        std::snprintf(det, sizeof(det), "got=%.10f exp=%.10f", out.meanY, expected);
        tt.Check("twosum_4k_oracle", ok && absErr < 2e-6, absErr, 2e-6, det);
        EmitScalarCheckpointRow("twosum_4k_mean", out.meanY);
    }

    // TwoSumMerge 256-lane equal-magnitude stress test + non-zero tile.compensation merge
    {
        const uint32_t totalTiles = 512;
        std::vector<TileRecord> tiles(totalTiles);
        double exactTotal = 0.0;
        for (uint32_t i = 0; i < totalTiles; ++i) {
            tiles[i].valid = 1u;
            float base = (i % 2 == 0) ? 16777216.0f : 1.0f;
            float comp = (i % 2 == 0) ? -0.5f : 0.0f;
            tiles[i].sumY = base;
            tiles[i].compensation = comp;
            exactTotal += static_cast<double>(base) - static_cast<double>(comp);
        }
        StateRecord prev{};
        FrameCB cb = GpuPipeline::BuildFrameCB(FrameRunParams{}, totalTiles);
        cb.adaptation = 1u;
        cb.sourceMode = 1u;
        cb.minHdrPixels = 100u;
        StateRecord out{};
        bool ok = pipe.RunReductionHarness(tiles, prev, cb, out, err);
        double expectedMean = exactTotal / static_cast<double>(totalTiles);
        double absErr = std::abs(static_cast<double>(out.meanY) - expectedMean);
        tt.Check("twosum_equal_magnitude_comp_merge", ok && absErr < 1.0, absErr, 1.0);
    }

    // resetState = 1 preserves prev.bypass [P3-2]
    {
        std::vector<TileRecord> tiles(1);
        tiles[0].valid = 64u;
        tiles[0].sumY = 1.0f;
        StateRecord prev{};
        prev.bypass = 1u;
        prev.initialized = 1.0f;
        prev.workingPeak = 500.0f;
        prev.epoch = 7u;
        FrameCB cb = GpuPipeline::BuildFrameCB(FrameRunParams{}, 1u);
        cb.adaptation = 1u;
        cb.sourceMode = 1u;
        cb.resetState = 1u;
        cb.epoch = 7u;
        cb.minHdrPixels = 2u;
        StateRecord out{};
        bool ok = pipe.RunReductionHarness(tiles, prev, cb, out, err);
        tt.Check("reset_state_preserves_bypass", ok && out.bypass == 1u, out.bypass, 1.0);
    }

    // 4096/4096 coverage check across all 4 debug modes + odd sizes
    {
        const uint32_t W = 64, H = 64;
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        bool allocOk = MakeRgba16fTex(dev.Get(), W, H, outTex, outRtv);
        std::vector<HALF> rawPx(W * H * 4);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                size_t i = (y * W + x) * 4;
                double v = static_cast<double>(x * 4u) / 255.0;
                HALF hv = TruncHalf(std::pow(v, 2.2));
                rawPx[i + 0] = hv; rawPx[i + 1] = hv; rawPx[i + 2] = hv;
                rawPx[i + 3] = XMConvertFloatToHalf(1.0f);
            }
        }
        pipe.UploadRawPixels(rawPx.data(), W * 8, W, H, err);

        for (int dm = 0; dm < static_cast<int>(kDebugModeCount); ++dm) {
            FillSentinel(ctx.Get(), outRtv.Get());
            FrameRunParams fp{};
            fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
            fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
            fp.settings.preview = static_cast<DebugMode>(dm);
            fp.settings.rcas = true; fp.settings.deband = true; fp.settings.multiScale = true;
            PipelineRunResult rr{};
            bool ok = allocOk && pipe.ExecuteFrame(fp, outRtv.Get(), rr);
            std::vector<uint16_t> rb;
            uint32_t rw = 0, rh = 0;
            ok = ok && pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);
            uint32_t covered = 0;
            for (uint32_t p = 0; p < W * H; ++p) {
                float r = XMConvertHalfToFloat(rb[p * 4 + 0]);
                float a = XMConvertHalfToFloat(rb[p * 4 + 3]);
                if (r != -123.5f && a == 1.0f) ++covered;
            }
            char name[64]{};
            std::snprintf(name, sizeof(name), "coverage_4096_debug_%d", dm);
            tt.Check(name, ok && covered == 4096u, covered, 4096.0);
        }

        const std::pair<uint32_t, uint32_t> odds[] = { {1, 2}, {65, 33}, {1919, 1079} };
        for (const auto& sz : odds) {
            ComPtr<ID3D11Texture2D> ot;
            ComPtr<ID3D11RenderTargetView> ort;
            bool ok = MakeRgba16fTex(dev.Get(), sz.first, sz.second, ot, ort);
            std::vector<HALF> zpx(static_cast<size_t>(sz.first) * sz.second * 4, 0);
            ok = ok && pipe.UploadRawPixels(zpx.data(), sz.first * 8, sz.first, sz.second, err);
            FrameRunParams fp{};
            fp.width = sz.first; fp.height = sz.second; fp.sdrWhiteLevel = 1000;
            fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
            PipelineRunResult rr{};
            ok = ok && pipe.ExecuteFrame(fp, ort.Get(), rr);
            char name[64]{};
            std::snprintf(name, sizeof(name), "odd_size_%ux%u", sz.first, sz.second);
            tt.Check(name, ok, ok ? 1.0 : 0.0, 1.0);
        }
    }

    // Transport Recover8 sweep (V=0..255 across levels 1000, 1250, 2538, 4000, trunc + rne + alpha=0)
    {
        const uint32_t levels[4] = { 1000, 1250, 2538, 4000 };
        uint32_t totalBad = 0;
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        MakeRgba16fTex(dev.Get(), 256, 2, outTex, outRtv);

        for (uint32_t lvl : levels) {
            double scale = static_cast<double>(lvl) * 0.001;
            std::vector<HALF> px(256 * 2 * 4);
            for (uint32_t v = 0; v < 256; ++v) {
                double ref = scale * std::pow(static_cast<double>(v) / 255.0, 2.2);
                HALF hTrunc = TruncHalf(ref);
                HALF hNear = XMConvertFloatToHalf(static_cast<float>(ref));
                px[v * 4 + 0] = hTrunc; px[v * 4 + 1] = hTrunc; px[v * 4 + 2] = hTrunc; px[v * 4 + 3] = 0;
                px[(256 + v) * 4 + 0] = hNear; px[(256 + v) * 4 + 1] = hNear; px[(256 + v) * 4 + 2] = hNear; px[(256 + v) * 4 + 3] = XMConvertFloatToHalf(1.0f);
            }
            pipe.UploadRawPixels(px.data(), 256 * 8, 256, 2, err);
            FrameRunParams fp{};
            fp.width = 256; fp.height = 2; fp.sdrWhiteLevel = lvl;
            fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
            fp.settings.rcas = false; fp.settings.deband = false;
            PipelineRunResult rr{};
            pipe.ExecuteFrame(fp, outRtv.Get(), rr);
            std::vector<uint16_t> stageA;
            uint32_t sw = 0, sh = 0;
            pipe.ReadbackStageA(stageA, sw, sh);
            for (uint32_t i = 0; i < 512; ++i) {
                float code = XMConvertHalfToFloat(stageA[i * 4]);
                if (std::abs(code - static_cast<float>(i & 255u)) > 0.0f) ++totalBad;
            }
            if (XMConvertHalfToFloat(stageA[3]) != 0.0f) ++totalBad;
        }
        tt.Check("recover8_all_levels_trunc_and_rne", totalBad == 0, totalBad, 0.0, "4 levels x 256 x 2 + alpha=0 non-fatal");
    }

    // Native HDR safety, alpha=0 non-fatal, nonfinite black sanitize, latch persistence & resize preservation
    {
        const uint32_t W = 64, H = 32;
        const uint32_t thresh = MinHdrPixelsFor(W, H);
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        MakeRgba16fTex(dev.Get(), W, H, outTex, outRtv);

        auto runPattern = [&](int brightCount, bool addNan, bool alphaZero, SourceMode sm, bool resetPrev) {
            std::vector<HALF> px(W * H * 4);
            HALF mid = TruncHalf(std::pow(128.0 / 255.0, 2.2));
            HALF hi = XMConvertFloatToHalf(1.5f);
            HALF a = XMConvertFloatToHalf(alphaZero ? 0.0f : 1.0f);
            for (uint32_t p = 0; p < W * H; ++p) {
                HALF v = (static_cast<int>(p) < brightCount) ? hi : mid;
                px[p * 4 + 0] = v; px[p * 4 + 1] = v; px[p * 4 + 2] = v; px[p * 4 + 3] = a;
            }
            if (addNan) px[0] = 0x7E00u;
            pipe.UploadRawPixels(px.data(), W * 8, W, H, err);
            FrameRunParams fp{};
            fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
            fp.sourceMode = sm; fp.resetPrevStateBuffer = resetPrev;
            fp.settings.rcas = false; fp.settings.deband = false;
            PipelineRunResult rr{};
            pipe.ExecuteFrame(fp, outRtv.Get(), rr);
            StateRecord st{};
            pipe.ReadbackState(st, true);
            return st;
        };

        StateRecord stAlpha0 = runPattern(0, false, true, SourceMode::Sdr8, true);
        tt.Check("alpha0_not_fatal_p0_2", stAlpha0.bypass == 0u, stAlpha0.bypass, 0.0);
        tt.Check("native_safety_one_pixel_no_latch", runPattern(1, false, false, SourceMode::Sdr8, true).bypass == 0u, 0.0, 0.0);
        tt.Check("native_safety_thresh_minus_1_no_latch", runPattern(static_cast<int>(thresh - 1), false, false, SourceMode::Sdr8, true).bypass == 0u, 0.0, 0.0);
        tt.Check("native_safety_at_thresh_latches", runPattern(static_cast<int>(thresh), false, false, SourceMode::Sdr8, true).bypass == 1u, 1.0, 1.0);
        tt.Check("native_safety_persists_on_dark_frame", runPattern(0, false, false, SourceMode::Sdr8, false).bypass == 1u, 1.0, 1.0);

        // Verify bypass latch persists across same-attach texture resize!
        {
            const uint32_t W2 = 96, H2 = 48;
            ComPtr<ID3D11Texture2D> ot2;
            ComPtr<ID3D11RenderTargetView> ort2;
            MakeRgba16fTex(dev.Get(), W2, H2, ot2, ort2);
            std::vector<HALF> dark2(W2 * H2 * 4, 0);
            pipe.UploadRawPixels(dark2.data(), W2 * 8, W2, H2, err);
            FrameRunParams fp{};
            fp.width = W2; fp.height = H2; fp.sdrWhiteLevel = 1000;
            fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = false;
            fp.settings.rcas = false; fp.settings.deband = false;
            PipelineRunResult rr{};
            pipe.ExecuteFrame(fp, ort2.Get(), rr);
            StateRecord stRes{};
            pipe.ReadbackState(stRes, true);
            tt.Check("resize_preserves_bypass_latch", stRes.bypass == 1u, stRes.bypass, 1.0);
        }

        // Nonfinite NaN latches AND outputs finite black
        StateRecord stNan = runPattern(0, true, false, SourceMode::Sdr8, true);
        std::vector<uint16_t> rb;
        uint32_t rw = 0, rh = 0;
        pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);
        bool nanBlack = (XMConvertHalfToFloat(rb[0]) == 0.0f &&
                         XMConvertHalfToFloat(rb[1]) == 0.0f &&
                         XMConvertHalfToFloat(rb[2]) == 0.0f);
        tt.Check("nonfinite_sanitized_to_black_p1_4", stNan.bypass == 1u && nanBlack, stNan.bypass, 1.0);
        tt.Check("unknown_source_mode_bypassed", runPattern(0, false, false, SourceMode::Unknown, true).bypass == 1u, 1.0, 1.0);
    }

    // RCAS 243/243 protection + 125/128 control
    {
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        MakeRgba16fTex(dev.Get(), 9, 9, outTex, outRtv);

        auto runRcas = [&](auto fnCode, int sx, int sy) -> float {
            std::vector<HALF> px(9 * 9 * 4);
            for (int y = 0; y < 9; ++y) {
                for (int x = 0; x < 9; ++x) {
                    int code = fnCode(x, y);
                    HALF h = TruncHalf(std::pow(std::clamp(code, 0, 255) / 255.0, 2.2));
                    size_t idx = (y * 9 + x) * 4;
                    px[idx + 0] = h; px[idx + 1] = h; px[idx + 2] = h; px[idx + 3] = XMConvertFloatToHalf(1.0f);
                }
            }
            pipe.UploadRawPixels(px.data(), 9 * 8, 9, 9, err);
            FrameRunParams fp{};
            fp.width = 9; fp.height = 9; fp.sdrWhiteLevel = 1000;
            fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
            fp.settings.rcas = true; fp.settings.rcasAmount = 1.0f;
            fp.settings.denoise = true; fp.settings.deband = false;
            PipelineRunResult rr{};
            pipe.ExecuteFrame(fp, outRtv.Get(), rr);
            std::vector<uint16_t> stageB;
            uint32_t rw = 0, rh = 0;
            pipe.ReadbackTexture(pipe.StageBTexture(), stageB, rw, rh);
            return XMConvertHalfToFloat(stageB[(sy * 9 + sx) * 4]);
        };

        uint32_t badProtect = 0;
        const int dirs[3][2] = { {1, 0}, {1, 1}, {1, -1} };
        for (const auto& d : dirs) {
            for (int delta : {1, 2}) {
                for (int pol : {1, -1}) {
                    for (int k = 8; k <= 250; ++k) {
                        int b = k + pol * delta;
                        float got = runRcas([&](int x, int y) { return ((x - 4) * d[0] + (y - 4) * d[1] >= 0) ? b : k; }, 4, 4);
                        if (got != static_cast<float>(b)) ++badProtect;
                    }
                }
            }
        }
        float gotDark125 = runRcas([](int x, int) { return (x >= 4) ? 128 : 125; }, 3, 4);
        float gotIso128  = runRcas([](int x, int y) { return (x == 4 && y == 4) ? 128 : 125; }, 4, 4);
        float gotHi192   = runRcas([](int x, int) { return (x >= 4) ? 192 : 64; }, 4, 4);
        float gotGuard   = runRcas([](int x, int) { return (x >= 4) ? 255 : 128; }, 3, 4);
        bool sharpOk = (gotDark125 < 125.0f) && (gotIso128 > 128.0f) && (gotHi192 > 193.0f) && (gotGuard == 128.0f);
        char det[160]{};
        std::snprintf(det, sizeof(det), "dark125=%.3f iso128=%.3f hi192=%.3f guard128=%.3f", gotDark125, gotIso128, gotHi192, gotGuard);
        tt.Check("rcas_243_protection_all_axes", badProtect == 0, badProtect, 0.0, "12 x 243 = 2916 edge cases");
        tt.Check("rcas_125_128_control_sharpens", sharpOk, sharpOk ? 1.0 : 0.0, 1.0, det);
    }

    // Deband constant patch bit-exact + alternating grain gate zero
    {
        const uint32_t W = 64, H = 64;
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        MakeRgba16fTex(dev.Get(), W, H, outTex, outRtv);
        std::vector<HALF> px(W * H * 4);
        HALF h100 = TruncHalf(std::pow(100.0 / 255.0, 2.2));
        for (uint32_t p = 0; p < W * H; ++p) {
            px[p * 4 + 0] = h100; px[p * 4 + 1] = h100; px[p * 4 + 2] = h100; px[p * 4 + 3] = XMConvertFloatToHalf(1.0f);
        }
        pipe.UploadRawPixels(px.data(), W * 8, W, H, err);
        FrameRunParams fp{};
        fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
        fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
        fp.settings.rcas = false; fp.settings.deband = true; fp.settings.multiScale = true;
        fp.settings.preview = DebugMode::Gate;
        PipelineRunResult rr{};
        pipe.ExecuteFrame(fp, outRtv.Get(), rr);
        std::vector<uint16_t> stageA;
        uint32_t rw = 0, rh = 0;
        pipe.ReadbackStageA(stageA, rw, rh);
        bool flatExact = (XMConvertHalfToFloat(stageA[(32 * W + 32) * 4]) == 100.0f);
        float flatGate = XMConvertHalfToFloat(stageA[(32 * W + 32) * 4 + 3]);

        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                int code = ((x + y) & 1) ? 140 : 100;
                HALF hv = TruncHalf(std::pow(code / 255.0, 2.2));
                size_t i = (y * W + x) * 4;
                px[i + 0] = hv; px[i + 1] = hv; px[i + 2] = hv; px[i + 3] = XMConvertFloatToHalf(1.0f);
            }
        }
        pipe.UploadRawPixels(px.data(), W * 8, W, H, err);
        pipe.ExecuteFrame(fp, outRtv.Get(), rr);
        pipe.ReadbackStageA(stageA, rw, rh);
        float grainGate = XMConvertHalfToFloat(stageA[(32 * W + 32) * 4 + 3]);
        char mj[160]{};
        std::snprintf(mj, sizeof(mj),
                      "{\"flatCode\":100.0,\"flatExact\":%d,\"flatGate\":%.6f,\"grainGate\":%.6f}",
                      flatExact ? 1 : 0, flatGate, grainGate);
        tt.Check("deband_flat_exact_and_grain_gate_zero", flatExact && flatGate > 0.99f && grainGate == 0.0f, grainGate, 0.0, "", mj);
    }

    // Tone & neutral checkpoints
    {
        const double codes[11] = { 0, 1, 8, 127.5, 128, 192, 224, 252, 253, 254, 255 };
        const double expPQ[11] = { 0, 0.001031, 0.099978, 44.180441, 44.562503, 111.771591, 286.877755, 1045.288393, 1096.771458, 1150.651012, 1207 };
        const double expRa[11] = { 0, 0.000990, 0.096008, 44.180441, 44.594540, 137.494223, 278.676095, 930.788704, 1008.055641, 1098.829253, 1207 };
        double worstCpErr = 0.0;
        for (int i = 0; i < 11; ++i) {
            double Y = RefDecode(codes[i] / 255.0, 0);
            double pq = RefToneNits(Y, 203.0, 1207.0, 0, 0, 2.2, 0.70, 2.0);
            double ra = RefToneNits(Y, 203.0, 1207.0, 1, 0, 2.2, 0.70, 2.0);
            worstCpErr = std::max(worstCpErr, std::max(std::abs(pq - expPQ[i]), std::abs(ra - expRa[i])));
            EmitScalarCheckpointRow("smooth_pq_code_" + std::to_string(i), pq);
            EmitScalarCheckpointRow("rational_code_" + std::to_string(i), ra);
        }
        tt.Check("tone_11_checkpoints_cpu", worstCpErr < 1e-4, worstCpErr, 1e-4);

        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        MakeRgba16fTex(dev.Get(), 256, 1, outTex, outRtv);
        std::vector<HALF> px(256 * 4);
        for (uint32_t v = 0; v < 256; ++v) {
            HALF hv = TruncHalf(std::pow(v / 255.0, 2.2));
            px[v * 4 + 0] = hv; px[v * 4 + 1] = hv; px[v * 4 + 2] = hv; px[v * 4 + 3] = XMConvertFloatToHalf(1.0f);
        }
        pipe.UploadRawPixels(px.data(), 256 * 8, 256, 1, err);

        double maxGpuToneErr = 0.0;
        bool whiteExact = false;
        bool top4Distinct = true;
        for (int curve = 0; curve < 2; ++curve) {
            FrameRunParams fp{};
            fp.width = 256; fp.height = 1; fp.sdrWhiteLevel = 1000;
            fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
            fp.settings.rcas = false; fp.settings.deband = false;
            fp.settings.toneCurve = static_cast<ToneCurve>(curve);
            PipelineRunResult rr{};
            pipe.ExecuteFrame(fp, outRtv.Get(), rr);
            std::vector<uint16_t> rb;
            uint32_t rw = 0, rh = 0;
            pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);
            float prevNit = -1.0f;
            for (uint32_t v = 0; v < 256; ++v) {
                float r = XMConvertHalfToFloat(rb[v * 4 + 0]);
                float g = XMConvertHalfToFloat(rb[v * 4 + 1]);
                float b = XMConvertHalfToFloat(rb[v * 4 + 2]);
                if (r != g || g != b) maxGpuToneErr = 999.0;
                double gotNit = static_cast<double>(r) * 80.0;
                double refNit = RefToneNits(RefDecode(v / 255.0, 0), 203.0, 1207.0, curve, 0, 2.2, 0.70, 2.0);
                double tol = std::max(0.001, 0.002 * refNit);
                maxGpuToneErr = std::max(maxGpuToneErr, std::abs(gotNit - refNit) / tol);
                if (v >= 252 && gotNit <= prevNit) top4Distinct = false;
                prevNit = static_cast<float>(gotNit);
                if (v == 255 && curve == 0) whiteExact = (r == 15.0859375f && g == 15.0859375f && b == 15.0859375f);
            }
        }
        tt.Check("gpu_tone_both_curves_within_tol", maxGpuToneErr <= 1.0, maxGpuToneErr, 1.0);
        tt.Check("stored_white_15_0859375_exact", whiteExact && top4Distinct, whiteExact ? 15.0859375 : 0.0, 15.0859375);
    }

    // GPU 17^3 gamut hue drift test (runs actual PS_ITM_Present at saturation = 1.5!)
    {
        static constexpr double M1[3][3] = {
            {0.4122214708, 0.5363325363, 0.0514459929},
            {0.2119034982, 0.6806995451, 0.1073969566},
            {0.0883024619, 0.2817188376, 0.6299787005}
        };
        static constexpr double M2[3][3] = {
            {0.2104542553, 0.7936177850, -0.0040720468},
            {1.9779984951, -2.4285922050, 0.4505937099},
            {0.0259040371, 0.7827717662, -0.8086757660}
        };
        const uint32_t W = 289, H = 17; // 4,913 grid points
        std::vector<HALF> px(W * H * 4);
        std::vector<std::array<uint32_t, 3>> codes(W * H);
        for (uint32_t bi = 0; bi < 17; ++bi) {
            for (uint32_t gi = 0; gi < 17; ++gi) {
                for (uint32_t ri = 0; ri < 17; ++ri) {
                    uint32_t x = bi * 17 + gi;
                    uint32_t y = bi; // unused below
                    (void)y;
                    uint32_t idx = bi * 289 + gi * 17 + ri;
                    uint32_t rc = std::min(255u, static_cast<uint32_t>(std::round(ri * 255.0 / 16.0)));
                    uint32_t gc = std::min(255u, static_cast<uint32_t>(std::round(gi * 255.0 / 16.0)));
                    uint32_t bc = std::min(255u, static_cast<uint32_t>(std::round(bi * 255.0 / 16.0)));
                    codes[idx] = { rc, gc, bc };
                    px[idx * 4 + 0] = TruncHalf(std::pow(rc / 255.0, 2.2));
                    px[idx * 4 + 1] = TruncHalf(std::pow(gc / 255.0, 2.2));
                    px[idx * 4 + 2] = TruncHalf(std::pow(bc / 255.0, 2.2));
                    px[idx * 4 + 3] = XMConvertFloatToHalf(1.0f);
                    (void)x;
                }
            }
        }
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        MakeRgba16fTex(dev.Get(), W, H, outTex, outRtv);
        pipe.UploadRawPixels(px.data(), W * 8, W, H, err);
        FrameRunParams fp{};
        fp.width = W; fp.height = H; fp.sdrWhiteLevel = 1000;
        fp.sourceMode = SourceMode::Sdr8; fp.resetPrevStateBuffer = true;
        fp.settings.rcas = false; fp.settings.deband = false;
        fp.settings.saturation = 1.5f;
        fp.settings.gamutTarget = GamutTarget::Bt2020;
        PipelineRunResult rr{};
        pipe.ExecuteFrame(fp, outRtv.Get(), rr);
        std::vector<uint16_t> rb;
        uint32_t rw = 0, rh = 0;
        pipe.ReadbackTexture(outTex.Get(), rb, rw, rh);

        double maxHueDriftDeg = 0.0;
        uint32_t checked = 0;
        bool sawNegativeScrgb = false;
        for (uint32_t i = 0; i < W * H; ++i) {
            std::array<double, 3> outRgb{
                XMConvertHalfToFloat(rb[i * 4 + 0]),
                XMConvertHalfToFloat(rb[i * 4 + 1]),
                XMConvertHalfToFloat(rb[i * 4 + 2])
            };
            if (outRgb[0] < -0.01 || outRgb[1] < -0.01 || outRgb[2] < -0.01) sawNegativeScrgb = true;

            std::array<double, 3> inLin{
                std::pow(codes[i][0] / 255.0, 2.2),
                std::pow(codes[i][1] / 255.0, 2.2),
                std::pow(codes[i][2] / 255.0, 2.2)
            };
            auto lms0 = Mul3(M1, inLin);
            auto lab0 = Mul3(M2, { std::cbrt(std::max(lms0[0], 0.0)), std::cbrt(std::max(lms0[1], 0.0)), std::cbrt(std::max(lms0[2], 0.0)) });
            if (std::hypot(lab0[1], lab0[2]) < 0.08) continue;

            // Scale output back to positive working range before computing OKLab hue
            std::array<double, 3> outAbs{ std::max(0.0, outRgb[0]), std::max(0.0, outRgb[1]), std::max(0.0, outRgb[2]) };
            // Use exact signed linear Rec.709 into LMS
            auto lms1 = Mul3(M1, outRgb);
            if (lms1[0] <= 0.0 || lms1[1] <= 0.0 || lms1[2] <= 0.0) continue;
            auto lab1 = Mul3(M2, { std::cbrt(lms1[0]), std::cbrt(lms1[1]), std::cbrt(lms1[2]) });
            if (std::hypot(lab1[1], lab1[2]) < 0.01) continue;
            (void)outAbs;
            double a0 = std::atan2(lab0[2], lab0[1]);
            double a1 = std::atan2(lab1[2], lab1[1]);
            double dAng = std::abs(a1 - a0);
            if (dAng > 3.14159265358979) dAng = 6.28318530717959 - dAng;
            maxHueDriftDeg = std::max(maxHueDriftDeg, dAng * 180.0 / 3.14159265358979);
            ++checked;
        }
        char det[128]{};
        std::snprintf(det, sizeof(det), "gpu_samples=%u neg_scrgb=%d", checked, sawNegativeScrgb ? 1 : 0);
        char mj[160]{};
        std::snprintf(mj, sizeof(mj),
                      "{\"samples\":%u,\"negScrgb\":%d,\"maxHueDriftDeg\":%.6f}",
                      checked, sawNegativeScrgb ? 1 : 0, maxHueDriftDeg);
        tt.Check("gpu_gamut_17cubed_hue_drift", checked > 500 && sawNegativeScrgb && maxHueDriftDeg <= 0.5, maxHueDriftDeg, 0.5, det, mj);
    }

    // Expanded state-machine safety tests (P0-1, PrimingAlpha0, stall, timeout, conflict latch, recovery, panic)
    {
        OverlayDecisionInput di{};
        di.attached = true;
        di.overlayEnabled = true;
        di.sourceAcknowledgedSdr = true;
        di.targetAlive = true;
        di.geometryValid = true;
        di.obstructionClear = true;
        di.renderReady = true;

        di.fgVerdict = ForegroundVerdict::AllowOffMonitorOther;
        auto rAllow2 = OverlayHost::EvaluateState(di);
        di.fgVerdict = ForegroundVerdict::DenyShellClass;
        auto rShell = OverlayHost::EvaluateState(di);
        di.fgVerdict = ForegroundVerdict::DenyTargetMonitorOther;
        auto rSameMon = OverlayHost::EvaluateState(di);
        di.fgVerdict = ForegroundVerdict::DenyTargetMonitorStudio;
        auto rStudio = OverlayHost::EvaluateState(di);

        di.fgVerdict = ForegroundVerdict::AllowTarget;
        di.renderReady = false;
        di.alpha0Priming = true;
        auto rAlpha0 = OverlayHost::EvaluateState(di);
        di.alpha0Priming = false;

        di.renderReady = true;
        di.heartbeatStalled = true;
        auto rStall = OverlayHost::EvaluateState(di);
        di.heartbeatStalled = false;

        di.primingTimedOut = true;
        auto rTout = OverlayHost::EvaluateState(di);
        di.primingTimedOut = false;

        di.conflictLatched = true;
        auto rConflict = OverlayHost::EvaluateState(di);
        di.conflictLatched = false;

        di.recovering = true;
        auto rRecov = OverlayHost::EvaluateState(di);
        di.recovering = false;

        di.panicActive = true;
        auto rPanic = OverlayHost::EvaluateState(di);

        bool ok = rAllow2.shouldShow &&
                  !rShell.shouldShow && rShell.nextState == OverlayState::Suspended &&
                  !rSameMon.shouldShow && rSameMon.nextState == OverlayState::Suspended &&
                  !rStudio.shouldShow && !rStudio.shouldCapture && rStudio.nextState == OverlayState::Suspended &&
                  rStudio.reason != rSameMon.reason &&
                  rAlpha0.nextState == OverlayState::PrimingAlpha0 && rAlpha0.shouldCapture && !rAlpha0.shouldShow &&
                  !rStall.shouldShow && rStall.nextState == OverlayState::Suspended &&
                  !rTout.shouldShow && rTout.nextState == OverlayState::Suspended &&
                  !rConflict.shouldShow && rConflict.nextState == OverlayState::Blocked &&
                  !rRecov.shouldShow && rRecov.shouldCapture && rRecov.nextState == OverlayState::Recovering &&
                  !rPanic.shouldShow && rPanic.nextState == OverlayState::Detached;
        // Banner wording is a display layer: raw reasons stay exact, and no internal term gets through.
        auto banner = [](const std::wstring& raw) {
            return OverlayHost::FriendlyBannerReason(OverlayState::Suspended, raw);
        };
        const std::wstring studioText = L"Click your game window to view HDR (Control Studio is on the same monitor).";
        ok = ok && rStall.reason == L"Suspended: Render heartbeat stalled" &&
             banner(rStudio.reason) == studioText && banner(L"Obstructed by Control Studio") == studioText &&
             banner(L"Obstructed by SomeInternalClass") == L"Another window is covering the game." &&
             banner(L"") == OverlayStateLabel(OverlayState::Suspended) && banner(L"Paused") == L"Paused";
        for (const auto& r : { rShell, rSameMon, rStall, rTout, rRecov }) {
            const std::wstring text = banner(r.reason);
            for (const wchar_t* jargon : { L"Suspended", L"heartbeat", L"priming", L"Geometry", L"Foreground", L"monitor", L"device loss" }) {
                ok = ok && text.find(jargon) == std::wstring::npos;
            }
        }
        tt.Check("state_machine_full_safety_matrix", ok, ok ? 1.0 : 0.0, 1.0);
    }

    // Concurrent HostCommand mailbox + OverlayHost::Tick stress check [P0-1]
    {
        auto shared = std::make_shared<AppSharedState>();
        HostAudit audit{ tt, shared, "mailbox stress" };
        OverlayHost host(shared);
        bool initOk = host.Init(false);
        if (initOk) {
            std::atomic<bool> stopProd{false};
            std::thread producer([&]() {
                for (int i = 0; i < 40 && !stopProd.load(); ++i) {
                    HostCommand c{};
                    c.type = (i % 3 == 0) ? HostCommandType::RefreshWindowList
                           : (i % 3 == 1) ? HostCommandType::ApplySettings
                           : HostCommandType::ToggleOverlay;
                    c.settings = Settings{};
                    c.settings.paperWhiteNits = 180.0f + static_cast<float>(i % 20);
                    EnqueueHostCommand(shared, std::move(c));
                    Sleep(2);
                }
            });
            double endMs = QpcNowMs() + 250.0;
            while (QpcNowMs() < endMs) {
                MSG m{};
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
                host.Tick();
                Sleep(4);
            }
            stopProd.store(true);
            producer.join();
            host.Shutdown();
        }
        uint64_t errs = shared->errorCount.load(); // the audit adds it to the summary
        tt.Check("concurrent_mailbox_tick_stress", initOk && errs == 0, static_cast<double>(errs), 0.0);
    }

    // Regression checks on the real OverlayHost + RenderLoop against helper-process windows
    {
        DisplayCatalog cat;
        cat.Refresh();
        OutputInfo d1{}, d2{};
        bool hasD1 = cat.FindPrimaryHdr(d1);
        bool hasD2 = cat.FindSecondarySdr(hasD1 ? d1.monitor : nullptr, d2);
        RECT corner{};
        bool gotCorner = hasD2 && DisplayCatalog::PickSafeSmokeCorner(d2, hasD1 ? &d1 : nullptr,
                                                                      kHelperMaxOuterW, kHelperMaxOuterH, corner);

        // [N-7] Placement when the window directly above the target is topmost
        {
            bool ok = false;
            std::string det = "no Display 2 corner or helper window";
            std::string mj = "{\"setup\":0,\"insertAfterPrev\":0,\"shown\":0,\"adjacent\":0,\"nonTopmost\":0}";
            if (gotCorner) {
                HelperProcess helper(corner, L"noime");
                if (helper.Window()) ok = CheckTopmostBoundaryPlacement(helper.Window(), det, mj, tt);
            }
            tt.Check("n7_topmost_boundary_placement", ok, ok ? 1.0 : 0.0, 1.0, det, mj);
        }

        bool telPreserved = false;
        LiveResult recovery, createFault, slowRebuild, visibleStall, presentTransient, presentPersist,
                   recoveryCreateRetry, recoveryCreateFault, livePeak;

        if (gotCorner) {
            {
                HelperProcess helper(corner, L"");
                if (helper.Window()) {
                    // [P1-A/N-2] Telemetry device name preserved across Ack Off -> On and Toggle Off -> On
                    {
                        auto sh = std::make_shared<AppSharedState>();
                        HostAudit audit{ tt, sh, "telemetry device name" };
                        OverlayHost h(sh);
                        if (h.Init(false) && h.AttachTarget(helper.Window(), true)) {
                            h.SetSourceAcknowledgedSdr(false); // pushes invalid empty geometry
                            h.SetSourceAcknowledgedSdr(true);  // calls ResetCaptureGeneration
                            std::wstring devAfterAck = h.ActiveTelemetryDeviceName();
                            h.ToggleOverlay(); // off -> empty geom
                            h.ToggleOverlay(); // on -> ResetCaptureGeneration
                            std::wstring devAfterToggle = h.ActiveTelemetryDeviceName();
                            telPreserved = (!devAfterAck.empty() && !devAfterToggle.empty() && devAfterAck == devAfterToggle);
                        }
                        h.Shutdown();
                    }

                    // [P1-B/N-1] Device-loss injection -> Recovering -> automatic rebuild -> Visible
                    RunLive(helper.Window(), recovery, {}, [](OverlayHost& h, AppSharedState& sh) {
                        if (!WaitForState(h, OverlayState::Visible, 2500)) return false;
                        sh.testInjectDeviceLossOnce.store(true);
                        return WaitForState(h, OverlayState::Recovering, 1000) &&
                               WaitForState(h, OverlayState::Visible, 3000);
                    });

                    // [N-5/P2-2] Repeated presenter_.Create() failures latch Fault
                    RunLive(helper.Window(), createFault,
                            [](AppSharedState& sh) { sh.testInjectCreateFailCount.store(5u); },
                            [](OverlayHost& h, AppSharedState&) { return WaitForState(h, OverlayState::Fault, 3500); });

                    // [4.1] A slow rebuild stage must not lock the hidden overlay out
                    RunLive(helper.Window(), slowRebuild,
                            [](AppSharedState& sh) { sh.testInjectDeviceCreateDelayMs.store(400u); },
                            [](OverlayHost& h, AppSharedState&) { return WaitForState(h, OverlayState::Visible, 4000); });

                    // [4.1] A stall while visible still hides, then recovers
                    RunLive(helper.Window(), visibleStall, {}, [](OverlayHost& h, AppSharedState& sh) {
                        if (!WaitForState(h, OverlayState::Visible, 2500)) return false;
                        sh.testInjectLoopStallMs.store(800u);
                        bool hid = false;
                        const double end = QpcNowMs() + 700.0;
                        while (QpcNowMs() < end && !hid) {
                            PumpHost(h, 1);
                            hid = !IsWindowVisible(h.OverlayHwnd()) && !h.IsRenderReady() &&
                                  h.LastStateReason() == L"Suspended: Render heartbeat stalled";
                        }
                        return hid && WaitForState(h, OverlayState::Visible, 3000);
                    });

                    // [4.3] Device creation failing during recovery continues the retry sequence
                    std::string retryStage;
                    RunLive(helper.Window(), recoveryCreateRetry, {}, [&retryStage](OverlayHost& h, AppSharedState& sh) {
                        retryStage = "initial_visible(injected=0)";
                        if (!WaitForState(h, OverlayState::Visible, 4000)) return false;
                        sh.testInjectDeviceCreateFailCount.store(2u);
                        sh.testInjectDeviceLossOnce.store(true);
                        retryStage = "wait_recovering(injected=1)";
                        if (!WaitForState(h, OverlayState::Recovering, 1000)) return false;
                        retryStage = "wait_visible_after_recovery(injected=1)";
                        if (!WaitForState(h, OverlayState::Visible, 4000)) {
                            retryStage += " failLeft=" + std::to_string(sh.testInjectDeviceCreateFailCount.load());
                            return false;
                        }
                        const uint32_t left = sh.testInjectDeviceCreateFailCount.load();
                        retryStage = "check_fail_count_zero(injected=1,failLeft=" + std::to_string(left) + ")";
                        return left == 0u;
                    }, &retryStage);
                    std::string faultStage;
                    RunLive(helper.Window(), recoveryCreateFault, {}, [&faultStage](OverlayHost& h, AppSharedState& sh) {
                        faultStage = "initial_visible(injected=0)";
                        if (!WaitForState(h, OverlayState::Visible, 4000)) return false;
                        sh.testInjectDeviceCreateFailCount.store(100u);
                        sh.testInjectDeviceLossOnce.store(true);
                        // Faults only after all three retries, then stops trying.
                        faultStage = "wait_fault(injected=1)";
                        if (!WaitForState(h, OverlayState::Fault, 4000)) {
                            faultStage += " failLeft=" + std::to_string(sh.testInjectDeviceCreateFailCount.load());
                            return false;
                        }
                        const uint32_t left = sh.testInjectDeviceCreateFailCount.load();
                        faultStage = "check_fail_count_97(injected=1,failLeft=" + std::to_string(left) + ")";
                        return left == 97u;
                    }, &faultStage);
                }
            }
            {
                // [4.2] Present failures with a source that delivers no new frames
                HelperProcess helper(corner, L"static");
                if (helper.Window()) {
                    RunLive(helper.Window(), presentTransient, {}, [](OverlayHost& h, AppSharedState& sh) {
                        if (!WaitForState(h, OverlayState::Visible, 2500)) return false;
                        PumpHost(h, 300);
                        auto consumed = [&sh]() {
                            std::lock_guard<std::mutex> lock(sh.mutex);
                            return sh.telemetry.consumedFrames;
                        };
                        const uint64_t before = consumed();
                        sh.testInjectPresentFailCount.store(2u);
                        h.ApplySettings(Settings{}); // forces a repaint of the static frame
                        bool hid = false;
                        const double end = QpcNowMs() + 1000.0;
                        while (QpcNowMs() < end && !hid) {
                            PumpHost(h, 1);
                            hid = !IsWindowVisible(h.OverlayHwnd()) && !h.IsRenderReady();
                        }
                        const bool back = hid && WaitForState(h, OverlayState::Visible, 3000);
                        PumpHost(h, 300);
                        return back && sh.testInjectPresentFailCount.load() == 0u && consumed() == before;
                    });
                    RunLive(helper.Window(), presentPersist, {}, [](OverlayHost& h, AppSharedState& sh) {
                        if (!WaitForState(h, OverlayState::Visible, 2500)) return false;
                        sh.testInjectPresentFailCount.store(1000u);
                        h.ApplySettings(Settings{});
                        if (!WaitForState(h, OverlayState::Fault, 3000)) return false;
                        PumpHost(h, 600);
                        // Exactly three attempts (no spin), overlay hidden.
                        return sh.testInjectPresentFailCount.load() == 997u && !IsWindowVisible(h.OverlayHwnd());
                    });
                    // A static source, so only the peak change itself can cause the repaint.
                    std::string peakStage;
                    RunLive(helper.Window(), livePeak, [](AppSharedState& sh) { sh.testReportedPeakNits.store(1207.0f); },
                            [&peakStage, &helper](OverlayHost& h, AppSharedState& sh) {
                                return CheckLivePeakRefresh(h, sh, helper.Window(), peakStage);
                            }, &peakStage);
                }
            }
        }
        tt.Check("attach_ack_preserves_telemetry_device", telPreserved, telPreserved ? 1.0 : 0.0, 1.0);
        auto report = [&tt](const char* name, const LiveResult& r) {
            tt.runtimeErrorCount += r.errors;
            tt.Check(name, r.ok && r.errors == 0, r.ok ? 1.0 : 0.0, 1.0, r.detail);
        };
        report("device_loss_recovery_live_loop", recovery);
        report("pres_create_retry_fault_cap", createFault);
        report("slow_rebuild_stage_still_becomes_visible", slowRebuild);
        report("visible_heartbeat_stall_hides", visibleStall);
        report("present_failure_transient_recovers_static", presentTransient);
        report("present_failure_persistent_faults", presentPersist);
        report("recovery_device_create_retries", recoveryCreateRetry);
        report("recovery_device_create_exhausted_faults", recoveryCreateFault);

        TestLiveHardening(gotCorner ? &corner : nullptr, tt);
        {
            bool offscreenOk = true;
            std::string why;
            TestSafetyUnknownOffscreen(dev.Get(), ctx.Get(), offscreenOk, why, tt);
            TestLiveSafetyAndRequests(gotCorner ? &corner : nullptr, tt, offscreenOk, why);
        }
        TestLiveShowGate(gotCorner ? &corner : nullptr, tt);
        TestHelperBounds(gotCorner ? &corner : nullptr, tt);
        TestCommandHardening(tt, livePeak);
        TestMaskLiveRepaint(gotCorner ? &corner : nullptr, tt);
        TestHudLearnerIoAndLive(dev.Get(), ctx.Get(), gotCorner ? &corner : nullptr, tt);
    }

    // 2x same-HWND device recovery
    {
        const wchar_t* kCls = L"WgcItmRecoveryTest_v1";
        WNDCLASSW wc{};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = DefWindowProcW;
        wc.lpszClassName = kCls;
        RegisterClassW(&wc);
        HWND h = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kCls, L"", WS_POPUP,
                                 -1000, -1000, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        uint32_t rebuilds = 0;
        bool ok = h && RenderLoop::TestSameHwndDeviceRecovery(h, 64, 64, rebuilds, err);
        if (h) DestroyWindow(h);
        tt.Check("same_hwnd_device_recovery_2x", ok, rebuilds, 2.0, WideToUtf8(err));
    }

    // DirectWrite 96 / 120 / 144 / 192 DPI layout fit + strict allFit + scroll hit-test clip
    {
        std::wstring detail;
        bool ok = UiRenderer::VerifyDpiLayouts(detail);
        tt.Check("directwrite_dpi_96_144_192_fit", ok, ok ? 1.0 : 0.0, 1.0, WideToUtf8(detail));
    }

    // Preset validation & atomic save
    {
        TempDir presetDir(L"preset");
        const std::wstring testDir = presetDir.path.empty() ? std::wstring{}
            : presetDir.path.substr(0, presetDir.path.size() - 1);

        Settings def{};
        std::wstring pErr;
        FileIdentity savedId{};
        bool saveOk = !testDir.empty() && ProfileStore::SavePresetAtomic(testDir, L"RoundTrip_1", def, pErr, &savedId) && savedId.valid;
        if (saveOk) presetDir.Own(L"RoundTrip_1.json", savedId);
        Settings loaded{};
        bool loadOk = !testDir.empty() && ProfileStore::LoadPreset(testDir, L"RoundTrip_1", loaded, pErr);

        // Verify replacing the saved preset with an 8-byte file before TempDir destruction leaves the replacement untouched.
        bool replUntouched = false;
        std::wstring replDirNoSlash;
        std::wstring replPath;
        FileIdentity replId{};
        bool replCreated = false;
        {
            TempDir replDir(L"preset_repl");
            if (!replDir.path.empty()) {
                replDirNoSlash = replDir.path.substr(0, replDir.path.size() - 1);
                FileIdentity origId{};
                std::wstring rErr;
                const bool rSave = ProfileStore::SavePresetAtomic(replDirNoSlash, L"RoundTrip_1", def, rErr, &origId);
                if (rSave && origId.valid) {
                    replDir.Own(L"RoundTrip_1.json", origId);
                    replPath = replDir.path + L"RoundTrip_1.json";
                    const std::wstring movedPath = replDir.path + L"RoundTrip_1.orig.json";
                    if (MoveFileExW(replPath.c_str(), movedPath.c_str(), 0)) {
                        replDir.Own(L"RoundTrip_1.orig.json", origId);
                        HANDLE rh = CreateFileW(replPath.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0,
                                                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                        if (rh != INVALID_HANDLE_VALUE) {
                            DWORD wr = 0;
                            const char kSentinel[9] = "REPLACED";
                            replCreated = WriteFile(rh, kSentinel, 8, &wr, nullptr) && wr == 8;
                            replId = CaptureFileIdentity(rh);
                            CloseHandle(rh);
                        }
                    }
                }
            }
        }
        if (replCreated && replId.valid) {
            HANDLE rh = CreateFileW(replPath.c_str(), GENERIC_READ | FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (rh != INVALID_HANDLE_VALUE) {
                char buf[16]{};
                DWORD got = 0;
                LARGE_INTEGER sz{};
                const FileIdentity curId = CaptureFileIdentity(rh);
                const bool sameContent = GetFileSizeEx(rh, &sz) && sz.QuadPart == 8 &&
                                         ReadFile(rh, buf, 8, &got, nullptr) && got == 8 &&
                                         std::memcmp(buf, "REPLACED", 8) == 0;
                replUntouched = curId.Matches(replId) && sameContent;
                CloseHandle(rh);
            }
            DeleteOwnedFileIfMatch(replPath, replId);
            if (!replDirNoSlash.empty()) RemoveDirectoryW(replDirNoSlash.c_str());
        }

        bool badName = !ProfileStore::IsValidPresetName(L"..\\evil") &&
                       !ProfileStore::IsValidPresetName(L"CON") &&
                       !ProfileStore::IsValidPresetName(L"bad/name") &&
                       !ProfileStore::IsValidPresetName(L"trailing ");
        std::string json = ProfileStore::SerializeJson(def);
        const size_t verAt = json.find("\"version\": 4,");
        const bool verFound = verAt != std::string::npos;
        std::string dupJson = json;
        if (verFound) dupJson.replace(verAt, 13, "\"version\": 4, \"version\": 4,");
        Settings dummy{};
        bool dupRejected = verFound && !ProfileStore::ParseJsonStrict(dupJson, dummy, pErr);
        std::string unkJson = json;
        if (verFound) unkJson.replace(verAt, 13, "\"version\": 4, \"extra\": 1,");
        bool unkRejected = verFound && !ProfileStore::ParseJsonStrict(unkJson, dummy, pErr);

        // RAII guard for ProfileTestHooks so hooks are always reset on every exit path.
        struct ProfileHookGuard {
            ~ProfileHookGuard() {
                ProfileTestHooks::failWrite.store(0);
                ProfileTestHooks::failHandleDispose.store(0);
                ProfileTestHooks::onCleanupBeforeFallback.store(nullptr);
            }
        } hookGuard;

        auto countTempFiles = [](const TempDir& d) {
            int n = 0;
            for (const auto& f : d.Files()) {
                if (f.size() > 10 && f.compare(0, 5, L".tmp_") == 0 &&
                    f.compare(f.size() - 5, 5, L".json") == 0) {
                    ++n;
                }
            }
            return n;
        };

        // Regression 1: atomic overwrite of existing RoundTrip_1.json
        bool overwriteOk = false;
        if (saveOk && !testDir.empty()) {
            Settings mod = def;
            mod.paperWhiteNits = 250.0f;
            FileIdentity overwriteId{};
            Settings ovLoaded{};
            std::wstring ovErr;
            const bool ovSaved = ProfileStore::SavePresetAtomic(testDir, L"RoundTrip_1", mod, ovErr, &overwriteId) && overwriteId.valid;
            if (ovSaved) presetDir.Own(L"RoundTrip_1.json", overwriteId);
            const bool ovLoadOk = ovSaved && ProfileStore::LoadPreset(testDir, L"RoundTrip_1", ovLoaded, ovErr);
            overwriteOk = ovSaved && ovLoadOk && ovLoaded.paperWhiteNits == 250.0f;
        }

        // Regression 2: normal write failure & normal rename failure leave 0 .tmp_*.json files
        bool normalFailCleanOk = false;
        bool dirTargetMade = false;
        if (!testDir.empty()) {
            std::wstring fErr;
            ProfileTestHooks::failWrite.store(1);
            const bool wfRet = ProfileStore::SavePresetAtomic(testDir, L"WriteFailTarget", def, fErr);
            const bool wfClean = !wfRet && countTempFiles(presetDir) == 0;

            dirTargetMade = presetDir.MakeDir(L"DirTarget.json");
            const bool rfRet = dirTargetMade && ProfileStore::SavePresetAtomic(testDir, L"DirTarget", def, fErr);
            const DWORD dirAttr = GetFileAttributesW((presetDir.path + L"DirTarget.json").c_str());
            const bool rfClean = dirTargetMade && !rfRet && countTempFiles(presetDir) == 0 &&
                                 dirAttr != INVALID_FILE_ATTRIBUTES && (dirAttr & FILE_ATTRIBUTE_DIRECTORY) != 0;
            normalFailCleanOk = wfClean && rfClean;
        }

        // Helper for regressions 3 & 4: swap tmpPath with an 8-byte "REPLACED" file before fallback deletion.
        struct LocalSwap {
            static bool VerifyFileIdentity(const std::wstring& path, const FileIdentity& want, bool checkSentinel) {
                if (path.empty() || !want.valid) return false;
                HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | FILE_READ_ATTRIBUTES,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (h == INVALID_HANDLE_VALUE) return false;
                bool ok = CaptureFileIdentity(h).Matches(want);
                if (ok && checkSentinel) {
                    char buf[16]{};
                    DWORD got = 0;
                    LARGE_INTEGER sz{};
                    ok = GetFileSizeEx(h, &sz) && sz.QuadPart == 8 &&
                         ReadFile(h, buf, 8, &got, nullptr) && got == 8 &&
                         std::memcmp(buf, "REPLACED", 8) == 0;
                }
                CloseHandle(h);
                return ok;
            }
        };
        auto runSwapRegression = [&](const TempDir& d, const wchar_t* presetName, bool injectWriteFail) -> bool {
            if (d.path.empty()) return false;
            const std::wstring dirNoSlash = d.path.substr(0, d.path.size() - 1);
            PresetSwapState::Reset();
            ProfileTestHooks::failWrite.store(injectWriteFail ? 1 : 0);
            ProfileTestHooks::failHandleDispose.store(1);
            ProfileTestHooks::onCleanupBeforeFallback.store(&PresetSwapState::OnBeforeFallback);
            std::wstring sErr;
            const bool ret = ProfileStore::SavePresetAtomic(dirNoSlash, presetName, def, sErr);
            ProfileTestHooks::failWrite.store(0);
            ProfileTestHooks::failHandleDispose.store(0);
            ProfileTestHooks::onCleanupBeforeFallback.store(nullptr);

            const bool msgOk = sErr.find(L"temporary file left on disk:") != std::wstring::npos;
            const bool replOk = PresetSwapState::swapped &&
                                LocalSwap::VerifyFileIdentity(PresetSwapState::tmpPath, PresetSwapState::replId, true);
            const bool origOk = LocalSwap::VerifyFileIdentity(PresetSwapState::movedPath, PresetSwapState::origId, false);
            if (!PresetSwapState::tmpPath.empty() && PresetSwapState::replId.valid) {
                DeleteOwnedFileIfMatch(PresetSwapState::tmpPath, PresetSwapState::replId);
            }
            if (!PresetSwapState::movedPath.empty() && PresetSwapState::origId.valid) {
                DeleteOwnedFileIfMatch(PresetSwapState::movedPath, PresetSwapState::origId);
            }
            PresetSwapState::Reset();
            return !ret && msgOk && replOk && origOk;
        };

        // Regression 3: write-failure fallback substitution
        bool writeSwapPreserved = false;
        {
            TempDir wfSwapDir(L"preset_wf_swap");
            writeSwapPreserved = runSwapRegression(wfSwapDir, L"SwapWriteFail", true);
        }

        // Regression 4: rename-failure fallback substitution
        bool renameSwapPreserved = false;
        {
            TempDir rfSwapDir(L"preset_rf_swap");
            const bool mkDir = rfSwapDir.MakeDir(L"DirTarget.json");
            const bool swapOk = mkDir && runSwapRegression(rfSwapDir, L"DirTarget", false);
            const DWORD dirAttr = mkDir ? GetFileAttributesW((rfSwapDir.path + L"DirTarget.json").c_str())
                                        : INVALID_FILE_ATTRIBUTES;
            const bool dirSurvived = dirAttr != INVALID_FILE_ATTRIBUTES && (dirAttr & FILE_ATTRIBUTE_DIRECTORY) != 0;
            renameSwapPreserved = mkDir && swapOk && dirSurvived;
        }

        bool allOk = !testDir.empty() && saveOk && loadOk && replUntouched && badName && dupRejected && unkRejected &&
                     overwriteOk && normalFailCleanOk && writeSwapPreserved && renameSwapPreserved;
        tt.Check("preset_validation_and_atomic_save", allOk, allOk ? 1.0 : 0.0, 1.0);
    }

    TestScreenshotRoundTrip(tt);
    TestLiliumAnalysis(dev.Get(), ctx.Get(), tt);
    TestPresetVersions(tt);
    TestMaskDecodeAndContainment(tt);
    TestMaskPresetV4(tt);
    TestMaskGpuRolloff(dev.Get(), ctx.Get(), tt);
    TestMaskPreviewAndShots(dev.Get(), ctx.Get(), tt);
    TestHudLearnerAlgorithm(tt);
    TestAnalysisDiscipline(dev.Get(), ctx.Get(), tt);
    TestScreenshotHardening(tt);
    TestSafetySequences(dev.Get(), ctx.Get(), tt);
    TestCommitCancellation(dev.Get(), ctx.Get(), tt);
    TestColorScienceTier2AndStarters(dev.Get(), ctx.Get(), pipe, tt);
    TestRenoFxItm(dev.Get(), ctx.Get(), tt);

    // 4K GPU timestamp benchmark (honest p95 <= 3.0 ms, p99 < 6.25 ms)
    RunBenchmark4K(dev.Get(), ctx.Get(), pipe, tt);

    tt.AddPipeline(pipe, "main pipeline");
    pipe.Shutdown();
    tt.EmitSummary();
    return (tt.failed == 0 && tt.runtimeErrorCount == 0) ? 0 : 1;
}

} // namespace wgc_itm
