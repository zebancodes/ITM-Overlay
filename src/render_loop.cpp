#include "render_loop.h"
#include "display.h"
#include "hud_learner.h"

#include <winrt/base.h>
#include <DirectXPackedVector.h>

namespace wgc_itm {

namespace {

uint64_t HashString(const std::wstring& s) {
    uint64_t h = 14695981039346656037ull;
    for (wchar_t c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ull;
    }
    return h;
}

double ComputePercentile(std::vector<double> vals, double p) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    size_t idx = static_cast<size_t>(std::clamp(p, 0.0, 1.0) * static_cast<double>(vals.size() - 1));
    return vals[idx];
}

constexpr uint32_t kRecoveryDelaysMs[3] = { 200u, 500u, 1000u };
constexpr uint32_t kPresRetryDelaysMs[3] = { 100u, 250u, 500u };

} // namespace

void FoldAnalysisSamples(const std::vector<AnalysisSample>& samples, uint32_t epoch, SessionPeaks& peaks) {
    for (const AnalysisSample& s : samples) {
        if (s.epoch != epoch) continue; // submitted before an attach or Reset Session Max
        peaks.maxCll = std::max(peaks.maxCll, s.metrics.maxCll);
        peaks.maxFall = std::max(peaks.maxFall, s.metrics.meanY);
        peaks.latest = s.metrics;
        peaks.hasLatest = true;
    }
}

RenderLoop::RenderLoop(std::shared_ptr<AppSharedState> shared, ScreenshotWorker* shots, LearnHudWorker* learn)
    : shared_(std::move(shared)), shots_(shots), learn_(learn) {
    try {
        samples_.reserve(GpuPipeline::kAnalysisBacklogCap);
    } catch (const std::bad_alloc&) {}
}

RenderLoop::~RenderLoop() {
    SignalStop();
    if (thread_) {
        WaitForSingleObject(thread_, INFINITE);
        SafeCloseHandle(thread_);
    }
}

bool RenderLoop::Start() {
    if (thread_) return true;
    thread_ = CreateThread(nullptr, 0, &RenderLoop::ThreadProc, this, 0, nullptr);
    return thread_ != nullptr;
}

void RenderLoop::SignalStop() {
    localCancel_.store(true, std::memory_order_release);
    if (shared_ && shared_->renderCmdEvent) {
        SetEvent(shared_->renderCmdEvent);
    }
}

DWORD WINAPI RenderLoop::ThreadProc(LPVOID param) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    {
        static_cast<RenderLoop*>(param)->Run();
    }
    winrt::uninit_apartment();
    return 0;
}

bool RenderLoop::CreateDeviceForAdapter(const LUID& luid, RenderDeviceBundle& out, std::wstring& outErr) {
    out = {};
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(out.factory.GetAddressOf()));
    if (FAILED(hr) || !out.factory) {
        outErr = L"CreateDXGIFactory1(IDXGIFactory5) failed";
        return false;
    }

    ComPtr<IDXGIAdapter1> chosen;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (out.factory->EnumAdapters1(i, a.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        if (FAILED(a->GetDesc1(&d))) continue;
        if (d.AdapterLuid.LowPart == luid.LowPart && d.AdapterLuid.HighPart == luid.HighPart) {
            chosen = a;
            break;
        }
    }
    if (!chosen) {
        outErr = L"Target adapter LUID not found";
        return false;
    }

    D3D_FEATURE_LEVEL reqLevels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;
    hr = D3D11CreateDevice(
        chosen.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        reqLevels,
        static_cast<UINT>(std::size(reqLevels)),
        D3D11_SDK_VERSION,
        out.device.GetAddressOf(),
        &gotLevel,
        out.ctx.GetAddressOf());
    if (FAILED(hr) || !out.device || !out.ctx || gotLevel < D3D_FEATURE_LEVEL_11_0) {
        outErr = L"D3D11CreateDevice FL 11_0+ failed";
        return false;
    }

    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(out.ctx.As(&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    out.adapterLuid = luid;
    out.valid = true;
    return true;
}

bool RenderLoop::CheckAndHandleDeviceLost(const wchar_t* stage, HRESULT hr) {
    // [P1-5] Support test-only device-loss injection on the real RenderLoop path.
    const bool injected = shared_->testInjectDeviceLossOnce.exchange(false, std::memory_order_acq_rel);
    if (injected) {
        hr = DXGI_ERROR_DEVICE_RESET;
    }
    HRESULT reason = S_OK;
    if (gpuDev_.device) {
        reason = gpuDev_.device->GetDeviceRemovedReason();
    }
    if (!IsDeviceLostHr(hr) && !IsDeviceLostHr(reason) && SUCCEEDED(reason)) {
        return false;
    }
    HRESULT code = FAILED(reason) ? reason : hr;
    RecordError(std::wstring(L"Device lost during ") + stage, code, injected);

    // [P1-5] Tell host to hide and enter Recovering BEFORE tearing down GPU objects.
    HWND host = shared_->hostHwnd.load(std::memory_order_acquire);
    if (host && activeGen_ != 0) {
        PostMessageW(host, kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 7 /* recovering */);
    }
    TearDownGpuObjects(false);
    deviceRecovery_ = true;
    if (recoveryAttempt_ < 3) {
        nextRecoverMs_ = QpcNowMs() + kRecoveryDelaysMs[recoveryAttempt_++];
        recovering_ = true;
    } else if (host && activeGen_ != 0) {
        PostMessageW(host, kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 2 /* fault */);
    }
    return true;
}

void RenderLoop::TearDownGpuObjects(bool keepDevice) noexcept {
    capture_.Stop();
    if (pipeline_.IsInitialized()) {
        // Persist a positive or unreadable safety result before the resources go away.
        pipeline_.TestFailSafetyReads(shared_->testInjectSafetyReadFail.load(std::memory_order_acquire) != 0);
        const SafetyReadResult last = pipeline_.FlushSafety();
        if (pipelineAttachId_ != 0 && pipelineAttachId_ == latchAttachId_) {
            if (last.status == SafetyReadStatus::Bypass) {
                LatchBypass();
            } else if (safety_.AbsorbTeardown(last, submissionSerial_)) {
                unresolvedNotifiedGen_ = 0;
            }
        }
        PollScreenshot(true); // a frame already copied for a screenshot is still delivered
        DrainAnalysis(true);  // no completed frame's peak is dropped
        ReportMask(0, false); // an upload result says nothing about the next device
    }
    shotReservation_.Release();
    lastHudText_.clear();
    if (attachmentBypassLatched_ || safety_.unresolved) DropUnsafeLearn();
    else ReleaseLearn();
    pipeline_.Shutdown();
    presenter_.Shutdown(gpuDev_.ctx.Get());
    hasRawFrame_ = false;
    pendingFrameRender_ = false;
    pendingFrameFresh_ = false;
    pendingSettingsRepaint_ = false;
    occludedPrimingSent_ = false;

    if (!keepDevice) {
        if (gpuDev_.ctx) {
            gpuDev_.ctx->ClearState();
            gpuDev_.ctx->Flush();
        }
        gpuDev_.ctx.Reset();
        gpuDev_.device.Reset();
        gpuDev_.factory.Reset();
        gpuDev_.valid = false;
    }
}

// Every occurrence is counted first (strictly noexcept); diagnostic text is best effort.
void RenderLoop::RecordError(const wchar_t* msg, HRESULT, bool injected) noexcept {
    if (shared_) {
        (injected ? shared_->injectedErrorCount : shared_->errorCount).fetch_add(1, std::memory_order_relaxed);
    }
    try {
        if (msg) lastErrorMsg_.assign(msg);
        else lastErrorMsg_.clear();
    } catch (...) {}
}

bool RenderLoop::PostHost(UINT msg, WPARAM wp, LPARAM lp) {
    HWND host = shared_->hostHwnd.load(std::memory_order_acquire);
    return host && PostMessageW(host, msg, wp, lp) != FALSE;
}

// Report a positive safety result once per generation, independently of drawing or Present.
// Delivery is recorded only when the post succeeded, so a failed post is retried.
void RenderLoop::LatchBypass() {
    attachmentBypassLatched_ = true;
    DropUnsafeLearn();
    stability_.Break();
    if (activeGen_ != 0 && bypassReportedGen_ != activeGen_) {
        if (PostHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 5 /* native HDR latched */)) {
            bypassReportedGen_ = activeGen_;
        } else {
            RecordError(L"Safety notification could not be posted");
        }
    }
}

void RenderLoop::MarkSafetyUnresolved(uint64_t failedSub) {
    stability_.Break();
    const uint64_t sub = (failedSub != 0) ? failedSub : submissionSerial_;
    if (safety_.MarkFailed(sub)) unresolvedNotifiedGen_ = 0; // only a later frame resolves it
    if (learnRun_ != 0) DropUnsafeLearn();
    if (!waitingFirstValidFrame_) {
        waitingFirstValidFrame_ = true;
        primingStartMs_ = QpcNowMs();
    }
    repaintRetryAtMs_ = QpcNowMs() + 100.0;
}

void RenderLoop::NotifyUnresolved() {
    if (!safety_.unresolved || activeGen_ == 0 || unresolvedNotifiedGen_ == activeGen_) return;
    if (PostHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 9 /* safety unknown: hide */)) {
        unresolvedNotifiedGen_ = activeGen_;
    } else {
        RecordError(L"Safety notification could not be posted");
    }
}

void RenderLoop::ApplySafety(const SafetyReadResult& r) {
    if (pipelineAttachId_ != latchAttachId_) return; // result of an earlier attachment
    if (r.status == SafetyReadStatus::Bypass) {
        attachmentBypassLatched_ = true;
    } else if (r.failed) {
        MarkSafetyUnresolved(r.failedSubmission ? r.failedSubmission : submissionSerial_);
    } else {
        safety_.Validate(r, activeGen_); // wrong-generation or too-early results are rejected
    }
}

void RenderLoop::PollSafety() {
    if (pipeline_.IsInitialized()) {
        pipeline_.TestFailSafetyReads(shared_->testInjectSafetyReadFail.load(std::memory_order_acquire) != 0);
        ApplySafety(pipeline_.PollStateStaging(true));
    }
    if (attachmentBypassLatched_) LatchBypass();
    NotifyUnresolved();
}

void RenderLoop::TakeShotRequest() {
    if (shotActive_ || pipeline_.ShotPending()) return;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    if (shared_->shotRequests.empty()) return;
    activeShot_ = shared_->shotRequests.front();
    shared_->shotRequests.pop_front();
    shotActive_ = true;
    shotSinceMs_ = QpcNowMs();
}

bool RenderLoop::ShotIsCurrent() const {
    return activeShot_.panicEpoch == shared_->panicEpoch.load(std::memory_order_acquire) &&
           activeShot_.generation == shared_->activeGeneration.load(std::memory_order_acquire) &&
           activeShot_.attachmentId == shared_->activeAttachId.load(std::memory_order_acquire);
}

void RenderLoop::CancelShot(const wchar_t* reason) {
    if (!shotActive_) return;
    shotActive_ = false;
    SetShotStatus(*shared_, reason, 8000.0, true);
}

void RenderLoop::DropShotRequests(const wchar_t* reason) {
    CancelShot(reason);
    bool dropped = false;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        dropped = !shared_->shotRequests.empty();
        shared_->shotRequests.clear();
    }
    if (dropped) SetShotStatus(*shared_, reason, 8000.0, true);
}

// Collects the copy of an already authorized frame and hands it to the encoder.
void RenderLoop::PollScreenshot(bool block) noexcept {
    bool injected = false;
    try {
        ShotSurfaces surfaces;
        const ShotPoll r = pipeline_.PollShot(surfaces, block);
        if (shared_ && shared_->testInjectShotAllocFailOnce.exchange(false, std::memory_order_acq_rel)) {
            injected = true;
            throw std::bad_alloc();
        }
        if (r == ShotPoll::Failed) {
            shotReservation_.Release();
            NoteError(L"Screenshot readback failed");
            SetShotStatus(*shared_, L"Screenshot failed: GPU readback error", 12000.0, true);
            return;
        }
        if (r == ShotPoll::Idle) shotReservation_.Release(); // nothing staged: give the bytes back
        if (r != ShotPoll::Ready) return;
        auto job = std::make_unique<ShotJob>();
        job->req = shotRequest_;
        job->surfaces = std::move(surfaces);
        job->reservation = std::move(shotReservation_);
        SetShotStatus(*shared_, L"Encoding...", 60000.0, false);
        if (!shots_ || !shots_->Submit(std::move(job))) {
            shared_->shotRejectedCount.fetch_add(1, std::memory_order_relaxed);
            SetShotStatus(*shared_, L"Screenshot dropped: encoder queue is full", 12000.0, true);
        }
    } catch (...) {
        shotReservation_.Release();
        RecordError(L"Out of memory preparing a screenshot", E_FAIL, injected);
        if (shared_) SetShotStatus(*shared_, L"Screenshot failed: out of memory", 12000.0, true);
    }
}

void RenderLoop::DrainAnalysis(bool block) noexcept {
    bool injected = false;
    try {
        samples_.clear();
        if (shared_ && shared_->testInjectDrainAllocFailOnce.exchange(false, std::memory_order_acq_rel)) {
            injected = true;
            throw std::bad_alloc();
        }
        if (!pipeline_.PollAnalysisStaging(samples_, block) || attachmentBypassLatched_) return;
        FoldAnalysisSamples(samples_, analysisEpoch_, peaks_);
    } catch (...) {
        RecordError(L"Out of memory draining analysis metrics", E_FAIL, injected);
    }
}

void RenderLoop::UpdateAnalysisHud(double nowMs) {
    if (!pipeline_.IsInitialized()) return;
    DrainAnalysis(false);
    if (!lastSettings_.analysisOverlay || !peaks_.hasLatest || !lastSettings_.showMetricsHud) return;
    if (pipeline_.HudTextureSerial() != hudSerialUploaded_) lastHudText_.clear(); // new texture
    if (nowMs - lastHudMs_ < 100.0) return;

    HudData d{};
    d.curve = lastSettings_.toneCurve;
    d.view = lastSettings_.preview;
    d.maskOverlay = lastMask_.draftPixels ? lastMask_.draftOverlay
                                          : lastMask_.overlay && lastMask_.pixels && !pipeline_.MaskUploadFailed();
    d.peakNits = effectiveHudPeak_;
    d.paperNits = lastSettings_.paperWhiteNits;
    d.sessionMaxCll = peaks_.maxCll;
    d.sessionMaxFall = peaks_.maxFall;
    d.hasMetrics = true;
    d.metrics = peaks_.latest;
    const std::wstring text = AnalysisHud::FormatText(d);
    if (text == lastHudText_) return;
    lastHudMs_ = nowMs;

    std::vector<uint8_t> rgba;
    std::wstring err;
    if (!hud_.Render(text, rgba, err)) {
        RecordError(err);
        return;
    }
    if (pipeline_.UploadHud(rgba.data(), kHudWidth * 4u)) {
        lastHudText_ = text;
        hudSerialUploaded_ = pipeline_.HudTextureSerial();
        // Repaint so even a completely static scene shows the new values at once.
        pendingSettingsRepaint_ = hasRawFrame_;
    }
}

void RenderLoop::ReportMask(uint64_t contentId, bool uploadFailed) noexcept {
    if (contentId == maskReportedId_ && uploadFailed == maskReportedFailed_) return;
    maskReportedId_ = contentId;
    maskReportedFailed_ = uploadFailed;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->maskRender = { contentId, maskDeviceSerial_, uploadFailed, shared_->maskRender.changes + 1 };
}

void RenderLoop::ReleaseLearn() noexcept {
    pipeline_.ReleaseLearn();
    std::vector<uint16_t>().swap(learnTexels_); // assigning an empty one would keep the memory
    shared_->testLearnResources.store(learnTexels_.capacity() != 0, std::memory_order_release);
}

// Every safety stop comes through here, so no sample is lost without being counted and none is counted twice.
void RenderLoop::DropUnsafeLearn() noexcept {
    if (learnRun_ == 0) {
        ReleaseLearn();
        return;
    }
    const uint64_t drops = pipeline_.LearnUnsafeDrops();
    const uint32_t lost = pipeline_.LearnPending() + static_cast<uint32_t>(drops - learnUnsafeBase_);
    if (lost == 0 && !pipeline_.HasLearnResources()) return;
    learnReport_.unsafeDropped += lost;
    learnUnsafeBase_ = drops;
    ReleaseLearn();
    try {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->learnRender = learnReport_;
    } catch (...) {}
}

// Hands finished samples to the analysis thread. Copies memory at most; never waits for the GPU or for that thread.
void RenderLoop::PollLearn() {
    if (learnRun_ == 0 || !pipeline_.HasLearnResources()) return;
    if (attachmentBypassLatched_ || safety_.unresolved) { // nothing it holds is known to be SDR
        DropUnsafeLearn();
        return;
    }
    const uint32_t mapped = learnReport_.mapped;
    uint32_t w = 0, h = 0;
    while (pipeline_.PollLearn(learnTexels_, w, h)) {
        ++learnReport_.mapped;
        bool queueFull = false;
        if (learn_ && learn_->Submit(learnRun_, std::move(learnTexels_), w, h, &queueFull)) {
            ++learnReport_.submitted;
            shared_->testLearnSamples.fetch_add(1, std::memory_order_relaxed);
        }
        learnReport_.queueFull += queueFull ? 1 : 0;
        learnTexels_ = learn_ ? learn_->TakeBuffer() : std::vector<uint16_t>{};
    }
    if (learnReport_.mapped != mapped || pipeline_.LearnUnsafeDrops() != learnUnsafeBase_) PublishLearnReport();
}

void RenderLoop::NoteLearnFrame(const PipelineRunResult& r) {
    ++learnReport_.eligible;
    if (r.learnQueued) ++learnReport_.queued;
    else if (!r.learnFailed && pipeline_.LearnPending() == GpuPipeline::kLearnRing) ++learnReport_.ringFull;
    learnReport_.failed = learnReport_.failed || r.learnFailed;
    PublishLearnReport();
}

void RenderLoop::PublishLearnReport() {
    const uint64_t drops = pipeline_.LearnUnsafeDrops();
    learnReport_.unsafeDropped += static_cast<uint32_t>(drops - learnUnsafeBase_);
    learnUnsafeBase_ = drops;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->learnRender = learnReport_;
}

// Paced by the capture's own timestamps, so neither a fast game nor a repaint adds samples.
bool RenderLoop::LearnSampleDue() const {
    return learnRun_ != 0 && learn_ && !learnFailed_ && pendingFrameFresh_ && !attachmentBypassLatched_ && !safety_.unresolved &&
           hasLastSourceRel_ && lastSourceRelSec_ >= learnDueRelSec_;
}

// --selftest: reads two pixels of the finished frame. Published only once that frame is presented.
void RenderLoop::SampleMaskProbe() {
    maskProbe_ = {};
    maskProbe_.contentId = pipeline_.DrawnMaskId();
    maskProbe_.draftId = pipeline_.DrawnDraftId();
    maskProbe_.revision = lastMask_.revision;
    maskProbe_.settingsVersion = lastSettingsVersion_;
    maskProbe_.leafMatches = maskProbe_.contentId == 0 || pipeline_.ResidentMaskLeaf() == lastSettings_.uiMaskFile;
    ComPtr<ID3D11Resource> res;
    ComPtr<ID3D11Texture2D> tex;
    presenter_.BackRtv()->GetResource(res.GetAddressOf());
    std::vector<uint16_t> px;
    uint32_t w = 0, h = 0;
    if (!res || FAILED(res.As(&tex)) || !pipeline_.ReadbackTexture(tex.Get(), px, w, h) || w < 4 || h < 1) return;
    for (int c = 0; c < 3; ++c) {
        const size_t row = static_cast<size_t>(h / 2) * w;
        maskProbe_.left[c] = DirectX::PackedVector::XMConvertHalfToFloat(px[(row + w / 4) * 4 + c]);
        maskProbe_.right[c] = DirectX::PackedVector::XMConvertHalfToFloat(px[(row + w * 3 / 4) * 4 + c]);
    }
}

bool RenderLoop::CreatePresenter(const GeometryCommand& geom, bool wantTearing, HRESULT& outHr, std::wstring& outErr) {
    presenter_.Shutdown(gpuDev_.ctx.Get());
    gpuDev_.ctx->Flush();
    if (shared_->testInjectCreateFailCount.load(std::memory_order_acquire) > 0) {
        shared_->testInjectCreateFailCount.fetch_sub(1, std::memory_order_acq_rel);
        presenterFailureInjected_ = true;
        outHr = E_FAIL;
        outErr = L"Injected presenter create failure";
        return false;
    }
    presenterFailureInjected_ = false;
    if (!presenter_.Create(gpuDev_.device.Get(), gpuDev_.factory.Get(), geom.overlayHwnd,
                           geom.width, geom.height, wantTearing, outHr, outErr)) {
        return false;
    }
    ++presenterCreates_;
    permitWaitSinceMs_ = 0.0;
    return true;
}

// Finite budget for presenter create / resize failures at an unchanged size.
void RenderLoop::CountPresenterFailure() {
    stability_.Break();
    if (presFailCount_ < 3) {
        nextPresRetryMs_ = QpcNowMs() + kPresRetryDelaysMs[presFailCount_++];
    } else {
        PostHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 2 /* fault */);
        nextPresRetryMs_ = QpcNowMs() + kPresRetryDelaysMs[2];
    }
}

void RenderLoop::UpdateArrivalStats(double nowMs) {
    if (lastArrivalMs_ > 0.0) {
        double dt = nowMs - lastArrivalMs_;
        if (dt > 0.0 && dt < 2000.0) {
            lastFrameIntervalMs_ = dt;
            arrivalDeltas_[arrivalWrite_] = dt;
            arrivalWrite_ = (arrivalWrite_ + 1) % arrivalDeltas_.size();
            if (arrivalCount_ < arrivalDeltas_.size()) ++arrivalCount_;
        }
    }
    lastArrivalMs_ = nowMs;
}

void RenderLoop::PublishTelemetry(const GeometryCommand& geom, bool bypassLatched,
                                  const StateRecord& st, bool hasSt, const GpuTimingSnapshot& timing,
                                  int mediaMode, double mediaAgeMs) {
    RenderTelemetry rt{};
    rt.generation = activeGen_;
    if (auto sig = capture_.Signals()) {
        rt.capturedCallbacks = sig->callbacks.load(std::memory_order_relaxed);
    }
    rt.consumedFrames = capture_.ConsumedTotal();
    rt.supersededFrames = capture_.SupersededTotal();
    rt.presentedFrames = presentedCount_;
    rt.occludedPresents = occludedCount_;
    rt.drainFaults = capture_.DrainFaults();
    rt.errorCount = shared_->errorCount.load(std::memory_order_relaxed);
    rt.recoveryAttempt = recoveryAttempt_;

    if (arrivalCount_ > 0) {
        std::vector<double> tmp(arrivalDeltas_.begin(), arrivalDeltas_.begin() + arrivalCount_);
        rt.arrivalIntervalP50Ms = ComputePercentile(tmp, 0.50);
        rt.arrivalIntervalP95Ms = ComputePercentile(tmp, 0.95);
    }
    rt.lastFrameIntervalMs = lastFrameIntervalMs_;
    rt.lastConsumedQpcMs = lastFrameTimestampMs_;
    rt.lastFrameAgeMs = (lastFrameTimestampMs_ > 0.0) ? std::max(0.0, QpcNowMs() - lastFrameTimestampMs_) : 0.0;
    rt.lastQpcMinusRelMs = lastQpcMinusRelMs_;
    rt.workingPeakNits = hasSt ? st.workingPeak : std::min(lastSettings_.displayPeakNits, geom.effectivePeakCap);
    rt.effectivePeakCap = geom.effectivePeakCap;
    rt.meanSourceY = hasSt ? st.meanY : 0.0f;
    rt.nativeBypassLatched = bypassLatched;
    rt.lastEvidence = hasSt ? st.evidence : 0u;
    rt.lastValidPixels = hasSt ? st.valid : 0u;
    rt.tearingRequested = (lastSettings_.presentation == PresentationMode::LowLatency);
    rt.tearingActive = presenter_.TearingActive();
    rt.borderlessRequested = capture_.BorderlessRequested();
    rt.borderReadbackFalse = capture_.BorderReadbackFalse();
    rt.rateLimited = capture_.RateLimited();
    rt.mediaMode = mediaMode;
    rt.mediaAgeMs = mediaAgeMs;
    rt.gpuTiming = timing;
    rt.lastError = lastErrorMsg_;
    rt.sdrWhiteLevel = geom.sdrWhiteLevel;
    rt.sdrWhiteNits = static_cast<float>(geom.sdrWhiteLevel) * 0.08f;
    rt.outputName = geom.deviceName;
    rt.outputIsHdr = geom.isHdrOutput;
    rt.width = presenter_.Width();
    rt.height = presenter_.Height();
    rt.transport = 0;
    rt.transportStatus = transportStatus_;
    rt.presenterCreates = presenterCreates_;
    rt.tearingFallbackLatched = tearingFallbackLatched_;

    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->telemetry = std::move(rt);
}

void RenderLoop::Run() {
    auto postHost = [this](UINT msg, WPARAM wp, LPARAM lp) { PostHost(msg, wp, lp); };
    auto shortWait = [this](DWORD ms) {
        HANDLE waits[3] = { shared_->stopEvent, shared_->panicEvent, shared_->renderCmdEvent };
        WaitForMultipleObjects(3, waits, FALSE, ms);
    };

    // [N-3] Warm the HLSL shader bytecode cache once at thread start so
    // first attach and warm resumes never trip the 250 ms heartbeat stall timer.
    shared_->renderHeartbeatTicks.store(QpcNowTicks(), std::memory_order_release);
    {
        std::wstring warmErr;
        if (!GpuPipeline::WarmShaderCache(warmErr)) RecordError(warmErr);
    }
    shared_->renderHeartbeatTicks.store(QpcNowTicks(), std::memory_order_release);

    auto runDetachedVerify = [this, &postHost](bool geomValid) {
        if (geomValid) {
            transportStatus_ = L"Check Capture Path refused while active (Stop first)";
        } else {
            DisplayCatalog cat;
            cat.Refresh();
            OutputInfo oi{};
            bool ok = false;
            std::wstring err;
            uint32_t mTrunc = 0, mNear = 0;
            double maxErr = 0.0;
            if (cat.FindPrimaryHdr(oi)) {
                RenderDeviceBundle tmpDev;
                if (CreateDeviceForAdapter(oi.adapterLuid, tmpDev, err)) {
                    ok = RunOffscreenTransportCheck(tmpDev.device.Get(), tmpDev.ctx.Get(), tmpDev.factory.Get(),
                                                    oi, mTrunc, mNear, maxErr, err);
                }
            } else {
                err = L"No HDR output available for verification";
            }
            if (ok) {
                wchar_t buf[128]{};
                std::swprintf(buf, 128, L"Verified trunc=%u/256 nearest=%u/256 err=%.4f", mTrunc, mNear, maxErr);
                transportStatus_ = buf;
            } else {
                transportStatus_ = L"Verify failed: " + err;
            }
        }
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            shared_->telemetry.transportStatus = transportStatus_;
        }
        postHost(kMsgHostVerifyTrans, 0, 0);
    };

    // One scheduler: every wait below is bounded (<= 50 ms) and returns to the top, so the
    // stop / panic / command / close / safety / deadline checks run on every wake.
    while (!shared_->stopFlag.load(std::memory_order_acquire)) {
        shared_->renderHeartbeatTicks.store(QpcNowTicks(), std::memory_order_release);
        if (const uint32_t stallMs = shared_->testInjectLoopStallMs.exchange(0, std::memory_order_acq_rel)) {
            Sleep(stallMs);
        }

        if (shared_->panicFlag.load(std::memory_order_acquire)) {
            localCancel_.store(true, std::memory_order_release);
            if (capture_.IsActive() || presenter_.IsValid() || gpuDev_.valid) {
                TearDownGpuObjects(false);
                activeGen_ = 0;
                recovering_ = false;
                presFailCount_ = 0;
                presentFailCount_ = 0;
            }
            stability_.Break();
            deviceRecovery_ = false; // the retry debt itself is cleared only by a new attach
            DropShotRequests(L"Screenshot cancelled: stopped");
            // Allow a detached Check Capture Path requested AFTER Stop without restoring live capture.
            if (shared_->verifyTransportRequest.exchange(false, std::memory_order_acq_rel)) {
                runDetachedVerify(false);
            }
            HANDLE waits[2] = { shared_->stopEvent, shared_->renderCmdEvent };
            WaitForMultipleObjects(2, waits, FALSE, 50);
            continue;
        }
        localCancel_.store(false, std::memory_order_release);

        GeometryCommand geom{};
        Settings settings{};
        uint64_t settingsVer = 0;
        MaskFrameState mask;
        bool maskChanged = false;
        uint64_t learnRun = 0;
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            learnRun = shared_->learnRun;
            geom = shared_->latestGeom;
            settings = shared_->settings;
            settingsVer = shared_->settingsVersion;
            maskChanged = shared_->maskFrame.revision != lastMask_.revision;
            if (maskChanged) mask = shared_->maskFrame;
        }
        if (maskChanged) {
            // Redraw the frame already held: no new capture, generation or adaptation reset.
            lastMask_ = std::move(mask);
            lastHudMs_ = 0.0;
            if (hasRawFrame_) pendingSettingsRepaint_ = true;
        }

        if (learnRun != learnRun_) {
            // A recording that ended gives back everything it used, whatever ended it.
            learnRun_ = learnRun;
            learnFailed_ = false;
            learnDueRelSec_ = -1.0;
            ReleaseLearn();
            if (learnRun_ != 0) { // otherwise the numbers of the last one stay where they are
                learnReport_ = {};
                learnReport_.run = learnRun_;
                learnUnsafeBase_ = pipeline_.LearnUnsafeDrops();
                PublishLearnReport();
            }
        }

        // Only an explicit new AttachTarget clears the safety latches, the recovery debt and
        // the session maxima.
        if (geom.attachId != 0 && geom.attachId != latchAttachId_) {
            latchAttachId_ = geom.attachId;
            attachmentBypassLatched_ = false;
            safety_.Clear();
            stability_.Break();
            bypassReportedGen_ = 0;
            recoveryAttempt_ = 0;
            deviceRecovery_ = false;
            ++analysisEpoch_;
            peaks_ = {};
        }
        if (shared_->resetSessionMax.exchange(false, std::memory_order_acq_rel)) {
            ++analysisEpoch_; // readbacks still in flight from before the reset are ignored
            peaks_ = {};
            lastHudText_.clear();
            lastHudMs_ = 0.0;
            if (hasRawFrame_) pendingSettingsRepaint_ = true;
        }

        const bool settingsChanged = (settingsVer != lastSettingsVersion_);
        if (settingsChanged) {
            if (!settings.ColorEquals(lastSettings_)) resetAdaptPending_ = true;
            lastSettings_ = settings;
            lastSettingsVersion_ = settingsVer;
            lastHudMs_ = 0.0;
            if (hasRawFrame_) pendingSettingsRepaint_ = true;
        }
        if (shared_->resetAdaptation.exchange(false, std::memory_order_acq_rel)) {
            resetAdaptPending_ = true;
        }

        // Optional explicit Verify Transport request (never automatic on live Attach).
        // Refused while attached: the 900 ms diagnostic must never starve a live overlay.
        if (shared_->verifyTransportRequest.exchange(false, std::memory_order_acq_rel)) {
            runDetachedVerify(geom.valid);
        }

        // Detached / disabled / invalid geometry
        if (!geom.valid || !geom.overlayEnabled || geom.activeConflictBlock || geom.width == 0 || geom.height == 0) {
            PollSafety();
            if (capture_.IsActive() || presenter_.IsValid() || gpuDev_.valid) {
                TearDownGpuObjects(false);
                activeGen_ = 0;
                recovering_ = false;
                presFailCount_ = 0;
                presentFailCount_ = 0;
            }
            stability_.Break();
            DropShotRequests(L"Screenshot needs an active attached target");
            HANDLE waits[2] = { shared_->stopEvent, shared_->renderCmdEvent };
            WaitForMultipleObjects(2, waits, FALSE, 50);
            continue;
        }

        // A new reported peak re-renders the frame already held: no teardown, no new generation, and
        // only the scene-dimming history restarts (safety latches and session maxima are kept).
        if (geom.generation == activeGen_ && geom.effectivePeakCap != lastEffectivePeakCap_) {
            lastEffectivePeakCap_ = geom.effectivePeakCap;
            lastHudMs_ = 0.0;
            resetAdaptPending_ = true;
            if (hasRawFrame_) pendingSettingsRepaint_ = true;
        }

        // Heartbeat work that must not depend on drawing, occlusion or Present.
        PollSafety();
        if (pipeline_.IsInitialized()) {
            PollScreenshot(false);
            UpdateAnalysisHud(QpcNowMs());
            PollLearn();
        }

        // Screenshot requests are bound to one attachment and generation.
        TakeShotRequest();
        if (shotActive_) {
            if (!ShotIsCurrent() || (geom.attachId != 0 && activeShot_.attachmentId != geom.attachId)) {
                CancelShot(L"Screenshot cancelled: the target changed");
            } else if (QpcNowMs() - shotSinceMs_ > 3000.0) {
                CancelShot(L"Screenshot failed: no frame available");
            }
        }
        if (repaintRetryAtMs_ > 0.0 && QpcNowMs() >= repaintRetryAtMs_) {
            repaintRetryAtMs_ = 0.0;
            if (hasRawFrame_) pendingSettingsRepaint_ = true;
        }

        // Present() failure backoff; short waits keep the heartbeat fresh.
        if (presentFailCount_ > 0 && geom.generation == activeGen_ && QpcNowMs() < nextPresentRetryMs_) {
            shortWait(30);
            continue;
        }

        // Recovery backoff check
        if (recovering_) {
            if (QpcNowMs() < nextRecoverMs_) {
                shortWait(30);
                continue;
            }
            recovering_ = false;
        }

        // Bounded non-device-lost presenter retry backoff
        if (presFailCount_ > 0 && lastFailW_ == geom.width && lastFailH_ == geom.height) {
            if (QpcNowMs() < nextPresRetryMs_) {
                shortWait(30);
                continue;
            }
        } else if (lastFailW_ != geom.width || lastFailH_ != geom.height) {
            presFailCount_ = 0;
            lastFailW_ = geom.width;
            lastFailH_ = geom.height;
        }

        // Detect new generation / target / adapter change
        const bool adapterChanged = gpuDev_.valid &&
            (gpuDev_.adapterLuid.LowPart != geom.adapterLuid.LowPart ||
             gpuDev_.adapterLuid.HighPart != geom.adapterLuid.HighPart);
        const bool genChanged = (geom.generation != activeGen_);

        // A tearing fallback lasts for the chain's life: a new generation or a mode change retries.
        const bool lowLatency = (settings.presentation == PresentationMode::LowLatency);
        if (lowLatency != lastRequestedLowLatency_ || genChanged || adapterChanged) {
            lastRequestedLowLatency_ = lowLatency;
            tearingFallbackLatched_ = false;
        }
        const bool wantTear = lowLatency && !tearingFallbackLatched_;

        // A different output or SDR white level invalidates the raw frame even within a generation.
        const bool outputChanged = gpuDev_.valid && !genChanged &&
            (geom.deviceName != builtDeviceName_ || geom.sdrWhiteLevel != builtWhiteLevel_);

        if (genChanged || adapterChanged || outputChanged || !gpuDev_.valid) {
            TearDownGpuObjects(false);
            if (outputChanged) {
                postHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 6 /* revoke readiness */);
            }
            builtDeviceName_ = geom.deviceName;
            builtWhiteLevel_ = geom.sdrWhiteLevel;
            stability_.Break();
            repaintRetryAtMs_ = 0.0;
            activeGen_ = geom.generation;
            lastEffectivePeakCap_ = geom.effectivePeakCap;
            ++epoch_;
            hasRawFrame_ = false;
            pendingFrameRender_ = false;
            pendingFrameFresh_ = false;
            pendingSettingsRepaint_ = false;
            resetPrevStatePending_ = true;
            waitingFirstValidFrame_ = true;
            primingStartMs_ = QpcNowMs();
            lastValidConsumeMs_ = primingStartMs_;
            lastFrameTimestampMs_ = 0.0;
            lastSeenCallbacks_ = 0;
            lastCallbackGrowthMs_ = primingStartMs_;
            hasLastSourceRel_ = false;
            arrivalCount_ = 0;
            arrivalWrite_ = 0;
            lastArrivalMs_ = 0.0;
            lastFrameIntervalMs_ = 0.0;
            occludedPrimingSent_ = false;
            permitWaitSinceMs_ = 0.0;
            // [N-5 / P2-2] Reset presFailCount_ ONLY on gen/adapter/size change (not on !gpuDev_.valid retry).
            if (genChanged || adapterChanged || lastFailW_ != geom.width || lastFailH_ != geom.height) {
                lastFailW_ = geom.width;
                lastFailH_ = geom.height;
                presFailCount_ = 0;
            }
            if (genChanged) presentFailCount_ = 0;

            std::wstring err;
            shared_->renderHeartbeatTicks.store(QpcNowTicks(), std::memory_order_release);
            if (const uint32_t delayMs = shared_->testInjectDeviceCreateDelayMs.load(std::memory_order_acquire)) {
                Sleep(delayMs);
            }
            bool injectDeviceFail = false;
            if (shared_->testInjectDeviceCreateFailCount.load(std::memory_order_acquire) > 0) {
                shared_->testInjectDeviceCreateFailCount.fetch_sub(1, std::memory_order_acq_rel);
                injectDeviceFail = true;
                err = L"Injected device create failure";
            }
            if (injectDeviceFail || !CreateDeviceForAdapter(geom.adapterLuid, gpuDev_, err)) {
                RecordError(err, E_FAIL, injectDeviceFail);
                TearDownGpuObjects(false);
                if (deviceRecovery_ && recoveryAttempt_ < 3) {
                    // Still recovering from a device loss: finish the 200/500/1000 ms sequence.
                    nextRecoverMs_ = QpcNowMs() + kRecoveryDelaysMs[recoveryAttempt_++];
                    recovering_ = true;
                    continue;
                }
                deviceRecovery_ = false;
                postHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 2 /* fault */);
                HANDLE waits[2] = { shared_->stopEvent, shared_->renderCmdEvent };
                WaitForMultipleObjects(2, waits, FALSE, 100);
                continue;
            }
            deviceRecovery_ = false;
            shared_->renderHeartbeatTicks.store(QpcNowTicks(), std::memory_order_release);
            pipeline_.SetErrorSinks(&shared_->errorCount, &shared_->injectedErrorCount);
            if (!pipeline_.Init(gpuDev_.device.Get(), gpuDev_.ctx.Get(), err)) {
                RecordError(err);
                TearDownGpuObjects(false);
                postHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 2 /* fault */);
                HANDLE waits[2] = { shared_->stopEvent, shared_->renderCmdEvent };
                WaitForMultipleObjects(2, waits, FALSE, 100);
                continue;
            }
            pipelineAttachId_ = geom.attachId;
            ++maskDeviceSerial_;

            shared_->renderHeartbeatTicks.store(QpcNowTicks(), std::memory_order_release);
            HRESULT presHr = S_OK;
            if (!CreatePresenter(geom, wantTear, presHr, err)) {
                if (CheckAndHandleDeviceLost(L"PresenterCreate", presHr)) continue;
                RecordError(err, presHr, presenterFailureInjected_);
                TearDownGpuObjects(false);
                CountPresenterFailure();
                continue;
            }

            shared_->renderHeartbeatTicks.store(QpcNowTicks(), std::memory_order_release);
            if (!capture_.Start(gpuDev_.device.Get(), geom.targetHwnd, activeGen_, true, err)) {
                RecordError(err);
                TearDownGpuObjects(false);
                postHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 3 /* capture denied */);
                HANDLE waits[2] = { shared_->stopEvent, shared_->renderCmdEvent };
                WaitForMultipleObjects(2, waits, FALSE, 100);
                continue;
            }
            shared_->renderHeartbeatTicks.store(QpcNowTicks(), std::memory_order_release);

            lastSettings_ = settings;
            lastSettingsVersion_ = settingsVer;
            if (attachmentBypassLatched_) LatchBypass(); // rebuilt after a latched attachment
            NotifyUnresolved();
        }

        // Rebuild an invalid chain (failed create / resize) or one in the wrong effective mode.
        if (shared_->testSeedBackoffDebt.exchange(false, std::memory_order_acq_rel)) {
            recoveryAttempt_ = 2;
            stability_.Break();
            stability_.Validated(QpcNowMs() - 9999.0);
            waitingFirstValidFrame_ = false;
            presenter_.Shutdown(gpuDev_.ctx.Get());
            shared_->testObservedRecoveryAttempt.store(recoveryAttempt_, std::memory_order_release);
            shared_->testSeededPresents.store(presentedCount_, std::memory_order_release);
            shared_->testObservedPresents.store(presentedCount_, std::memory_order_release);
            shared_->testBackoffSeeded.store(true, std::memory_order_release);
        }
        if (!presenter_.IsValid() || presenter_.TearingRequested() != wantTear) {
            HRESULT presHr = S_OK;
            std::wstring err;
            if (!CreatePresenter(geom, wantTear, presHr, err)) {
                if (CheckAndHandleDeviceLost(L"PresenterRebuild", presHr)) continue;
                RecordError(err, presHr, presenterFailureInjected_);
                presenter_.Shutdown(gpuDev_.ctx.Get());
                CountPresenterFailure();
                continue;
            }
            presFailCount_ = 0;
            pendingSettingsRepaint_ = hasRawFrame_;
            if (shared_->testBackoffSeeded.load(std::memory_order_acquire)) {
                shared_->testObservedRecoveryAttempt.store(recoveryAttempt_, std::memory_order_release);
                shared_->testObservedPresents.store(presentedCount_, std::memory_order_release);
                shared_->testBackoffRebuildDone.store(true, std::memory_order_release);
            }
        }

        // [P1-2] Handle swap chain resize safely WITHOUT resizing WGC pool to client size!
        const bool rawSizeStale = hasRawFrame_ &&
            (pipeline_.Width() != geom.width || pipeline_.Height() != geom.height);
        if (presenter_.Width() != geom.width || presenter_.Height() != geom.height || rawSizeStale) {
            PollScreenshot(true); // deliver a copied screenshot before the surfaces are released
            gpuDev_.ctx->ClearState();
            std::wstring err;
            HRESULT hr = S_OK;
            if ((presenter_.Width() != geom.width || presenter_.Height() != geom.height) &&
                !presenter_.Resize(gpuDev_.device.Get(), geom.width, geom.height, hr, err)) {
                if (CheckAndHandleDeviceLost(L"ResizeBuffers", hr)) continue;
                RecordError(err, hr);
                presenter_.Shutdown(gpuDev_.ctx.Get()); // recreated by the rebuild path above
                CountPresenterFailure();
                continue;
            }
            presFailCount_ = 0;
            stability_.Break();
            hasRawFrame_ = false;
            pendingFrameRender_ = false;
            pendingFrameFresh_ = false;
            pendingSettingsRepaint_ = false;
            waitingFirstValidFrame_ = true;
            primingStartMs_ = QpcNowMs();
            occludedPrimingSent_ = false;
            // Clear host readiness so old-size frame is hidden until new-size frame presents
            postHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 6 /* resize priming */);
        }

        // Check item closed
        if (capture_.IsClosed()) {
            TearDownGpuObjects(false);
            postHost(kMsgHostDetachTarget, static_cast<WPARAM>(activeGen_), 1 /* closed */);
            HANDLE waits[2] = { shared_->stopEvent, shared_->renderCmdEvent };
            WaitForMultipleObjects(2, waits, FALSE, 50);
            continue;
        }

        // Idle device-loss check before waiting
        if (CheckAndHandleDeviceLost(L"IdleLoop", S_OK)) continue;

        // Deadlines, evaluated on every pass (frames, commands and permit waits included).
        {
            const double nowMs = QpcNowMs();
            if (auto sig = capture_.Signals()) {
                // [P2-1] 500 ms callbacks-without-valid-consume liveness.
                const uint64_t cb = sig->callbacks.load(std::memory_order_relaxed);
                if (cb > lastSeenCallbacks_) {
                    lastSeenCallbacks_ = cb;
                    if (nowMs - lastValidConsumeMs_ > 500.0 && !waitingFirstValidFrame_ && !pendingFrameRender_) {
                        RecordError(L"WGC callbacks arriving with no valid consumed frame (>500 ms)");
                        stability_.Break();
                        postHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 4 /* liveness stall */);
                    }
                }
            }
            if (waitingFirstValidFrame_ && (nowMs - primingStartMs_ > 2000.0)) {
                stability_.Break();
                postHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 4 /* priming timeout */);
                primingStartMs_ = nowMs;
            }
            if (occludedPrimingSent_ && (nowMs - occludedPrimingStartMs_ > 250.0)) {
                occludedPrimingSent_ = false;
                pendingFrameRender_ = false;
                pendingSettingsRepaint_ = false;
                stability_.Break();
                postHost(kMsgHostPrimeAlpha, static_cast<WPARAM>(activeGen_), 2 /* abort prime */);
            }
        }

        // A screenshot renders the current frame again if no new one is on the way.
        if (shotActive_ && hasRawFrame_ && !pipeline_.ShotPending()) {
            if (shots_ && shots_->CanAccept()) {
                pendingSettingsRepaint_ = true;
            } else {
                shared_->shotRejectedCount.fetch_add(1, std::memory_order_relaxed);
                CancelShot(L"Screenshot queue is full");
            }
        }

        bool needDrain = false;
        if (!pendingFrameRender_ && !pendingSettingsRepaint_) {
            HANDLE capEvt = capture_.FrameEvent();
            HANDLE clsEvt = capture_.ClosedEvent();
            HANDLE waitList[5] = { shared_->stopEvent, shared_->panicEvent, shared_->renderCmdEvent, clsEvt, capEvt };
            DWORD w = WaitForMultipleObjects(clsEvt ? (capEvt ? 5 : 4) : 3, waitList, FALSE, pipeline_.ShotPending() ? 5 : 50);
            if (w == WAIT_FAILED) {
                RecordError(L"Capture wait failed");
                stability_.Break();
                Sleep(16);
                continue;
            }
            if (w == WAIT_OBJECT_0 + 4) needDrain = true;
            else continue; // timeout / command / closed: all handled at the top of the loop
        } else if (!pendingFrameRender_ && capture_.FrameEvent() &&
                   WaitForSingleObject(capture_.FrameEvent(), 0) == WAIT_OBJECT_0) {
            needDrain = true; // a fresh frame supersedes a pending repaint
        }

        if (needDrain) {
            CapturedFrame cf{};
            std::wstring err;
            if (!capture_.DrainLatest(cf, shared_->panicFlag, err)) {
                if (CheckAndHandleDeviceLost(L"DrainLatest", E_FAIL)) continue;
                if (!err.empty()) {
                    RecordError(err);
                    stability_.Break();
                }
                continue;
            }

            // [P1-2] Always recreate WGC pool strictly from ContentSize BEFORE computing crop!
            if (cf.contentW != capture_.CurrentContentW() || cf.contentH != capture_.CurrentContentH()) {
                const uint32_t newW = cf.contentW, newH = cf.contentH;
                cf.Release(); // release the leased frame before the pool is recreated
                std::wstring poolErr;
                if (!capture_.RecreatePoolIfSizeChanged(newW, newH, poolErr)) {
                    RecordError(poolErr);
                    stability_.Break();
                }
                continue;
            }

            int cropX = geom.cropX;
            int cropY = geom.cropY;
            if (cf.contentW != geom.width || cf.contentH != geom.height) {
                std::wstring cropErr;
                if (!WindowTracker::ComputeCropForContentSize(geom.targetHwnd, geom.clientScreenRect,
                                                              cf.contentW, cf.contentH, cropX, cropY, cropErr)) {
                    cf.Release();
                    continue;
                }
            }

            // Skip stale pre-resize pool buffer whose backing texture is smaller than the target crop
            if (cropX < 0 || cropY < 0 ||
                static_cast<uint64_t>(cropX) + geom.width > cf.texW ||
                static_cast<uint64_t>(cropY) + geom.height > cf.texH) {
                const uint32_t newW = cf.contentW, newH = cf.contentH;
                cf.Release();
                std::wstring poolErr;
                capture_.RecreatePoolIfSizeChanged(newW, newH, poolErr);
                continue;
            }

            if (!pipeline_.CopyFromCapture(cf.texture.Get(), cropX, cropY, geom.width, geom.height, err)) {
                cf.Release();
                if (CheckAndHandleDeviceLost(L"CopyFromCapture", E_FAIL)) continue;
                RecordError(err);
                stability_.Break();
                continue;
            }
            // [P1-1] Close WGC frame STRICTLY AFTER CopySubresourceRegion is queued!
            cf.Release();

            double nowMs = QpcNowMs();
            UpdateArrivalStats(nowMs);
            lastValidConsumeMs_ = nowMs;
            lastFrameTimestampMs_ = nowMs;

            float dtSec = 0.0f;
            double relSec = static_cast<double>(cf.systemRelativeTime100ns) * 1e-7;
            lastQpcMinusRelMs_ = nowMs - (relSec * 1000.0);
            if (hasLastSourceRel_) {
                double d = relSec - lastSourceRelSec_;
                if (d > 0.0 && d <= 0.5) dtSec = static_cast<float>(d);
                else if (d > 0.5) resetAdaptPending_ = true;
            } else {
                hasLastSourceRel_ = true;
            }
            lastSourceRelSec_ = relSec;
            hasRawFrame_ = true;
            pendingFrameRender_ = true;
            pendingFrameFresh_ = true;
            pendingFrameDtSec_ = dtSec;
            ++frameIndex_;
        }

        if (!hasRawFrame_ || (!pendingFrameRender_ && !pendingSettingsRepaint_)) continue;

        // [P1-2 / P1-4] DXGI waitable permit: one bounded wait, then back through every check.
        if (!presenter_.HasPermit()) {
            if (permitWaitSinceMs_ <= 0.0) permitWaitSinceMs_ = QpcNowMs();
            HANDLE clsEvt = capture_.ClosedEvent();
            HANDLE pWait[5] = { shared_->stopEvent, shared_->panicEvent, shared_->renderCmdEvent,
                                presenter_.WaitableHandle(), clsEvt };
            const DWORD pw = WaitForMultipleObjects(clsEvt ? 5 : 4, pWait, FALSE, 50);
            if (pw == WAIT_FAILED) {
                RecordError(L"Permit wait failed");
                stability_.Break();
                Sleep(16);
                continue;
            }
            if (pw == WAIT_OBJECT_0 + 3) {
                presenter_.SetPermitAcquired();
            } else {
                if (QpcNowMs() - permitWaitSinceMs_ > 2000.0) {
                    // Stalled presentation: hide and re-prime instead of showing a frozen image.
                    RecordError(L"DXGI frame latency permit stalled (>2 s)");
                    stability_.Break();
                    postHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 4 /* liveness stall */);
                    permitWaitSinceMs_ = QpcNowMs();
                }
                continue;
            }
        }
        permitWaitSinceMs_ = 0.0;

        if (shared_->stopFlag.load(std::memory_order_acquire) ||
            shared_->panicFlag.load(std::memory_order_acquire) ||
            geom.generation != shared_->activeGeneration.load(std::memory_order_acquire)) {
            shortWait(8);
            continue;
        }

        if (shared_->testInjectOverRangeFrameOnce.exchange(0, std::memory_order_acq_rel) != 0u) {
            // Test hook: replace the raw frame with a native-range one (signed values above SDR white).
            std::vector<uint16_t> over(static_cast<size_t>(geom.width) * geom.height * 4,
                                       DirectX::PackedVector::XMConvertFloatToHalf(8.0f));
            std::wstring upErr;
            pipeline_.UploadRawPixels(over.data(), geom.width * 8u, geom.width, geom.height, upErr);
        }

        // Checked on every draw against what this device holds, so a rebuilt pipeline uploads again by itself.
        const uint64_t uploadsBefore = pipeline_.MaskUploads();
        pipeline_.TestFailNextMaskTexture(shared_->testInjectMaskUploadFail.load(std::memory_order_acquire) != 0);
        pipeline_.SyncMask(lastMask_);
        const bool uploaded = pipeline_.MaskUploads() != uploadsBefore;
        if (uploaded) shared_->testMaskUploads.fetch_add(1, std::memory_order_relaxed);
        ReportMask(lastMask_.pixels ? lastMask_.contentId : 0, pipeline_.MaskUploadFailed());
        const uint64_t draftsBefore = pipeline_.DraftUploads();
        pipeline_.SyncDraft(lastMask_);
        if (uploaded || pipeline_.DraftUploads() != draftsBefore) {
            // A large upload takes time. If anything changed meanwhile, start over with the latest state.
            std::lock_guard<std::mutex> lock(shared_->mutex);
            if (shared_->settingsVersion != lastSettingsVersion_ || shared_->maskFrame.revision != lastMask_.revision) {
                pendingSettingsRepaint_ = true;
                continue;
            }
        }

        FrameRunParams fp{};
        fp.width = geom.width;
        fp.height = geom.height;
        fp.frameIndex = frameIndex_;
        fp.sdrWhiteLevel = geom.sdrWhiteLevel;
        fp.transport = 0;
        fp.sourceMode = geom.sourceMode;
        fp.epoch = epoch_;
        fp.freshFrame = pendingFrameFresh_;
        fp.resetAdaptation = resetAdaptPending_;
        fp.resetPrevStateBuffer = resetPrevStatePending_;
        fp.dtSeconds = pendingFrameFresh_ ? pendingFrameDtSec_ : 0.0f;
        fp.effectivePeakCap = geom.effectivePeakCap;
        fp.settings = lastSettings_;
        fp.latchBypass = attachmentBypassLatched_;
        fp.analysisEpoch = analysisEpoch_;
        fp.maskContentId = lastMask_.contentId;
        fp.maskOverlay = lastMask_.overlay;
        fp.draftContentId = lastMask_.draftPixels ? lastMask_.draftContentId : 0;
        fp.draftOverlay = lastMask_.draftOverlay;
        fp.captureLearn = LearnSampleDue();
        if (fp.captureLearn) pipeline_.TestFailNextLearnAlloc(shared_->testInjectLearnAllocFail.load(std::memory_order_acquire) != 0);
        fp.safetyGeneration = activeGen_;
        fp.safetySubmission = ++submissionSerial_;

        // Revalidate the request here, and again under the cancellation lock at the copy itself.
        ByteReservation reservation;
        ShotCommitGuard commit{};
        if (shotActive_ && !pipeline_.ShotPending() && ShotIsCurrent() &&
            activeShot_.generation == activeGen_ && activeShot_.attachmentId == pipelineAttachId_) {
            const bool wantBefore = (activeShot_.mode != ShotMode::After);
            const uint64_t bytes = static_cast<uint64_t>(geom.width) * geom.height * 8u * (wantBefore ? 2u : 1u);
            if (shots_) reservation = shots_->Reserve(bytes);
            if (!reservation) {
                RecordError(L"Screenshot rejected: raw memory budget exceeded");
                CancelShot(L"Screenshot rejected: memory budget (256 MiB of raw frames)");
            } else {
                fp.captureShot = true;
                fp.shotIncludeHud = activeShot_.includeHud;
                fp.shotWantBefore = wantBefore;
                commit = { &shared_->shotCommitMutex, &shared_->panicEpoch, &shared_->activeGeneration,
                           &shared_->activeAttachId, activeShot_.panicEpoch, activeShot_.generation,
                           activeShot_.attachmentId, activeShot_.seq };
                fp.shotGuard = &commit;
            }
        }

        resetAdaptPending_ = false;
        resetPrevStatePending_ = false;

        PipelineRunResult runRes{};
        if (!pipeline_.ExecuteFrame(fp, presenter_.BackRtv(), runRes)) {
            if (CheckAndHandleDeviceLost(L"ExecuteFrame", runRes.hr)) continue;
            NoteError(runRes.error);
            stability_.Break();
            pendingFrameRender_ = false;
            pendingSettingsRepaint_ = false;
            repaintRetryAtMs_ = QpcNowMs() + 100.0; // a static source sends no new frame
            shortWait(16);
            continue;
        }
        if (!runRes.error.empty()) NoteError(runRes.error);
        if (runRes.learnQueued) {
            learnDueRelSec_ = NextLearnSampleAt(lastSourceRelSec_);
            shared_->testLearnResources.store(true, std::memory_order_release);
        } else if (runRes.learnFailed) {
            learnFailed_ = true; // tried once; the picture itself is unaffected
        }
        if (fp.captureLearn) NoteLearnFrame(runRes);

        // Temporal adaptation advances exactly once per new captured frame, never on retries.
        pendingFrameFresh_ = false;
        pendingFrameDtSec_ = 0.0f;
        if (runRes.stateReady) effectiveHudPeak_ = std::max(runRes.latestState.workingPeak, lastSettings_.paperWhiteNits);
        else effectiveHudPeak_ = std::min(lastSettings_.displayPeakNits, geom.effectivePeakCap);

        if (runRes.shotQueued && runRes.committedShotSeq == activeShot_.seq) {
            shared_->lastCommittedShotSeq.store(activeShot_.seq, std::memory_order_release);
            shotRequest_ = {};
            shotRequest_.mode = activeShot_.mode;
            shotRequest_.size = activeShot_.sizeMode;
            shotRequest_.paperWhiteNits = lastSettings_.paperWhiteNits;
            shotRequest_.sdrWhiteLevel = geom.sdrWhiteLevel;
            shotRequest_.transport = fp.transport;
            shotRequest_.eotf = lastSettings_.sourceEotf;
            GetLocalTime(&shotRequest_.localTime);
            {
                std::lock_guard<std::mutex> lock(shared_->mutex);
                shotRequest_.outDir = shared_->testScreenshotDir;
            }
            shotReservation_ = std::move(reservation);
            shotActive_ = false; // exactly this request is now served
            SetShotStatus(*shared_, L"Encoding...", 60000.0);
        } else if (runRes.shotCancelled) {
            CancelShot(L"Screenshot cancelled before any pixels were copied");
        } else if (fp.captureShot) {
            CancelShot(L"Screenshot failed: GPU surfaces unavailable");
        }

        const bool probeMask = shared_->testMaskProbe.load(std::memory_order_acquire);
        if (probeMask) SampleMaskProbe();

        bool occluded = false;
        HRESULT presHr = S_OK;
        bool injectedTearingFail = false;
        bool injectedPresentFail = false;
        if (shared_->testInjectPresentFailCount.load(std::memory_order_acquire) > 0) {
            shared_->testInjectPresentFailCount.fetch_sub(1, std::memory_order_acq_rel);
            injectedPresentFail = true;
            presHr = E_FAIL;
        } else if (presenter_.TearingRequested() &&
                   shared_->testInjectTearingInvalidCall.exchange(0, std::memory_order_acq_rel) != 0u) {
            presHr = DXGI_ERROR_INVALID_CALL;
            injectedTearingFail = true;
        } else {
            shared_->testLastPrePresentDebt.store(recoveryAttempt_, std::memory_order_release);
            const bool latchFirst = shared_->testBackoffRebuildDone.load(std::memory_order_acquire) &&
                                    !shared_->testFirstPostRebuildLatched.exchange(true, std::memory_order_acq_rel);
            if (latchFirst) {
                shared_->testFirstPostRebuildDebt.store(recoveryAttempt_, std::memory_order_release);
                shared_->testFirstPostRebuildPresents.store(presentedCount_, std::memory_order_release);
            }
            presHr = presenter_.Present(occluded);
        }

        if (presHr != S_OK) stability_.Break(); // failure or occlusion ends the stable interval

        // Never announce readiness unless this very frame validated as SDR.
        const bool needGate = presHr == S_OK && (waitingFirstValidFrame_ || occludedPrimingSent_);
        SafetyReadResult gate{};
        if (needGate) {
            pipeline_.TestFailSafetyReads(shared_->testInjectSafetyReadFail.load(std::memory_order_acquire) != 0);
            gate = pipeline_.FlushSafety();
            ApplySafety(gate);
        }

        if (presHr == S_OK) {
            ++presentedCount_;
            shared_->testPresentedCount.store(presentedCount_, std::memory_order_release);
            if (probeMask) {
                maskProbe_.presents = presentedCount_;
                std::lock_guard<std::mutex> lock(shared_->mutex);
                shared_->testMaskProbeSample = maskProbe_;
                if (!maskProbe_.leafMatches) ++shared_->testMaskStaleCommits;
            }
            if (presentFailCount_ > 0) {
                presentFailCount_ = 0;
                lastValidConsumeMs_ = QpcNowMs(); // the backoff is not a capture liveness stall
            }
            pendingFrameRender_ = false;
            pendingSettingsRepaint_ = false;

            if (attachmentBypassLatched_ || runRes.bypassLatched) {
                occludedPrimingSent_ = false;
                waitingFirstValidFrame_ = false;
                LatchBypass();
            } else if (needGate && (gate.status != SafetyReadStatus::ValidatedSdr || safety_.unresolved)) {
                // Unknown: withhold visibility and validate again with another draw.
                stability_.Break();
                NotifyUnresolved();
                repaintRetryAtMs_ = QpcNowMs() + 100.0;
            } else if (!needGate) {
                const double validatedAtMs = QpcNowMs();
                stability_.Validated(validatedAtMs); // an already validated chain presented again
                if (recoveryAttempt_ > 0 && stability_.Stable(validatedAtMs)) {
                    recoveryAttempt_ = 0;
                }
            } else {
                if (occludedPrimingSent_) {
                    occludedPrimingSent_ = false;
                    postHost(kMsgHostPrimeAlpha, static_cast<WPARAM>(activeGen_), 1 /* restore alpha 255 & visible */);
                }
                if (waitingFirstValidFrame_) {
                    waitingFirstValidFrame_ = false;
                    postHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_), 1 /* ready */);
                }
                const double validatedAtMs = QpcNowMs();
                stability_.Validated(validatedAtMs);
                if (recoveryAttempt_ > 0 && stability_.Stable(validatedAtMs)) {
                    recoveryAttempt_ = 0;
                }
            }
        } else if (occluded) {
            ++occludedCount_;
            // [P1-C / N-4] The 250 ms alpha-0 deadline is checked at the top; sleep instead of spinning.
            if (!occludedPrimingSent_) {
                occludedPrimingSent_ = true;
                occludedPrimingStartMs_ = QpcNowMs();
                postHost(kMsgHostPrimeAlpha, static_cast<WPARAM>(activeGen_), 0 /* show at alpha 0 */);
            }
            shortWait(16);
        } else if (CheckAndHandleDeviceLost(L"Present", presHr)) {
            continue;
        } else if (presHr == DXGI_ERROR_INVALID_CALL && (presenter_.TearingActive() || injectedTearingFail)) {
            RecordError(L"Tearing Present invalid; falling back to sync", presHr, injectedTearingFail);
            tearingFallbackLatched_ = true; // the rebuild path creates a synchronized chain
            pendingFrameRender_ = true;     // present this frame on the new chain
        } else {
            RecordError(L"Present failed", presHr, injectedPresentFail);
            ++presentFailCount_;
            nextPresentRetryMs_ = QpcNowMs() + kPresRetryDelaysMs[std::min(presentFailCount_, 3u) - 1];
            // Repaint the last captured frame after the backoff: a static source sends no new one.
            pendingFrameRender_ = false;
            pendingSettingsRepaint_ = hasRawFrame_;
            occludedPrimingSent_ = false;
            waitingFirstValidFrame_ = true;
            primingStartMs_ = QpcNowMs();
            postHost(kMsgHostRenderAck, static_cast<WPARAM>(activeGen_),
                     presentFailCount_ >= 3 ? 2 /* fault */ : 8 /* present failed: hide */);
        }

        double nowMs = QpcNowMs();
        if (nowMs - lastMediaPollMs_ >= 250.0) {
            const double sinceLast = (lastMediaPollMs_ > 0.0) ? (nowMs - lastMediaPollMs_) : 0.0;
            lastMediaPollMs_ = nowMs;
            int mode = -1;
            if (presenter_.QueryMediaStats(mode)) {
                lastMediaMode_ = mode;
                lastMediaAgeMs_ = 0.0;
            } else {
                lastMediaAgeMs_ += sinceLast;
            }
        }

        PublishTelemetry(geom, attachmentBypassLatched_ || runRes.bypassLatched, runRes.latestState,
                         runRes.stateReady, runRes.timing, lastMediaMode_, lastMediaAgeMs_);
    }

    TearDownGpuObjects(false);
    hud_.Shutdown();
}

// ============================================================================
// Offscreen Transport Verification (used by --selftest, --smoke-ms, Studio button)
// ============================================================================
bool RenderLoop::RunOffscreenTransportCheck(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                            IDXGIFactory5* factory, const OutputInfo& targetOut,
                                            uint32_t& outMatchedTrunc, uint32_t& outMatchedNearest,
                                            double& outMaxCodeErr, std::wstring& outErr) {
    outMatchedTrunc = 0;
    outMatchedNearest = 0;
    outMaxCodeErr = 999.0;
    if (!device || !ctx || !factory || !targetOut.validWhite) {
        outErr = L"Invalid transport check arguments";
        return false;
    }

    const uint32_t W = 64, H = 32;
    const wchar_t* kCls = L"WgcItmOffscreenRamp_v1";
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = DefWindowProcW;
    wc.lpszClassName = kCls;
    RegisterClassW(&wc);

    int x = targetOut.desktopRect.left + 64;
    int y = GetSystemMetrics(SM_YVIRTUALSCREEN) - static_cast<int>(H) - 128;
    HWND h = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kCls, L"", WS_POPUP,
                             x, y, W, H, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!h) {
        outErr = L"Failed creating offscreen ramp window";
        return false;
    }

    bool ok = false;
    {
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = W; d.Height = H; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

        ComPtr<IDXGISwapChain1> sc;
        ComPtr<ID3D11Texture2D> bb;
        if (SUCCEEDED(factory->CreateSwapChainForHwnd(device, h, &d, nullptr, nullptr, sc.GetAddressOf())) &&
            SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(bb.GetAddressOf())))) {
            SetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0,
                         SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);

            uint32_t pixels[W * H]{};
            for (uint32_t i = 0; i < W * H; ++i) {
                uint32_t v = i & 255u;
                pixels[i] = 0xFF000000u | (i < 256u ? (v * 0x010101u) : ((v << 16) | ((255u - v) << 8) | ((v + 83u) & 255u)));
            }
            ctx->UpdateSubresource(bb.Get(), 0, nullptr, pixels, 4u * W, 0);
            sc->Present(1, 0);

            WindowCapture cap;
            if (cap.Start(device, h, 999999, true, outErr)) {
                double deadline = QpcNowMs() + 900.0;
                std::atomic<bool> cancel{false};
                while (QpcNowMs() < deadline) {
                    MSG m{};
                    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&m);
                        DispatchMessageW(&m);
                    }
                    pixels[W * H - 1] = 0xFF000000u | (static_cast<uint32_t>(QpcNowTicks()) & 255u);
                    ctx->UpdateSubresource(bb.Get(), 0, nullptr, pixels, 4u * W, 0);
                    sc->Present(1, 0);
                    WaitForSingleObject(cap.FrameEvent(), 16);
                    CapturedFrame cf{};
                    std::wstring dErr;
                    if (cap.DrainLatest(cf, cancel, dErr) && cf.valid && cf.contentW >= W && cf.contentH >= H) {
                        D3D11_TEXTURE2D_DESC sd{};
                        sd.Width = W; sd.Height = H; sd.MipLevels = 1; sd.ArraySize = 1;
                        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; sd.SampleDesc.Count = 1;
                        sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        ComPtr<ID3D11Texture2D> stg;
                        if (SUCCEEDED(device->CreateTexture2D(&sd, nullptr, stg.GetAddressOf()))) {
                            D3D11_BOX box{ 0, 0, 0, W, H, 1 };
                            ctx->CopySubresourceRegion(stg.Get(), 0, 0, 0, 0, cf.texture.Get(), 0, &box);
                            cf.Release();
                            D3D11_MAPPED_SUBRESOURCE mr{};
                            if (SUCCEEDED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &mr)) && mr.pData) {
                                using namespace DirectX::PackedVector;
                                double scale = static_cast<double>(targetOut.sdrWhiteLevel) * 0.001;
                                uint32_t tOk = 0, nOk = 0;
                                double maxErr = 0.0;
                                for (uint32_t v = 0; v < 256; ++v) {
                                    uint32_t rx = v % W, ry = v / W;
                                    auto* row = reinterpret_cast<const HALF*>(static_cast<const uint8_t*>(mr.pData) + ry * mr.RowPitch);
                                    HALF sample = row[rx * 4];
                                    double ref = scale * std::pow(static_cast<double>(v) / 255.0, 2.2);
                                    HALF nearH = XMConvertFloatToHalf(static_cast<float>(ref));
                                    HALF downH = nearH;
                                    if (XMConvertHalfToFloat(nearH) > ref && downH > 0) --downH;
                                    if (sample == nearH) ++nOk;
                                    if (sample == downH) ++tOk;
                                    double fv = XMConvertHalfToFloat(sample) / scale;
                                    double rec = 255.0 * std::pow(std::max(0.0, fv), 1.0 / 2.2);
                                    maxErr = std::max(maxErr, std::abs(rec - static_cast<double>(v)));
                                }
                                ctx->Unmap(stg.Get(), 0);
                                outMatchedTrunc = tOk;
                                outMatchedNearest = nOk;
                                outMaxCodeErr = maxErr;
                                if (maxErr < 0.25) {
                                    ok = true;
                                    break;
                                }
                            }
                        }
                    }
                    cf.Release();
                }
                cap.Stop();
            }
        } else {
            outErr = L"Offscreen ramp swap chain creation failed";
        }
    }
    DestroyWindow(h);
    if (!ok && outErr.empty()) {
        outErr = L"Offscreen ramp verification timed out";
    }
    return ok;
}

bool RenderLoop::TestSameHwndDeviceRecovery(HWND testHwnd, uint32_t width, uint32_t height,
                                            uint32_t& outRebuilds, std::wstring& outErr) {
    outRebuilds = 0;
    if (!testHwnd || !IsWindow(testHwnd)) {
        outErr = L"Invalid recovery test HWND";
        return false;
    }

    for (int cycle = 0; cycle < 3; ++cycle) {
        ComPtr<IDXGIFactory5> fac;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(fac.GetAddressOf())))) {
            outErr = L"Factory creation failed in recovery cycle";
            return false;
        }
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL lv = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     nullptr, 0, D3D11_SDK_VERSION, dev.GetAddressOf(), &lv, ctx.GetAddressOf()))) {
            outErr = L"Device creation failed in recovery cycle";
            return false;
        }

        GpuPipeline pipe;
        HdrPresenter pres;
        if (!pipe.Init(dev.Get(), ctx.Get(), outErr) ||
            !pipe.EnsureTargetSize(width, height, outErr)) {
            return false;
        }

        HRESULT hr = S_OK;
        if (!pres.Create(dev.Get(), fac.Get(), testHwnd, width, height, false, hr, outErr)) {
            pipe.Shutdown();
            return false;
        }

        ComPtr<ID3D11Device> rawOwner;
        pipe.RawTexture()->GetDevice(rawOwner.GetAddressOf());
        if (rawOwner.Get() != dev.Get()) {
            outErr = L"Resource device ownership mismatch";
            pres.Shutdown(ctx.Get());
            pipe.Shutdown();
            return false;
        }

        std::vector<uint16_t> px(static_cast<size_t>(width) * height * 4, 0);
        if (!pipe.UploadRawPixels(px.data(), width * 8, width, height, outErr)) return false;
        FrameRunParams fp{};
        fp.width = width;
        fp.height = height;
        fp.sdrWhiteLevel = 1000;
        fp.sourceMode = SourceMode::Sdr8;
        fp.resetPrevStateBuffer = true;
        PipelineRunResult rr{};
        if (!pipe.ExecuteFrame(fp, pres.BackRtv(), rr)) {
            outErr = rr.error;
            pres.Shutdown(ctx.Get());
            pipe.Shutdown();
            return false;
        }

        const bool clean = pipe.FlushSafety().status != SafetyReadStatus::Unknown && pipe.FailureCount() == 0;
        pres.Shutdown(ctx.Get());
        pipe.Shutdown();
        ctx->ClearState();
        ctx->Flush();
        if (!clean) {
            outErr = L"Rebuilt pipeline reported failures";
            return false;
        }
        if (cycle > 0) ++outRebuilds;
    }
    return outRebuilds >= 2;
}

bool RenderLoop::TestNoexceptTeardownAllocFailure(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                                                  std::wstring& outErr) {
    auto sh = std::make_shared<AppSharedState>();
    ScreenshotWorker worker(sh);
    RenderLoop loop(sh, &worker);
    static_assert(noexcept(loop.PollScreenshot(true)), "PollScreenshot must be noexcept");
    static_assert(noexcept(loop.DrainAnalysis(true)), "DrainAnalysis must be noexcept");
    static_assert(noexcept(loop.RecordError(L"")), "RecordError must be noexcept");
    static_assert(noexcept(loop.NoteError(L"")), "NoteError must be noexcept");
    static_assert(noexcept(SetShotStatus(*sh, L"")), "SetShotStatus must be noexcept");

    loop.pipeline_.SetErrorSinks(&sh->errorCount, &sh->injectedErrorCount);
    if (!loop.pipeline_.Init(dev, ctx, outErr)) return false;

    // 1. PollScreenshot(true) under simulated allocation failure must release reservation and count error.
    loop.shotReservation_ = worker.Reserve(16u);
    if (!loop.shotReservation_ || worker.ReservedBytes() != 16u) {
        outErr = L"Failed to acquire test reservation";
        loop.pipeline_.Shutdown();
        return false;
    }
    sh->testInjectShotAllocFailOnce.store(true, std::memory_order_release);
    loop.PollScreenshot(true);
    const bool shotOk = !loop.shotReservation_ && worker.ReservedBytes() == 0 &&
                        sh->injectedErrorCount.load(std::memory_order_acquire) == 1 &&
                        sh->errorCount.load(std::memory_order_acquire) == 0;

    // 2. DrainAnalysis(true) under simulated allocation failure must swallow exception and count error.
    sh->testInjectDrainAllocFailOnce.store(true, std::memory_order_release);
    loop.DrainAnalysis(true);
    const bool drainOk = sh->injectedErrorCount.load(std::memory_order_acquire) == 2 &&
                         sh->errorCount.load(std::memory_order_acquire) == 0;

    // 3. Verify RecordError/NoteError/SetShotStatus work safely with nullptr message.
    loop.RecordError(static_cast<const wchar_t*>(nullptr), E_FAIL, true);
    loop.NoteError(static_cast<const wchar_t*>(nullptr));
    SetShotStatus(*sh, static_cast<const wchar_t*>(nullptr));
    const bool nullOk = sh->injectedErrorCount.load(std::memory_order_acquire) == 3 &&
                        sh->errorCount.load(std::memory_order_acquire) == 0;

    loop.pipeline_.Shutdown();
    if (!shotOk) outErr = L"PollScreenshot alloc failure check failed";
    else if (!drainOk) outErr = L"DrainAnalysis alloc failure check failed";
    else if (!nullOk) outErr = L"Nullptr error/status safety check failed";
    return shotOk && drainOk && nullOk;
}

} // namespace wgc_itm
