#pragma once

#include "common.h"
#include "capture.h"
#include "presenter.h"
#include "gpu_pipeline.h"
#include "analysis_hud.h"
#include "screenshot.h"

namespace wgc_itm {

class LearnHudWorker;

// Session peaks folded from every completed analysis readback of the current reset epoch.
struct SessionPeaks {
    float maxCll = 0.0f;
    float maxFall = 0.0f;
    bool hasLatest = false;
    LiliumMetrics latest{};
};
void FoldAnalysisSamples(const std::vector<AnalysisSample>& samples, uint32_t epoch, SessionPeaks& peaks);

// Attachment-scoped memory of a safety result that could not be read. It clears only on a
// validation of the current generation for a frame submitted after the failure.
struct SafetyLatch {
    bool unresolved = false;
    uint64_t unresolvedFromFrame = 0; // first submission allowed to clear it

    bool MarkFailed(uint64_t lastSubmission) { // true when newly set
        unresolvedFromFrame = lastSubmission + 1;
        const bool fresh = !unresolved;
        unresolved = true;
        return fresh;
    }
    // Teardown: the last chance to keep a lost result before the resources go away.
    bool AbsorbTeardown(const SafetyReadResult& last, uint64_t lastSubmission) {
        return last.failed && last.status != SafetyReadStatus::Bypass && MarkFailed(lastSubmission);
    }
    void Validate(const SafetyReadResult& r, uint64_t activeGeneration) {
        if (r.status == SafetyReadStatus::ValidatedSdr && !r.failed && r.generation == activeGeneration &&
            r.submittedFrame >= unresolvedFromFrame) {
            unresolved = false;
        }
    }
    void Clear() { unresolved = false; unresolvedFromFrame = 0; }
};

// Device-recovery retry debt is forgiven only after uninterrupted validated presentation.
struct StabilityClock {
    double sinceMs = 0.0;
    void Break() { sinceMs = 0.0; }
    void Validated(double nowMs) {
        if (sinceMs <= 0.0) sinceMs = nowMs;
    }
    bool Stable(double nowMs, double neededMs = 10000.0) const {
        return sinceMs > 0.0 && nowMs - sinceMs >= neededMs;
    }
};

struct RenderDeviceBundle {
    ComPtr<IDXGIFactory5> factory;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    LUID adapterLuid{};
    bool valid = false;
};

class RenderLoop {
public:
    explicit RenderLoop(std::shared_ptr<AppSharedState> shared, ScreenshotWorker* shots = nullptr,
                        LearnHudWorker* learn = nullptr);
    ~RenderLoop();
    RenderLoop(const RenderLoop&) = delete;
    RenderLoop& operator=(const RenderLoop&) = delete;

    bool Start();
    void SignalStop();
    HANDLE ThreadHandle() const { return thread_; }

    // Reusable offscreen transport verifier (used by --selftest, --smoke-ms, and optional Studio diagnostic button).
    static bool RunOffscreenTransportCheck(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                           IDXGIFactory5* factory, const OutputInfo& targetOut,
                                           uint32_t& outMatchedTrunc, uint32_t& outMatchedNearest,
                                           double& outMaxCodeErr, std::wstring& outErr);

    // Fault-injection / recovery verification helper for --selftest
    static bool TestSameHwndDeviceRecovery(HWND testHwnd, uint32_t width, uint32_t height,
                                           uint32_t& outRebuilds, std::wstring& outErr);
    static bool TestNoexceptTeardownAllocFailure(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                                                 std::wstring& outErr);

private:
    static DWORD WINAPI ThreadProc(LPVOID param);
    void Run();

    bool CreateDeviceForAdapter(const LUID& luid, RenderDeviceBundle& out, std::wstring& outErr);
    bool CheckAndHandleDeviceLost(const wchar_t* stage, HRESULT hr);
    void TearDownGpuObjects(bool keepDevice) noexcept;
    void RecordError(const wchar_t* msg, HRESULT hr = S_OK, bool injected = false) noexcept;
    void RecordError(const std::wstring& msg, HRESULT hr = S_OK, bool injected = false) noexcept {
        RecordError(msg.c_str(), hr, injected);
    }
    void NoteError(const wchar_t* msg) noexcept { // already counted by the pipeline
        try {
            if (msg) lastErrorMsg_.assign(msg);
        } catch (...) {}
    }
    void NoteError(const std::wstring& msg) noexcept { NoteError(msg.c_str()); }
    void PublishTelemetry(const GeometryCommand& geom, bool bypassLatched,
                          const StateRecord& st, bool hasSt, const GpuTimingSnapshot& timing,
                          int mediaMode, double mediaAgeMs);
    void UpdateArrivalStats(double nowMs);
    bool PostHost(UINT msg, WPARAM wp, LPARAM lp);
    void LatchBypass();
    void PollSafety();
    void ApplySafety(const SafetyReadResult& r);
    void MarkSafetyUnresolved(uint64_t failedSub = 0);
    void NotifyUnresolved();
    void PollScreenshot(bool block) noexcept;
    void TakeShotRequest();
    bool ShotIsCurrent() const;
    void CancelShot(const wchar_t* reason);
    void DropShotRequests(const wchar_t* reason);
    void DrainAnalysis(bool block) noexcept;
    void UpdateAnalysisHud(double nowMs);
    void ReportMask(uint64_t contentId, bool uploadFailed) noexcept;
    void PollLearn();
    void ReleaseLearn() noexcept; // everything sampling holds here, on the GPU and off it
    void DropUnsafeLearn() noexcept; // the same, and counts the samples nothing has proven to be SDR
    bool LearnSampleDue() const;
    void NoteLearnFrame(const PipelineRunResult& r); // after a frame that was to be sampled
    void PublishLearnReport();
    void SampleMaskProbe();
    bool CreatePresenter(const GeometryCommand& geom, bool wantTearing, HRESULT& outHr, std::wstring& outErr);
    void CountPresenterFailure();

    std::shared_ptr<AppSharedState> shared_;
    HANDLE thread_ = nullptr;

    RenderDeviceBundle gpuDev_;
    WindowCapture capture_;
    HdrPresenter presenter_;
    GpuPipeline pipeline_;

    uint64_t activeGen_ = 0;
    uint32_t frameIndex_ = 0;
    uint32_t epoch_ = 1;
    uint64_t lastSettingsVersion_ = 0;
    Settings lastSettings_{};
    MaskFrameState lastMask_{};       // read together with lastSettings_
    uint64_t maskDeviceSerial_ = 0;   // one per pipeline Init: upload results are per device
    uint64_t maskReportedId_ = 0;
    bool maskReportedFailed_ = false;
    bool hasRawFrame_ = false;
    bool pendingFrameRender_ = false;
    bool pendingFrameFresh_ = false;
    float pendingFrameDtSec_ = 0.0f;
    bool pendingSettingsRepaint_ = false;
    bool resetPrevStatePending_ = true;
    bool resetAdaptPending_ = false;
    float lastEffectivePeakCap_ = 0.0f; // limit the current generation is being rendered with
    bool waitingFirstValidFrame_ = false;
    double primingStartMs_ = 0.0;
    double lastValidConsumeMs_ = 0.0;
    double lastFrameTimestampMs_ = 0.0;
    uint64_t lastSeenCallbacks_ = 0;
    double lastCallbackGrowthMs_ = 0.0;
    double lastSourceRelSec_ = -1.0;
    bool hasLastSourceRel_ = false;
    double lastMediaPollMs_ = 0.0;
    int lastMediaMode_ = -1;
    double lastMediaAgeMs_ = 0.0;

    bool recovering_ = false;
    uint32_t recoveryAttempt_ = 0;
    double nextRecoverMs_ = 0.0;
    StabilityClock stability_;
    bool deviceRecovery_ = false; // from a device loss until a device is created again
    bool occludedPrimingSent_ = false;
    double occludedPrimingStartMs_ = 0.0;

    // [P1-2] Bounded non-device-lost retries per unchanged geometry
    uint32_t presFailCount_ = 0;
    uint32_t lastFailW_ = 0;
    uint32_t lastFailH_ = 0;
    double nextPresRetryMs_ = 0.0;

    // Consecutive Present() failures (not occlusion / device loss / tearing fallback)
    uint32_t presentFailCount_ = 0;
    double nextPresentRetryMs_ = 0.0;

    uint64_t presentedCount_ = 0;
    uint64_t occludedCount_ = 0;
    uint64_t lastErrorHash_ = 0;
    std::wstring lastErrorMsg_;
    std::wstring transportStatus_ = L"Verified Gamma 2.2 + live SDR white";

    std::array<double, 64> arrivalDeltas_{};
    size_t arrivalCount_ = 0;
    size_t arrivalWrite_ = 0;
    double lastArrivalMs_ = 0.0;
    double lastFrameIntervalMs_ = 0.0;
    double lastQpcMinusRelMs_ = 0.0;
    std::atomic<bool> localCancel_{false};

    // Safety latch scoped to one explicit attachment; survives rebuilds and resource loss.
    bool attachmentBypassLatched_ = false;
    uint64_t latchAttachId_ = 0;
    uint64_t pipelineAttachId_ = 0;
    uint64_t bypassReportedGen_ = 0;

    // A safety result that could not be read withholds visibility until a later frame
    // validates as SDR (or an explicit new attach).
    SafetyLatch safety_;
    uint64_t submissionSerial_ = 0;
    uint64_t unresolvedNotifiedGen_ = 0;
    double repaintRetryAtMs_ = 0.0;

    // Output identity the current resources were built for
    std::wstring builtDeviceName_;
    uint32_t builtWhiteLevel_ = 0;

    // Presentation: the requested mode vs. the effective one after a tearing failure.
    bool tearingFallbackLatched_ = false;
    bool lastRequestedLowLatency_ = true;
    uint64_t presenterCreates_ = 0;
    double permitWaitSinceMs_ = 0.0;
    bool presenterFailureInjected_ = false;

    // Screenshot: one request being served, and the settings of the pixels already copied.
    ScreenshotWorker* shots_ = nullptr;
    ScreenshotRequest activeShot_{};
    bool shotActive_ = false;
    double shotSinceMs_ = 0.0;
    ShotRequest shotRequest_{};
    ByteReservation shotReservation_;

    // Analysis overlay
    AnalysisHud hud_;
    std::wstring lastHudText_;
    double lastHudMs_ = 0.0;
    uint32_t hudSerialUploaded_ = 0;
    uint32_t analysisEpoch_ = 1;
    SessionPeaks peaks_{};
    std::vector<AnalysisSample> samples_;
    float effectiveHudPeak_ = 1207.0f;

    // Learn HUD: the recording being sampled, 0 almost always.
    LearnHudWorker* learn_ = nullptr;
    uint64_t learnRun_ = 0;
    bool learnFailed_ = false;
    double learnDueRelSec_ = -1.0; // source time from which the next sample may be taken
    std::vector<uint16_t> learnTexels_;
    LearnRenderReport learnReport_{};  // of learnRun_; published whenever it changes
    uint64_t learnUnsafeBase_ = 0;     // GpuPipeline::LearnUnsafeDrops() already counted

    AppSharedState::MaskProbeSample maskProbe_{}; // --selftest: the frame about to be presented

    friend struct RenderLoopProbe; // --selftest
};

} // namespace wgc_itm
