#pragma once

#include "common.h"

namespace wgc_itm {

struct PipelineRunResult {
    bool ok = false;
    bool stateReady = false;
    bool bypassLatched = false;
    StateRecord latestState{};
    GpuTimingSnapshot timing{};
    std::wstring error;
    HRESULT hr = S_OK;
    bool shotQueued = false;     // screenshot surfaces copied to staging this frame
    bool shotCancelled = false;  // the request was cancelled before anything was copied
    uint64_t committedShotSeq = 0;
    bool analysisRan = false;
    uint32_t executedFlags = 0;
    bool learnQueued = false;    // Learn HUD: this frame was sampled
    bool learnFailed = false;    // Learn HUD: no resources; the frame itself is fine
};

enum class ShotPoll : uint32_t { Idle = 0, Pending = 1, Ready = 2, Failed = 3 };

// Only ValidatedSdr may authorize visibility. Unknown means "not proven safe": either the
// result is still in flight, or (failed == true) it could not be read at all.
enum class SafetyReadStatus : uint32_t { ValidatedSdr = 0, Bypass = 1, Unknown = 2 };

struct SafetyReadResult {
    SafetyReadStatus status = SafetyReadStatus::Unknown;
    bool failed = false;
    uint64_t generation = 0;       // generation of the frame the result describes
    uint64_t submittedFrame = 0;   // caller's monotonic submission number of that frame
    uint64_t failedGeneration = 0; // generation of the lost safety read when failed == true
    uint64_t failedSubmission = 0; // submission of the lost safety read when failed == true
};

// One completed analysis readback, in submission order.
struct AnalysisSample {
    LiliumMetrics metrics{};
    uint64_t seq = 0;
    uint32_t epoch = 0; // analysis reset epoch the frame was submitted under
};

struct FrameRunParams {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frameIndex = 0;
    uint32_t sdrWhiteLevel = 1000;
    uint32_t transport = 0;
    SourceMode sourceMode = SourceMode::Unknown;
    uint32_t epoch = 1;
    bool freshFrame = true;
    bool resetAdaptation = false;
    bool resetPrevStateBuffer = false;
    float dtSeconds = 0.0f;
    float effectivePeakCap = 1207.0f;
    Settings settings{};
    bool latchBypass = false;    // attachment-scoped safety latch carried across rebuilds
    bool captureShot = false;
    bool shotIncludeHud = false;
    bool shotWantBefore = false;
    uint64_t safetyGeneration = 0;
    uint64_t safetySubmission = 0; // 0 = let the pipeline number the frame
    const ShotCommitGuard* shotGuard = nullptr; // null only for offscreen callers
    uint32_t analysisEpoch = 0;
    uint64_t maskContentId = 0; // the mask this frame's settings were published with
    bool maskOverlay = false;
    uint64_t draftContentId = 0; // Learn HUD draft to draw instead of that mask; 0 = none
    bool draftOverlay = false;
    bool captureLearn = false;   // sample this frame's unfiltered luma for Learn HUD
};

// Shader view after the saved DebugMode values: the temporary cyan mask view (VIEW_MASK).
constexpr uint32_t kMaskOverlayView = 6u;
static_assert(kMaskOverlayView == kDebugModeCount);

class GpuPipeline {
public:
    GpuPipeline() = default;
    ~GpuPipeline();
    GpuPipeline(const GpuPipeline&) = delete;
    GpuPipeline& operator=(const GpuPipeline&) = delete;

    bool Init(ID3D11Device* device, ID3D11DeviceContext* ctx, std::wstring& outErr);
    void Shutdown() noexcept;
    bool IsInitialized() const { return initialized_; }

    bool EnsureTargetSize(uint32_t width, uint32_t height, std::wstring& outErr);
    bool CopyFromCapture(ID3D11Texture2D* srcTex, int cropX, int cropY, uint32_t width, uint32_t height, std::wstring& outErr);
    bool UploadRawPixels(const void* rgba16fData, uint32_t rowPitchBytes, uint32_t width, uint32_t height, std::wstring& outErr);
    bool ExecuteFrame(const FrameRunParams& params, ID3D11RenderTargetView* targetRtv, PipelineRunResult& outRes);

    // Brings the GPU copy of the UI mask in line with `mask`. Each payload is tried once per device.
    void SyncMask(const MaskFrameState& mask);
    bool MaskUploadFailed() const { return maskUploadFailed_; }
    bool MaskFallbackReady() const { return maskFallbackSrv_ != nullptr; }
    uint64_t MaskUploads() const { return maskUploads_; }
    uint64_t DrawnMaskId() const { return drawnMaskId_; } // content the last frame was masked with; 0 = none
    const MaskLeaf& ResidentMaskLeaf() const { return residentLeaf_; }
    // The Learn HUD draft, kept beside the selected mask so that leaving the review needs no reload.
    void SyncDraft(const MaskFrameState& mask);
    uint64_t DraftUploads() const { return draftUploads_; }
    uint64_t DrawnDraftId() const { return drawnDraftId_; }

    // Learn HUD samples: quarter-size min / mean / max luma of the unfiltered source. Resources exist only
    // between the first FrameRunParams::captureLearn and ReleaseLearn(). Never waits for the GPU. A sample is
    // handed out only once the safety result of its own frame, or of a later one, is known to be SDR.
    // False: nothing is ready yet. `out` receives w * h RGBA16F texels, oldest sample first.
    bool PollLearn(std::vector<uint16_t>& out, uint32_t& w, uint32_t& h);
    void ReleaseLearn() noexcept;
    bool HasLearnResources() const { return learnTex_ != nullptr; }
    uint64_t LearnDispatchCount() const { return learnDispatchCount_; }
    uint32_t LearnPending() const { return static_cast<uint32_t>(std::count(std::begin(learnPending_), std::end(learnPending_), true)); }
    uint64_t LearnUnsafeDrops() const { return learnUnsafeDrops_; } // samples thrown away because nothing proved them to be SDR
    static constexpr int kLearnRing = 3;

    // Safety latch polling, independent of drawing. FlushSafety() blocks for the latest frame.
    SafetyReadResult PollStateStaging(bool flushIfPending = false);
    SafetyReadResult FlushSafety();

    // Failures are counted per occurrence, into the owner's counters when provided.
    void SetErrorSinks(std::atomic<uint64_t>* errors, std::atomic<uint64_t>* injected) {
        errorSink_ = errors;
        injectedSink_ = injected;
    }
    uint64_t FailureCount() const { return failureCount_; }
    uint64_t InjectedFailureCount() const { return injectedCount_; }

    // Fault injection for --selftest (never set in production).
    void TestFailSafetyReads(bool fail) { testFailSafetyReads_ = fail; }
    void TestFailNextConstantUpload() { testFailConstantUploads_ = 1; }
    void TestFailNextCompositeUpload() { testFailCompositeRestore_ = true; }
    void TestFailNextAnalysisStaging() { testFailAnalysisStaging_ = 1; }
    void TestFailNextHudBuffer() { testFailHudBuffer_ = 1; }
    void TestFailNextTileBuffer() { testFailTileBuffer_ = 1; }
    void TestFailNextMetricsAlloc() { testFailMetricsAlloc_ = 1; }
    void TestFailNextMaskTexture(bool fail = true) { testFailMaskTexture_ = fail ? 1 : 0; }
    void TestFailNextMaskView() { testFailMaskView_ = 1; }
    void TestFailNextLearnAlloc(bool fail = true) { testFailLearnAlloc_ = fail ? 1 : 0; }
    void TestFailMaskFallback() { testFailMaskFallback_ = true; } // before Init
    void TestForgeMaskInvert(bool forge) { testForgeMaskInvert_ = forge; } // invert bit without an active mask
    bool TestMaskSlotUnbound() const;

    static constexpr size_t kAnalysisBacklogCap = 64;

    // Analysis overlay: appends EVERY completed readback, oldest first.
    bool PollAnalysisStaging(std::vector<AnalysisSample>& out, bool block = false);
    bool HasAnalysisResources() const { return analysisReady_ && liliumTileUav_; }
    uint32_t HudTextureSerial() const { return hudSerial_; }
    bool UploadHud(const uint8_t* rgbaPremultiplied, uint32_t rowPitchBytes);
    static AnalysisCB BuildAnalysisCB(uint32_t width, uint32_t height, const Settings& s);

    // Screenshot staging readback (never blocks unless asked to)
    bool ShotPending() const { return shotPending_; }
    ShotPoll PollShot(ShotSurfaces& out, bool block = false);
    void AbortShot() noexcept;

    // Offline helpers for --selftest
    bool RunAnalysisHarness(const void* finalRgba16f, uint32_t rowPitchBytes, uint32_t width, uint32_t height,
                            const Settings& settings, LiliumMetrics& outMetrics,
                            std::vector<uint32_t>& outWave, std::vector<uint32_t>& outCie, std::wstring& outErr);
    bool RunReductionHarness(const std::vector<TileRecord>& tiles, const StateRecord& prevState,
                             const FrameCB& cb, StateRecord& outState, std::wstring& outErr);
    bool DisassembleComputeShader(const char* entryName, std::string& outAsm) const;
    bool VerifyShaderAbi(std::wstring& outErr) const;
    bool ReadbackUintTexture(ID3D11Texture2D* tex, std::vector<uint32_t>& out) const;
    bool ReadbackTexture(ID3D11Texture2D* tex, std::vector<uint16_t>& outHalfRgba, uint32_t& outW, uint32_t& outH) const;
    bool ReadbackStageA(std::vector<uint16_t>& outHalfRgba, uint32_t& outW, uint32_t& outH) const;
    bool ReadbackState(StateRecord& outState, bool fromCurrent = true) const;
    bool WritePrevState(const StateRecord& st) const;
    bool ReadbackRaw(std::vector<uint16_t>& outHalfRgba, uint32_t& outW, uint32_t& outH) const;

    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    uint32_t TileCount() const { return tileCount_; }
    bool SupportsTypedUavStore() const { return supportsTypedUav_; }
    ID3D11Texture2D* RawTexture() const { return rawTex_.Get(); }
    ID3D11Texture2D* StageATexture() const { return texA_.Get(); }
    ID3D11Texture2D* StageBTexture() const { return texB_.Get(); }
    ID3D11Device* Device() const { return device_.Get(); }
    ID3D11Texture2D* WaveTexture() const { return texWave_.Get(); }
    ID3D11Texture2D* CieTexture() const { return texCie_.Get(); }

    static bool LoadShaderSource(std::string& outSource, std::wstring& outErr);
    static FrameCB BuildFrameCB(const FrameRunParams& params, uint32_t tileCount);
    static uint64_t ShaderCacheCompiles();
    static uint64_t ShaderCacheHits();
    static bool WarmShaderCache(std::wstring& outErr);

    // Diagnostic: zero-sentinel check for selftest
    void ResetTimers();
    GpuTimingSnapshot LastTiming() const { return lastTiming_; }
    uint64_t HansDispatchCount() const { return hansDispatchCount_; }
    bool IsBypassCarried() const { return carriedBypass_; }

private:
    bool CompileShaders(std::wstring& outErr);
    bool CreateStaticState(std::wstring& outErr);
    void ReleaseSizeDependent() noexcept;
    void UnbindAll() noexcept;
    bool UpdateFrameCB(const FrameCB& cb);
    bool UploadConstants(ID3D11Buffer* buffer, const void* data, size_t bytes);
    void CountFailure(bool injected = false) noexcept;
    bool CollectAnalysisSlot(int slot, bool block);
    void DrainStateRing(bool flushIfPending);
    void NoteSafetyState(const StateRecord& rec, uint64_t seq) noexcept; // a state that was read back
    void DropLearnSamples() noexcept;
    void LatchReadFailure(uint64_t generation, uint64_t submission) noexcept;
    void ReleaseAnalysisResources() noexcept;
    void PollQueries();
    void QueueStateCopy(int bufIdx);
    bool EnsureAnalysisResources(std::wstring& outErr);
    bool EnsureHansResources(std::wstring& outErr);
    void ReleaseHansResources() noexcept;
    bool RunHansPasses(ID3D11ShaderResourceView* filteredSrv);
    bool EnsureLearnResources();
    bool QueueLearnSample(); // call while texA_ still holds the unfiltered picture
    bool EnsureFinalTargets(bool needComposite, std::wstring& outErr);
    void DrawPresent(ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* filtered, int stateIdx);
    void DrawComposite(ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* filtered, int stateIdx);
    void RunAnalysisPasses(uint32_t analysisEpoch);
    bool CreateMaskTexture(uint32_t w, uint32_t h, const uint8_t* r8, bool failTexture, bool failView,
                           ComPtr<ID3D11Texture2D>& outTex, ComPtr<ID3D11ShaderResourceView>& outSrv);
    void ReleaseMask() noexcept;
    bool VerifyMaskBindings(ID3DBlob* blob, const wchar_t* shader, std::wstring& outErr) const;
    bool CheckMemoryBudget(uint32_t w, uint32_t h, std::wstring& outErr) const;
    bool FitsVideoMemory(uint64_t needed) const;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> ctx_;
    bool initialized_ = false;
    bool supportsTypedUav_ = false;

    ComPtr<ID3DBlob> csUnpackBlob_;
    ComPtr<ID3DBlob> csReduceBlob_;
    ComPtr<ID3DBlob> csHansDownBlob_;
    ComPtr<ID3DBlob> csHansBlurHBlob_;
    ComPtr<ID3DBlob> csHansBlurVBlob_;
    ComPtr<ID3DBlob> vsQuadBlob_;
    ComPtr<ID3DBlob> psRcasBlob_;
    ComPtr<ID3DBlob> psDebandFineBlob_;
    ComPtr<ID3DBlob> psDebandWideBlob_;
    ComPtr<ID3DBlob> psPresentBlob_;
    ComPtr<ID3DBlob> csLiliumAnalyzeBlob_;
    ComPtr<ID3DBlob> csLiliumReduceBlob_;
    ComPtr<ID3DBlob> psCompositeBlob_;

    ComPtr<ID3D11ComputeShader> csUnpack_;
    ComPtr<ID3D11ComputeShader> csReduce_;
    ComPtr<ID3D11ComputeShader> csHansDown_;
    ComPtr<ID3D11ComputeShader> csHansBlurH_;
    ComPtr<ID3D11ComputeShader> csHansBlurV_;
    ComPtr<ID3D11VertexShader> vsQuad_;
    ComPtr<ID3D11PixelShader> psRcas_;
    ComPtr<ID3D11PixelShader> psDebandFine_;
    ComPtr<ID3D11PixelShader> psDebandWide_;
    ComPtr<ID3D11PixelShader> psPresent_;
    ComPtr<ID3D11ComputeShader> csLiliumAnalyze_;
    ComPtr<ID3D11ComputeShader> csLiliumReduce_;
    ComPtr<ID3D11PixelShader> psComposite_;
    ComPtr<ID3D11Buffer> analysisCb_;
    ComPtr<ID3D11SamplerState> linearClampSampler_;

    // Custom UI mask: device-lifetime zero fallback plus the current payload (both immutable R8_UNORM).
    ComPtr<ID3D11Texture2D> maskFallbackTex_;
    ComPtr<ID3D11ShaderResourceView> maskFallbackSrv_;
    ComPtr<ID3D11Texture2D> maskTex_;
    ComPtr<ID3D11ShaderResourceView> maskSrv_;
    uint64_t residentId_ = 0;  // content in maskTex_; 0 = none
    MaskLeaf residentLeaf_{};
    uint64_t attemptedId_ = 0; // last payload tried, successful or not
    bool maskUploadFailed_ = false;
    uint64_t maskUploads_ = 0;
    uint64_t drawnMaskId_ = 0;
    ID3D11ShaderResourceView* frameMaskSrv_ = nullptr; // what every draw of the current frame binds at t10
    ComPtr<ID3D11Texture2D> draftTex_;
    ComPtr<ID3D11ShaderResourceView> draftSrv_;
    uint64_t draftId_ = 0; // last draft tried, successful or not
    uint64_t draftUploads_ = 0;
    uint64_t drawnDraftId_ = 0;
    int testFailMaskTexture_ = 0;
    int testFailMaskView_ = 0;
    bool testFailMaskFallback_ = false;
    bool testForgeMaskInvert_ = false;

    // Lazily created quarter-res HAnS local highlight resources
    uint32_t hansW_ = 0;
    uint32_t hansH_ = 0;
    ComPtr<ID3D11Texture2D> hansRawTex_;
    ComPtr<ID3D11ShaderResourceView> hansRawSrv_;
    ComPtr<ID3D11UnorderedAccessView> hansRawUav_;
    ComPtr<ID3D11Texture2D> hansTmpTex_;
    ComPtr<ID3D11ShaderResourceView> hansTmpSrv_;
    ComPtr<ID3D11UnorderedAccessView> hansTmpUav_;
    ComPtr<ID3D11Texture2D> hansOutTex_;
    ComPtr<ID3D11ShaderResourceView> hansOutSrv_;
    ComPtr<ID3D11UnorderedAccessView> hansOutUav_;

    // Learn HUD sampling target and readback ring
    ComPtr<ID3D11Texture2D> learnTex_;
    ComPtr<ID3D11UnorderedAccessView> learnUav_;
    ComPtr<ID3D11Texture2D> learnStage_[kLearnRing];
    bool learnPending_[kLearnRing]{};
    uint64_t learnGen_[kLearnRing]{}, learnSubmission_[kLearnRing]{}, learnSubmitSeq_[kLearnRing]{}; // the frame it shows
    int learnWrite_ = 0, learnRead_ = 0;
    uint64_t learnDispatchCount_ = 0, learnUnsafeDrops_ = 0;
    int testFailLearnAlloc_ = 0;

    // Lazily created analysis / screenshot resources
    ComPtr<ID3D11Texture2D> texFinal_;
    ComPtr<ID3D11RenderTargetView> rtvFinal_;
    ComPtr<ID3D11ShaderResourceView> srvFinal_;
    ComPtr<ID3D11Texture2D> texComposite_;
    ComPtr<ID3D11RenderTargetView> rtvComposite_;
    ComPtr<ID3D11Buffer> liliumTileBuf_;
    ComPtr<ID3D11ShaderResourceView> liliumTileSrv_;
    ComPtr<ID3D11UnorderedAccessView> liliumTileUav_;
    ComPtr<ID3D11Texture2D> texWave_;
    ComPtr<ID3D11ShaderResourceView> srvWave_;
    ComPtr<ID3D11UnorderedAccessView> uavWave_;
    ComPtr<ID3D11Texture2D> texCie_;
    ComPtr<ID3D11ShaderResourceView> srvCie_;
    ComPtr<ID3D11UnorderedAccessView> uavCie_;
    ComPtr<ID3D11Texture2D> texHud_;
    ComPtr<ID3D11ShaderResourceView> srvHud_;
    ComPtr<ID3D11Buffer> metricsBuf_;
    ComPtr<ID3D11UnorderedAccessView> metricsUav_;

    ComPtr<ID3D11Buffer> frameCb_;
    ComPtr<ID3D11RasterizerState> rasterSolidNoCull_;
    ComPtr<ID3D11BlendState> blendOpaque_;
    ComPtr<ID3D11DepthStencilState> depthDisabled_;

    // Size-dependent resources
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t tilesX_ = 0;
    uint32_t tilesY_ = 0;
    uint32_t tileCount_ = 0;

    ComPtr<ID3D11Texture2D> rawTex_;
    ComPtr<ID3D11ShaderResourceView> rawSrv_;
    ComPtr<ID3D11Texture2D> texA_;
    ComPtr<ID3D11ShaderResourceView> srvA_;
    ComPtr<ID3D11RenderTargetView> rtvA_;
    ComPtr<ID3D11UnorderedAccessView> uavA_;
    ComPtr<ID3D11Texture2D> texB_;
    ComPtr<ID3D11ShaderResourceView> srvB_;
    ComPtr<ID3D11RenderTargetView> rtvB_;

    ComPtr<ID3D11Buffer> tileBuf_;
    ComPtr<ID3D11ShaderResourceView> tileSrv_;
    ComPtr<ID3D11UnorderedAccessView> tileUav_;

    ComPtr<ID3D11Buffer> stateBuf_[2];
    ComPtr<ID3D11ShaderResourceView> stateSrv_[2];
    ComPtr<ID3D11UnorderedAccessView> stateUav_[2];
    int currStateIdx_ = 0;

    // Async state staging ring (no GPU stall)
    static constexpr int kStageRing = 4;
    ComPtr<ID3D11Buffer> stateStage_[kStageRing];
    bool stateStagePending_[kStageRing]{};
    uint64_t stateStageFrame_[kStageRing]{};
    int stateStageWriteIdx_ = 0;
    uint64_t lastReadStateFrame_ = 0;
    bool hasReadState_ = false;
    StateRecord lastReadState_{};
    bool carriedBypass_ = false;
    // By submitCounter_, since the state buffer was last reset. The bypass bit never clears by itself, so a
    // safe frame also vouches for every one before it.
    uint64_t validatedSafeSeq_ = 0;
    uint64_t failedSafetySeq_ = 0;
    bool hasRendered_ = false;
    bool stateCopyMissed_ = false;

    ComPtr<ID3D11Buffer> metricsStage_[kStageRing];
    bool metricsPending_[kStageRing]{};
    uint64_t metricsSeq_[kStageRing]{};
    int metricsWriteIdx_ = 0;
    uint64_t metricsSubmit_ = 0;
    uint32_t metricsEpoch_[kStageRing]{};
    std::array<AnalysisSample, kAnalysisBacklogCap> analysisBacklog_{}; // fixed-cap, zero-alloc collect
    size_t analysisBacklogCount_ = 0;
    bool analysisReady_ = false;
    uint32_t hudSerial_ = 0;

    std::atomic<uint64_t>* errorSink_ = nullptr;
    std::atomic<uint64_t>* injectedSink_ = nullptr;
    uint64_t failureCount_ = 0;
    uint64_t injectedCount_ = 0;
    bool testFailSafetyReads_ = false;
    int testFailConstantUploads_ = 0;
    bool testFailCompositeRestore_ = false;
    int testFailAnalysisStaging_ = 0;
    int testFailMetricsAlloc_ = 0;

    uint64_t stateStageGen_[kStageRing]{};
    uint64_t stateStageSubmission_[kStageRing]{};
    uint64_t lastSubmittedGen_ = 0;
    uint64_t lastSubmission_ = 0;
    uint64_t lastReadGen_ = 0;
    uint64_t lastReadSubmission_ = 0;
    // A lost result stays latched until the owner consumes it through PollStateStaging/FlushSafety.
    bool readFailurePending_ = false;
    uint64_t failedGen_ = 0;
    uint64_t failedSubmission_ = 0;
    int testFailHudBuffer_ = 0;
    int testFailTileBuffer_ = 0;

    ComPtr<ID3D11Texture2D> shotStageAfter_;
    ComPtr<ID3D11Texture2D> shotStageBefore_;
    bool shotPending_ = false;

    // 8-slot GPU timestamp & disjoint query ring
    static constexpr int kQueryRing = 8;
    struct QuerySlot {
        ComPtr<ID3D11Query> disjoint;
        ComPtr<ID3D11Query> tsStart;
        ComPtr<ID3D11Query> tsUnpackEnd;
        ComPtr<ID3D11Query> tsFilterEnd;
        ComPtr<ID3D11Query> tsToneEnd;
        bool inFlight = false;
        uint64_t submitSeq = 0;
    };
    QuerySlot queries_[kQueryRing]{};
    int queryWriteIdx_ = 0;
    uint64_t submitCounter_ = 0;
    uint64_t hansDispatchCount_ = 0;
    GpuTimingSnapshot lastTiming_{};
    double lastTimingQpcMs_ = 0.0;
};

} // namespace wgc_itm
