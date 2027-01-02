#pragma once

#include "common.h"
#include "display.h"
#include "render_loop.h"
#include "telemetry.h"
#include "screenshot.h"
#include "ui_mask.h"
#include "hud_learner.h"

namespace wgc_itm {

struct OverlayDecisionInput {
    bool attached = false;
    bool panicActive = false;
    bool overlayEnabled = false;
    bool sourceAcknowledgedSdr = false;
    bool explicitNativeBypass = false;
    bool activeConflictBlock = false;
    bool conflictLatched = false;
    bool targetAlive = false;
    bool geometryValid = false;
    bool obstructionClear = true;
    std::wstring obstructionReason;
    ForegroundVerdict fgVerdict = ForegroundVerdict::DenyNullOrUninspectable;
    bool renderReady = false;
    bool alpha0Priming = false;
    bool heartbeatStalled = false;
    bool primingTimedOut = false;
    bool recovering = false;
    bool nativeLatch = false;
    bool faulted = false;
};

struct OverlayDecisionOutput {
    OverlayState nextState = OverlayState::Detached;
    bool shouldShow = false;
    bool shouldCapture = false;
    std::wstring reason;
};

// What the final show decision looks at, sampled once.
struct ShowSnapshot {
    bool geomOk = false;
    GeometryEval ev{};
    ForegroundVerdict fg = ForegroundVerdict::DenyNullOrUninspectable;
    bool obstructionClear = false;
};

// What to tell the user after a recording that made no mask. `timedOutSec`: its length if its time ran out, else 0.
const wchar_t* LearnFailureText(LearnFailure f, const LearnProgress& counts, double timedOutSec);

class OverlayHost {
public:
    explicit OverlayHost(std::shared_ptr<AppSharedState> shared);
    ~OverlayHost();
    OverlayHost(const OverlayHost&) = delete;
    OverlayHost& operator=(const OverlayHost&) = delete;

    bool Init(bool registerHotkeys);
    void Shutdown() noexcept;
    void Tick();
    void DrainCommands();

    // Pure state-machine evaluator (unit-tested in --selftest)
    static OverlayDecisionOutput EvaluateState(const OverlayDecisionInput& in);
    // Plain-language banner text for an internal state reason (display only; LastStateReason() is unchanged).
    static std::wstring FriendlyBannerReason(OverlayState state, const std::wstring& rawReason);

    // Main-thread control methods (strictly asserted on ownerThreadId_)
    bool AttachTarget(HWND targetHwnd, bool allowSdrForSmoke = false);
    bool StartHdrTarget(HWND targetHwnd, bool allowSdrForSmoke = false,
                        DWORD expectedPid = 0, DWORD expectedTid = 0);
    void ResumeFromSdr(uint64_t expectedAttachId);
    void RetryCurrentTarget(uint64_t expectedAttachId);
    void RetryHotkeys();
    void DetachTarget(const std::wstring& reason = L"Detached");
    void PanicHideAndDetach();
    void ToggleOverlay(uint64_t expectedAttachId = 0);
    void ToggleSplitPreview();
    void SetSourceAcknowledgedSdr(bool ack);
    void SetExplicitNativeBypass(bool native);
    void StartForegroundCountdown();
    void CancelForegroundCountdown(uint64_t expectedSeq);
    void RefreshWindowList();
    void RefreshPresets();
    // The dirty marker follows from the clean baseline. Single edits pass false, so a keyboard slider run survives them.
    // A changed uiMaskFile is always published together with the matching mask state.
    enum MaskApply : uint32_t { kMaskKeep = 0, kMaskClearOverlay = 1, kMaskReload = 2 };
    void ApplySettings(const Settings& s, bool replacesBaseline = true, uint32_t maskApply = kMaskKeep);
    bool LoadPreset(const std::wstring& name, std::wstring& outErr, bool recordUndo = true, uint64_t opToken = 0);
    bool SavePreset(const std::wstring& name, std::wstring& outErr, bool replaceIfExists = true,
                    bool onlyIfActive = false, uint64_t opToken = 0);
    void RestoreDefaults();
    void ApplyStarter(DisplayStarter starter);
    void UndoLastChange(); // one step: settings together with the preset they belonged to
    void MatchEdgeWhite();
    void MatchDisplayPeak(uint64_t expectedAttachId, HWND hwnd = nullptr, DWORD pid = 0, DWORD tid = 0);
    void DragDisplayPeak(uint64_t gestureId, float peakNits, bool cancel);
    void RequestVerifyTransport();
    void EditSetting(SettingField field, SettingOp op, float value);
    void ToggleAnalysis();
    void CaptureScreenshot(uint64_t expectedAttachId = 0);
    void CaptureScreenshotForAttach(uint64_t expectedAttachId);
    void ResetSessionMax();
    void CycleMask(int step, uint64_t catalogSerial); // None and the listed files form one ring
    void RefreshMasks();                              // rereads the folder and the selected file
    void ToggleMaskOverlay(const MaskLeaf& expectedLeaf, uint64_t expectedContentId, bool onlyOff = false);
    // Learn HUD. Everything after Start names the session it was clicked in; anything else is stale.
    // `clicked`: the Add to Mask command behind it; nothing starts if that mask is no longer the current one.
    void StartLearnHud(bool addToMask, const HostCommand* clicked = nullptr);
    void CancelLearnHud(uint64_t session);
    void ToggleLearnRegion(uint64_t session, uint32_t region);
    void SaveLearnHud(uint64_t session, uint64_t included);
    void RetryLearnHud(uint64_t session);
    LearnHudState LearnState() const { return learn_.state; }
    void RevokeShowPermission(); // immediate and final: used on shutdown

    bool CanPublishActiveCapture() const;
    HWND HostHwnd() const { return hostHwnd_; }
    HWND OverlayHwnd() const { return overlayHwnd_; }
    OverlayState State() const { return state_; }
    bool IsRenderReady() const { return renderReadyForGen_; }
    bool HasTarget() const { return target_.valid; }
    uint64_t AttachId() const { return attachId_; }
    bool SourceAcknowledged() const { return sourceAckSdr_; }
    bool CountdownActive() const { return countdownActive_; }
    uint64_t CountdownSeq() const { return countdownSeq_; }
    int CountdownRemainingMs() const {
        return countdownActive_ ? std::max(0, static_cast<int>(countdownDeadlineMs_ - QpcNowMs())) : 0;
    }
    std::wstring ActiveTargetDeviceName() const { return targetDeviceName_; }
    DWORD TargetPid() const { return target_.pid; }
    // The final show decision as it stands now, with the overlay already placed (--selftest).
    bool ShowGatePasses() { return CanShowOverlayNow(SampleShowSnapshot(), true); }
    std::wstring ActiveTelemetryDeviceName() const {
        return telemetryWorker_ ? telemetryWorker_->CurrentDeviceName() : std::wstring{};
    }
    std::wstring LastStateReason() const { return stateReason_; }
    const FileIdentity& LastSavedPresetIdentity() const { return lastSavedPreset_; } // --selftest cleanup
    bool RegisterConfiguredHotkeys(bool& outAllOk, bool& outPanicOk);
    void UnregisterConfiguredHotkeys();
    void PushUiSnapshot();

    bool ShowOverlayAdjacent(const RECT& clientScreenRect);
    void HideOverlayImmediate();

private:
    static LRESULT CALLBACK HostWndProc(HWND h, UINT m, WPARAM w, LPARAM l);
    static LRESULT CALLBACK OverlayWndProc(HWND h, UINT m, WPARAM w, LPARAM l);
    void AssertOwnerThread() const;
    void ResetCaptureGeneration(bool clearReady, bool clearAlpha0);
    void SyncGeometryCommand(bool valid, const GeometryEval& eval);
    void PushGeometryCommand(GeometryCommand cmd);
    bool RefreshCatalog();
    void AdoptReportedPeak(const OutputInfo& output);
    void RefreshAttachedPeak();   // peak only: never hides the overlay or resets capture
    void RefreshListedOutputs();
    Settings CurrentSettings() const;
    std::wstring PresetsDir() const; // empty: this host may not touch presets
    void CaptureUndo();
    bool FinishPresetOp(bool ok, const std::wstring& err, uint64_t opToken);
    bool EnsureOverlayWindowCreated();
    bool VerifyOverlayAffinity();
    void ExecuteCommand(const HostCommand& cmd);
    bool ConflictMatches(const ConflictSnapshot& c) const;
    bool HasFreshVerifiedConflictClearLocked(DWORD pid, const std::wstring& deviceName) const;
    void ApplyConflictSample(const ConflictSnapshot& c);
    void LatchConflict();
    void RevokeAckForUnknownTelemetry();
    void ConsumePendingPositive();
    void CancelShotRequests(const wchar_t* reason);
    bool RevalidateShowPermit(GeometryEval& ev);
    ShowSnapshot SampleShowSnapshot();
    // The single final gate, used by Tick() and by the alpha restore.
    bool CanShowOverlayNow(const ShowSnapshot& now, bool overlayMustBePlaced);
    void OnValidatedFrame(uint64_t generation); // ready; ends device-loss recovery
    uint64_t AdvanceGeneration(const uint64_t* newAttachId = nullptr);
    void SuspendAfterShowFailure(const wchar_t* reason, bool countError = false, bool injected = false);
    bool EnsureMaskWorker();
    void RequestMask(const MaskLeaf& leaf, bool createFolder); // every request supersedes the last one
    void PollMask();                // worker completions and render feedback
    void ClearMaskOverlay();
    void PublishMaskContent(MaskPixels pixels, MaskStatus status); // a new content ID, also for a clear
    void AdoptMaskCatalog(const std::shared_ptr<const MaskCatalog>& found);
    std::wstring MasksDir() const;  // empty: this host may not touch masks
    void PollLearn(double nowMs);
    bool LearnPictureLive() const;  // HDR is on screen and frames are arriving
    void StopLearnSampling();
    void EndLearn(LearnHudState state, const wchar_t* message); // drops the draft; the selected mask is as it was
    // Saving needs neither the game nor the GPU. Once it has begun it always runs to its end, so that a file
    // that was written is also the one in use.
    bool LearnSaving() const { return learn_.state == LearnHudState::Processing && learn_.saving; }
    void AbortLearn(const wchar_t* message); // while saving: only takes the preview off the screen
    void CheckLearnAborts(); // whatever makes the recording or the draft worthless
    void PublishDraft(MaskPixels pixels, bool overlay);
    void ReleaseHeldLearnDraft(); // the saved draft, if it is still up; its file and the reload go on

    std::shared_ptr<AppSharedState> shared_;
    DWORD ownerThreadId_ = 0;
    DisplayCatalog catalog_;
    std::unique_ptr<RenderLoop> renderLoop_;
    std::unique_ptr<TelemetryWorker> telemetryWorker_;
    std::unique_ptr<ScreenshotWorker> screenshotWorker_;
    uint64_t attachId_ = 0;
    uint64_t readyGeneration_ = 0; // generation whose validated frame made renderReady true
    uint64_t attachGeneration_ = 0;   // first generation of the current attachment
    uint64_t telemetryGeneration_ = 0;
    double telemetryDeadlineMs_ = 0.0; // a known status must be refreshed before this
    bool telemetryWasKnown_ = false;
    bool telemetryDropped_ = false;
    bool safetyReadUnresolved_ = false;
    bool showRevoked_ = false;
    float currentEffectivePeakCap_ = 0.0f;
    DisplayPeakReport attachedPeak_{};   // last adopted; acknowledged to the telemetry worker
    std::wstring attachedPeakDevice_;    // the display it came from

    HWND hostHwnd_ = nullptr;
    HWND overlayHwnd_ = nullptr;
    bool hotkeysRegistered_ = false;
    bool allHotkeysOk_ = false;
    bool panicHotkeyOk_ = false;
    HotkeyConfig hotkeys_{};

    OverlayState state_ = OverlayState::Detached;
    std::wstring stateReason_ = L"Ready (detached)";
    TargetIdentity target_{};
    std::wstring targetDeviceName_;
    std::wstring attachErrorBanner_;
    double attachErrorUntilMs_ = 0.0;
    bool allowSdrForSmoke_ = false;
    bool sourceAckSdr_ = false;
    bool explicitNative_ = false;
    bool overlayEnabled_ = true;
    bool renderReadyForGen_ = false;
    bool nativeLatch_ = false;
    bool conflictLatched_ = false;
    DWORD lastConflictPid_ = 0;
    std::wstring lastConflictDevice_;
    bool recovering_ = false;
    bool heartbeatStalled_ = false;
    bool primingTimedOut_ = false;
    bool faulted_ = false;
    uint32_t lastWhiteLevel_ = 0;
    bool lastOutputIsHdr_ = false;
    double suspendClearSinceMs_ = 0.0;
    double stallRecoverAfterMs_ = 0.0;
    bool alpha0Active_ = false;
    bool placementInjected_ = false;
    uint32_t swpRetryCount_ = 0;

    // Last pushed geometry cache (avoid 8 ms renderCmdEvent spam)
    bool hasLastPushedGeom_ = false;
    GeometryCommand lastPushedGeom_{};

    // Cached visible geometry/Z-order to skip redundant 125 Hz Win32 calls
    bool affinityVerified_ = false;
    RECT lastShownRect_{};
    HWND lastShownTarget_ = nullptr;

    bool countdownActive_ = false;
    uint64_t countdownSeq_ = 0;
    double countdownDeadlineMs_ = 0.0;
    std::wstring presetName_ = L"Default";
    std::wstring presetError_;
    bool presetDirty_ = false;
    Settings cleanSettings_{}; // what the active preset holds on disk (factory values before any load)
    uint64_t presetOpToken_ = 0;
    FileIdentity lastSavedPreset_{};
    bool presetOpOk_ = true;
    DebugMode prevPreviewBeforeSplit_ = DebugMode::Off;
    double lastStatusPushMs_ = 0.0;
    double lastListCheckMs_ = 0.0;

    struct UndoState {
        bool valid = false;
        Settings settings{};
        std::wstring presetName;
        Settings cleanSettings{}; // the dirty marker follows from settings vs. this baseline
        DebugMode prevPreview = DebugMode::Off;
    };
    UndoState undo_{};

    // Peak and Limit as they were when the current Peak drag began.
    struct PeakDrag {
        uint64_t id = 0;
        float startPeak = 0.0f;
        float startEdge = 0.0f;
        float lastPeak = 0.0f; // values this drag last applied: anything else means another edit intervened
        float lastEdge = 0.0f;
    };
    PeakDrag peakDrag_{};

    // Custom UI mask. shared_->maskFrame is written only by this thread, under the shared lock.
    std::unique_ptr<MaskWorker> maskWorker_;
    uint64_t maskRequestSerial_ = 0; // latest request; any other completion is stale
    uint64_t maskContentSerial_ = 0;
    uint64_t maskCatalogSerial_ = 0;
    uint64_t maskRenderSeen_ = 0;    // MaskRenderResult::changes already handled
    std::shared_ptr<const MaskCatalog> maskCatalog_ = std::make_shared<MaskCatalog>();
    MaskStatus maskStatus_ = MaskStatus::None;
    bool maskRefreshing_ = false;
    bool maskScanned_ = false;       // until a first scan finishes, every request may create the folder

    // Learn HUD. The thread behind it starts with the first recording.
    LearnHudWorker learnWorker_;
    LearnHudStatus learn_{};           // what Control Studio shows
    uint64_t learnSessionSerial_ = 0;
    uint64_t learnRunSerial_ = 0;
    uint64_t learnRun_ = 0;            // one per attempt at recording; 0 = none
    uint64_t learnDraftSerial_ = 0;
    uint64_t learnRebuilds_ = 0;       // previews still being made
    double learnDeadlineMs_ = 0.0;     // end of the countdown or of the recording
    double learnBeganMs_ = 0.0;        // start of the recording
    double learnTimedOutSec_ = 0.0;    // how long it was when its time ran out; 0 = it has not
    TargetIdentity learnTarget_{};     // the window it is about
    uint64_t learnAttachId_ = 0;
    uint32_t learnW_ = 0, learnH_ = 0; // picture size once the countdown began
    MaskPixels learnBase_;             // Add to Mask: the mask as it was at the click
    bool learnBaseInvert_ = false;
    bool learnHoldDraft_ = false;      // saved: show the draft until its PNG has been loaded
    uint64_t learnHoldMaskSerial_ = 0; // the mask request that loads it
    bool learnAbortAfterSave_ = false; // something ended the review while its mask was being saved
    friend struct LearnHostProbe;      // --selftest: puts a real draft up for review without a game
};

} // namespace wgc_itm
