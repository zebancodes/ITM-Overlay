#include "overlay.h"
#include "profiles.h"

#include <cassert>

namespace wgc_itm {

namespace {

constexpr wchar_t kHostClass[]    = L"WgcItmHostDispatcher_v1";
constexpr wchar_t kOverlayClass[] = L"WgcItmOverlayPopup_v1";

OverlayHost* GetHostFromHwnd(HWND h) {
    return reinterpret_cast<OverlayHost*>(GetWindowLongPtrW(h, GWLP_USERDATA));
}

bool SameRect(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

constexpr wchar_t kNoPresetsFolder[] = L"The presets folder is not available.";
constexpr wchar_t kLearnStopped[] = L"Learn HUD stopped because HDR was stopped. Your mask has not changed.";

std::wstring StripStatePrefix(const std::wstring& reason) {
    static constexpr const wchar_t* kPrefixes[] = {
        L"Blocked: ",
        L"Suspended: ",
        L"Recovering: ",
        L"Fault: ",
        L"Detached: "
    };
    for (const wchar_t* p : kPrefixes) {
        const size_t n = std::wcslen(p);
        if (reason.size() >= n && reason.compare(0, n, p) == 0) {
            return reason.substr(n);
        }
    }
    return reason;
}

bool IsOverlayPlacedAboveTarget(HWND target, HWND overlay) {
    if (!target || !overlay || !IsWindow(target) || !IsWindow(overlay)) return false;
    HWND cur = GetWindow(target, GW_HWNDPREV);
    int steps = 0;
    constexpr int kMaxWalk = 64;
    while (cur && steps < kMaxWalk) {
        ++steps;
        if (cur == target) return false;
        if (cur == overlay) return true;
        if (IsWindow(cur) && IsWindowVisible(cur) && !IsIconic(cur) &&
            !DisplayCatalog::IsWindowCloaked(cur)) {
            RECT wr{};
            RECT raw{};
            const bool haveBounds = DisplayCatalog::GetExtendedFrameBounds(cur, wr);
            if (haveBounds || (!GetWindowRect(cur, &raw) && IsWindow(cur))) {
                return false;
            }
        }
        cur = GetWindow(cur, GW_HWNDPREV);
    }
    return false;
}

} // namespace

std::wstring OverlayHost::FriendlyBannerReason(OverlayState state, const std::wstring& rawReason) {
    const std::wstring core = StripStatePrefix(rawReason);
    if (core.empty()) return OverlayStateLabel(state);

    static constexpr const wchar_t* kStudioInTheWay =
        L"Click your game window to view HDR (Control Studio is on the same monitor).";
    static constexpr const wchar_t* kPlacing = L"Positioning the HDR overlay. Trying again.";
    static constexpr const wchar_t* kNoPicture = L"No picture received from the game yet. Trying again.";
    static constexpr const wchar_t* kCovered = L"Another window is covering the game.";
    static constexpr std::pair<const wchar_t*, const wchar_t*> kPlain[] = {
        { L"Control Studio focused on target monitor", kStudioInTheWay },
        { L"Obstructed by Control Studio", kStudioInTheWay },
        { L"Another app active on target monitor", L"Another app is active on the game's display. Click your game window to view HDR." },
        { L"Geometry invalid / minimized / non-HDR", L"The game is minimized, hidden, or not on an HDR display." },
        { L"Shell / system UI active", L"Hidden while Windows menus are open. Click your game window to view HDR." },
        { L"Move/size or menu mode", L"Hidden while the window is being moved or resized, or a menu is open." },
        { L"Foreground unavailable or locked", L"Hidden while the screen is locked or switching windows." },
        { L"Render heartbeat stalled", L"Graphics paused briefly. Recovering automatically." },
        { L"Capture priming timed out", kNoPicture },
        { L"No valid capture frame (priming timeout)", kNoPicture },
        { L"Alpha-0 prime timed out", kNoPicture },
        { L"Target obstructed by top-level window", kCovered },
        { L"Obstructed by top-level window", kCovered },
        { L"Window above the target cannot be measured", kCovered },
        { L"Stabilizing foreground/geometry", L"Getting ready to show HDR." },
        { L"Recovering from device loss", L"Restarting graphics." },
        { L"Restarting graphics", L"Restarting graphics." },
        { L"Acknowledge SDR-only source before arming", L"Check that the game is in SDR, then start HDR again." },
        { L"Show conditions changed", kPlacing },
        { L"Show conditions changed during priming", kPlacing },
        { L"Overlay is not where the frame belongs", kPlacing },
        { L"Failed positioning overlay", kPlacing },
        { L"Failed positioning alpha-0 prime", kPlacing },
        { L"Alpha-0 priming unavailable", kPlacing },
        { L"Alpha-0 placement failed", kPlacing },
        { L"Failed restoring overlay opacity", kPlacing },
        { L"Display settings changed", L"Display settings changed. Restarting HDR." },
        { L"Invalid target window", L"The window is no longer available." },
        { L"Target hidden or minimized", L"The window is hidden or minimized. Restore it first." },
        { L"Target cloaked", L"The window is on another virtual desktop or hidden by Windows." },
        { L"Topmost target refused", L"The window is set to always stay on top. Turn that off first." },
        { L"Target not on any monitor", L"The window is off-screen. Move it onto your HDR display." },
        { L"Target monitor not in active catalog", L"The window's display was not found. Click Refresh and try again." },
        { L"Target spans multiple monitors", L"The window crosses two displays. Move it fully onto your HDR display." },
        { L"Ambiguous display clone path", L"This display is duplicated. Use Extend instead of Duplicate in Windows." },
        { L"Target output is SDR (HDR required)", L"The window is on an SDR display. Move it to a display with Windows HDR on." },
        { L"Invalid SDR white level", L"Windows did not report this display's SDR brightness. Turn Windows HDR off and on." },
    };
    for (const auto& [raw, plain] : kPlain) {
        if (core == raw) return plain;
    }
    if (core.compare(0, 14, L"Obstructed by ") == 0) return kCovered; // ends in an internal window class name
    return core;
}

OverlayHost::OverlayHost(std::shared_ptr<AppSharedState> shared)
    : shared_(std::move(shared)) {}

OverlayHost::~OverlayHost() {
    Shutdown();
}

void OverlayHost::AssertOwnerThread() const {
    if (ownerThreadId_ != 0 && GetCurrentThreadId() != ownerThreadId_) {
        assert(false && "OverlayHost mutated off its owner thread!");
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
    }
}

OverlayDecisionOutput OverlayHost::EvaluateState(const OverlayDecisionInput& in) {
    OverlayDecisionOutput out{};
    if (in.panicActive) {
        out.nextState = OverlayState::Detached;
        out.reason = L"Stopped";
        return out;
    }
    if (!in.attached) {
        out.nextState = OverlayState::Detached;
        out.reason = L"Stopped";
        return out;
    }
    if (in.faulted) {
        out.nextState = OverlayState::Fault;
        out.reason = L"Could not start graphics. Click Retry or Stop.";
        return out;
    }
    if (in.explicitNativeBypass || in.nativeLatch || in.activeConflictBlock || in.conflictLatched) {
        out.nextState = OverlayState::Blocked;
        if (in.activeConflictBlock || in.conflictLatched) {
            out.reason = L"Driver HDR is active. Turn off RTX HDR for this window.";
        } else if (in.explicitNativeBypass) {
            out.reason = L"HDR conversion is turned off in Advanced -> Diagnostics.";
        } else {
            out.reason = L"Input looks like HDR or invalid pixels. Check in-game HDR and Auto HDR.";
        }
        return out;
    }
    if (!in.sourceAcknowledgedSdr) {
        out.nextState = OverlayState::Blocked;
        out.reason = L"Acknowledge SDR-only source before arming";
        return out;
    }
    if (!in.overlayEnabled) {
        out.nextState = OverlayState::ArmedHidden;
        out.reason = L"Paused — window still selected";
        return out;
    }
    if (!in.targetAlive) {
        out.nextState = OverlayState::Detached;
        out.reason = L"Target closed";
        return out;
    }
    if (!in.geometryValid) {
        out.nextState = OverlayState::Suspended;
        out.reason = L"Geometry invalid / minimized / non-HDR";
        return out;
    }
    if (!in.obstructionClear) {
        out.nextState = OverlayState::Suspended;
        out.reason = in.obstructionReason.empty()
            ? L"Target obstructed by top-level window"
            : in.obstructionReason;
        return out;
    }
    switch (in.fgVerdict) {
    case ForegroundVerdict::AllowTarget:
    case ForegroundVerdict::AllowOffMonitorStudio:
    case ForegroundVerdict::AllowOffMonitorOther:
        break;
    case ForegroundVerdict::DenyShellClass:
        out.nextState = OverlayState::Suspended;
        out.reason = L"Suspended: Shell / system UI active";
        return out;
    case ForegroundVerdict::DenyMoveSizeOrMenu:
        out.nextState = OverlayState::Suspended;
        out.reason = L"Suspended: Move/size or menu mode";
        return out;
    case ForegroundVerdict::DenyTargetMonitorOther:
        out.nextState = OverlayState::Suspended;
        out.reason = L"Suspended: Another app active on target monitor";
        return out;
    case ForegroundVerdict::DenyTargetMonitorStudio:
        out.nextState = OverlayState::Suspended;
        out.reason = L"Suspended: Control Studio focused on target monitor";
        return out;
    default:
        out.nextState = OverlayState::Suspended;
        out.reason = L"Suspended: Foreground unavailable or locked";
        return out;
    }

    if (in.heartbeatStalled) {
        out.nextState = OverlayState::Suspended;
        out.reason = L"Suspended: Render heartbeat stalled";
        return out;
    }
    if (in.primingTimedOut) {
        out.nextState = OverlayState::Suspended;
        out.reason = L"Suspended: Capture priming timed out";
        return out;
    }
    // [P1-B / N-1] Keep overlay hidden while geom.valid stays true so RenderLoop executes
    // its 200/500/1000 ms device-loss backoff and rebuild on the same HWND!
    if (in.recovering) {
        out.nextState = OverlayState::Recovering;
        out.shouldShow = false;
        out.shouldCapture = true;
        out.reason = L"Recovering from device loss";
        return out;
    }

    out.shouldCapture = true;
    // [P0-2] Preserve PrimingAlpha0 while DXGI un-occlusion handshake is in flight.
    if (in.alpha0Priming && !in.renderReady) {
        out.nextState = OverlayState::PrimingAlpha0;
        out.shouldShow = false;
        out.reason = L"Priming (alpha 0)";
        return out;
    }
    if (!in.renderReady) {
        out.nextState = OverlayState::Priming;
        out.reason = L"Priming capture and GPU pipeline";
        return out;
    }
    out.nextState = OverlayState::Visible;
    out.shouldShow = true;
    out.reason = L"Active";
    return out;
}

void OverlayHost::ResetCaptureGeneration(bool clearReady, bool clearAlpha0) {
    // Revoke first: nothing stays on screen while its generation is being replaced.
    if (clearReady || (clearAlpha0 && alpha0Active_)) HideOverlayImmediate();
    if (clearReady) renderReadyForGen_ = false;
    const uint64_t nextGen = AdvanceGeneration();
    hasLastPushedGeom_ = false;
    if (telemetryWorker_ && target_.valid && !targetDeviceName_.empty()) {
        // [P1-A / N-2] Always pass targetDeviceName_ (never lastPushedGeom_.deviceName).
        telemetryWorker_->SetTarget(nextGen, target_.pid, targetDeviceName_,
                                    lastWhiteLevel_, lastOutputIsHdr_, attachedPeak_);
    }
}

void OverlayHost::ExecuteCommand(const HostCommand& cmd) {
    switch (cmd.type) {
    case HostCommandType::RefreshWindowList:
        RefreshWindowList();
        break;
    case HostCommandType::AttachTarget:
        AttachTarget(cmd.targetHwnd, cmd.allowSdrForSmoke);
        break;
    case HostCommandType::StartHdrTarget:
        StartHdrTarget(cmd.targetHwnd, cmd.allowSdrForSmoke, cmd.targetPid, cmd.targetTid);
        break;
    case HostCommandType::ResumeFromSdr:
        ResumeFromSdr(cmd.attachId);
        break;
    case HostCommandType::RetryCurrentTarget:
        RetryCurrentTarget(cmd.attachId);
        break;
    case HostCommandType::RetryHotkeys:
        RetryHotkeys();
        break;
    case HostCommandType::DetachTarget:
        DetachTarget(cmd.text.empty() ? L"Detached" : cmd.text);
        break;
    case HostCommandType::PanicHideAndDetach:
        PanicHideAndDetach();
        break;
    case HostCommandType::ToggleOverlay:
        ToggleOverlay(cmd.attachId);
        break;
    case HostCommandType::ToggleSplit:
        ToggleSplitPreview();
        break;
    case HostCommandType::SetSourceAcknowledgedSdr:
        SetSourceAcknowledgedSdr(cmd.flag);
        break;
    case HostCommandType::SetExplicitNativeBypass:
        SetExplicitNativeBypass(cmd.flag);
        break;
    case HostCommandType::StartForegroundCountdown:
        StartForegroundCountdown();
        break;
    case HostCommandType::CancelForegroundCountdown:
        CancelForegroundCountdown(cmd.countdownSeq);
        break;
    case HostCommandType::ApplySettings:
        ApplySettings(cmd.settings);
        break;
    case HostCommandType::LoadPreset: {
        std::wstring err;
        LoadPreset(cmd.text, err, true, cmd.presetOpToken);
        break;
    }
    case HostCommandType::SavePreset: {
        std::wstring err;
        SavePreset(cmd.text, err, cmd.flag, cmd.onlyIfActive, cmd.presetOpToken);
        break;
    }
    case HostCommandType::RestoreDefaults:
        RestoreDefaults();
        break;
    case HostCommandType::VerifyTransport:
        RequestVerifyTransport();
        break;
    case HostCommandType::EditSetting:
        // A queued Invert click belongs to the file it was made for, and does nothing while a HUD is being learned.
        if (cmd.field == SettingField::InvertMask &&
            (LearnHudBusy(learn_.state) || cmd.expectedMaskLeaf.empty() || !(cmd.expectedMaskLeaf == CurrentSettings().uiMaskFile))) break;
        EditSetting(cmd.field, cmd.op, cmd.value);
        break;
    case HostCommandType::CaptureScreenshot:
        if (cmd.attachId != 0) CaptureScreenshotForAttach(cmd.attachId);
        else CaptureScreenshot(0);
        break;
    case HostCommandType::ResetSessionMax:
        ResetSessionMax();
        break;
    case HostCommandType::ApplyDisplayStarter: {
        uint32_t raw = static_cast<uint32_t>(std::max(0.0f, cmd.value));
        if (raw <= 2u) ApplyStarter(static_cast<DisplayStarter>(raw));
        break;
    }
    case HostCommandType::UndoLastChange:
        UndoLastChange();
        break;
    case HostCommandType::MatchEdgeWhite:
        MatchEdgeWhite();
        break;
    case HostCommandType::MatchDisplayPeak:
        MatchDisplayPeak(cmd.attachId, cmd.targetHwnd, cmd.targetPid, cmd.targetTid);
        break;
    case HostCommandType::DragDisplayPeak:
        DragDisplayPeak(cmd.gestureId, cmd.value, cmd.flag);
        break;
    case HostCommandType::CycleMask:
        CycleMask(cmd.maskStep, cmd.maskCatalogSerial);
        break;
    case HostCommandType::RefreshMasks:
        RefreshMasks();
        break;
    case HostCommandType::ToggleMaskOverlay:
        ToggleMaskOverlay(cmd.expectedMaskLeaf, cmd.expectedMaskContentId, cmd.flag);
        break;
    case HostCommandType::StartLearnHud:
        if (cmd.learnSession != learn_.session) break; // another recording came and went since the click
        StartLearnHud(cmd.flag, &cmd);
        break;
    case HostCommandType::CancelLearnHud:
        CancelLearnHud(cmd.learnSession);
        break;
    case HostCommandType::ToggleLearnRegion:
        ToggleLearnRegion(cmd.learnSession, cmd.learnRegion);
        break;
    case HostCommandType::SaveLearnHud:
        SaveLearnHud(cmd.learnSession, cmd.learnIncluded);
        break;
    case HostCommandType::RetryLearnHud:
        RetryLearnHud(cmd.learnSession);
        break;
    }
}

void OverlayHost::DrainCommands() {
    AssertOwnerThread();
    std::deque<HostCommand> batch;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        batch.swap(shared_->cmdQueue);
    }
    for (const auto& cmd : batch) {
        // Anything submitted before the latest Panic must never run.
        if (cmd.panicEpoch < shared_->panicEpoch.load(std::memory_order_acquire)) continue;
        ExecuteCommand(cmd);
    }
}

LRESULT CALLBACK OverlayHost::HostWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(l);
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(h, m, w, l);
    }
    OverlayHost* self = GetHostFromHwnd(h);
    if (!self) return DefWindowProcW(h, m, w, l);

    switch (m) {
    case kMsgHostCommand:
        self->DrainCommands();
        return 0;

    case WM_HOTKEY:
        if (w == kHotKeyIdPanic) {
            self->PanicHideAndDetach();
        } else if (w == kHotKeyIdToggleOverlay) {
            self->ToggleOverlay();
        } else if (w == kHotKeyIdToggleSplit) {
            self->ToggleSplitPreview();
        } else if (w == kHotKeyIdScreenshot) {
            self->CaptureScreenshot();
        } else if (w == kHotKeyIdAnalysis) {
            self->ToggleAnalysis();
        }
        return 0;

    case kMsgHostRenderAck: {
        // Full 64-bit generation match (no truncation).
        uint64_t activeGen = self->shared_->activeGeneration.load(std::memory_order_acquire);
        if (static_cast<uint64_t>(w) != activeGen) return 0;

        if (l == 1) {
            if (self->nativeLatch_ || self->faulted_) return 0; // never re-arm a latched attachment
            self->safetyReadUnresolved_ = false;
            self->OnValidatedFrame(activeGen);
            self->primingTimedOut_ = false;
            self->heartbeatStalled_ = false;
        } else if (l == 2) {
            self->HideOverlayImmediate();
            self->renderReadyForGen_ = false;
            self->recovering_ = false;
            self->faulted_ = true;
            self->state_ = OverlayState::Fault;
            self->stateReason_ = L"Could not start graphics. Click Retry or Stop.";
        } else if (l == 3) {
            self->HideOverlayImmediate();
            self->DetachTarget(L"WGC capture refused or unavailable");
        } else if (l == 4) {
            // [P0-3] Priming/liveness timeout: stay Suspended until clear cooldown completes.
            self->HideOverlayImmediate();
            self->renderReadyForGen_ = false;
            self->primingTimedOut_ = true;
            self->stallRecoverAfterMs_ = QpcNowMs() + 500.0;
            self->ResetCaptureGeneration(true, true);
            self->state_ = OverlayState::Suspended;
            self->stateReason_ = L"No valid capture frame (priming timeout)";
        } else if (l == 5) {
            self->HideOverlayImmediate();
            self->renderReadyForGen_ = false;
            self->nativeLatch_ = true;
            self->attachErrorBanner_.clear();
            self->attachErrorUntilMs_ = 0.0;
            self->state_ = OverlayState::Blocked;
            self->stateReason_ = L"Input looks like HDR or invalid pixels. Check in-game HDR and Auto HDR, then click Retry.";
        } else if (l == 6) {
            // Resize started: hide old-size frame until new-size frame presents.
            self->HideOverlayImmediate();
            self->renderReadyForGen_ = false;
            self->state_ = OverlayState::Priming;
            self->stateReason_ = L"Resizing capture and output";
        } else if (l == 8) {
            // Present failed: hide until a retried frame presents.
            self->HideOverlayImmediate();
            self->renderReadyForGen_ = false;
            self->state_ = OverlayState::Priming;
            self->stateReason_ = L"Present failed; retrying";
        } else if (l == 9) {
            // The safety result could not be read: never show on an unknown result.
            self->HideOverlayImmediate();
            self->renderReadyForGen_ = false;
            self->safetyReadUnresolved_ = true;
            if (self->telemetryDropped_) {
                self->attachErrorBanner_.clear();
                self->attachErrorUntilMs_ = 0.0;
            }
            self->state_ = OverlayState::Priming;
            self->stateReason_ = L"Safety check unreadable; waiting for valid frame";
        } else if (l == 7) {
            // [P1-5] Device lost: hide immediately and enter Recovering BEFORE teardown.
            self->HideOverlayImmediate();
            self->renderReadyForGen_ = false;
            self->recovering_ = true;
            self->state_ = OverlayState::Recovering;
            self->stateReason_ = L"Restarting graphics";
        }
        self->PushUiSnapshot();
        return 0;
    }

    case kMsgHostPrimeAlpha: {
        // [P0-2] Complete Priming -> PrimingAlpha0 -> Visible handshake strictly on Main thread.
        uint64_t activeGen = self->shared_->activeGeneration.load(std::memory_order_acquire);
        if (static_cast<uint64_t>(w) != activeGen || !self->overlayHwnd_) return 0;

        if (l == 0) {
            GeometryEval ev{};
            if (!self->RevalidateShowPermit(ev)) return 0;
            if (!SetLayeredWindowAttributes(self->overlayHwnd_, 0, 0, LWA_ALPHA)) {
                // Never show a window whose opacity could not be cleared first.
                self->shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
                self->SuspendAfterShowFailure(L"Alpha-0 priming unavailable");
            } else {
                self->alpha0Active_ = true;
                self->state_ = OverlayState::PrimingAlpha0;
                self->stateReason_ = L"Priming (alpha 0)";
                // Actually show adjacent at alpha 0 so DXGI un-occludes! Keep hostVisible_ false.
                if (!self->ShowOverlayAdjacent(ev.clientScreenRect)) {
                    self->shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
                    self->SuspendAfterShowFailure(L"Alpha-0 placement failed");
                }
                self->shared_->hostVisible.store(false, std::memory_order_release);
            }
        } else if (l == 1) {
            // The restore goes through the same final gate as Tick().
            self->OnValidatedFrame(activeGen);
            const ShowSnapshot now = self->SampleShowSnapshot();
            const bool placed = self->alpha0Active_ || IsWindowVisible(self->overlayHwnd_) != FALSE;
            if (!self->CanShowOverlayNow(now, placed)) {
                self->SuspendAfterShowFailure(L"Show conditions changed during priming");
            } else if (self->alpha0Active_) {
                if (!SetLayeredWindowAttributes(self->overlayHwnd_, 0, 255, LWA_ALPHA)) {
                    self->shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
                    self->SuspendAfterShowFailure(L"Failed restoring overlay opacity");
                } else {
                    self->alpha0Active_ = false;
                    self->state_ = OverlayState::Visible;
                    self->stateReason_ = L"Active";
                    self->shared_->hostVisible.store(true, std::memory_order_release);
                }
            }
        } else if (l == 2) {
            self->HideOverlayImmediate();
            self->renderReadyForGen_ = false;
            self->primingTimedOut_ = true;
            self->stallRecoverAfterMs_ = QpcNowMs() + 500.0;
            self->ResetCaptureGeneration(true, true);
            self->state_ = OverlayState::Suspended;
            self->stateReason_ = L"Alpha-0 prime timed out";
        }
        self->PushUiSnapshot();
        return 0;
    }

    case kMsgHostTelemetry: {
        self->ConsumePendingPositive(); // latched even if its generation has since moved on
        uint64_t activeGen = self->shared_->activeGeneration.load(std::memory_order_acquire);
        if (static_cast<uint64_t>(w) != activeGen) return 0;
        ConflictSnapshot cf{};
        {
            std::lock_guard<std::mutex> lock(self->shared_->mutex);
            cf = self->shared_->conflict;
        }
        self->ApplyConflictSample(cf);
        self->PushUiSnapshot();
        return 0;
    }

    case kMsgHostPeakChanged:
    case kMsgHostWhiteChanged:
    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:
    case WM_DPICHANGED: {
        // A change reported for an earlier generation is stale.
        if ((m == kMsgHostWhiteChanged || m == kMsgHostPeakChanged) &&
            static_cast<uint64_t>(w) != self->shared_->activeGeneration.load(std::memory_order_acquire)) {
            return 0;
        }
        self->RefreshCatalog();
        self->RefreshListedOutputs();
        if (self->target_.valid && m != kMsgHostPeakChanged) {
            GeometryEval ev{};
            if (WindowTracker::EvaluateGeometry(self->catalog_, self->target_.hwnd, 0, 0, self->allowSdrForSmoke_, ev)) {
                if (ev.output.sdrWhiteLevel != self->lastWhiteLevel_ ||
                    ev.output.isHdr != self->lastOutputIsHdr_) {
                    self->HideOverlayImmediate();
                    self->lastWhiteLevel_ = ev.output.sdrWhiteLevel;
                    self->lastOutputIsHdr_ = ev.output.isHdr;
                    self->AdoptReportedPeak(ev.output);
                    self->ResetCaptureGeneration(true, true);
                    if (self->state_ == OverlayState::Visible) {
                        if (self->CanPublishActiveCapture()) {
                            self->state_ = OverlayState::Priming;
                            self->stateReason_ = L"Starting HDR";
                        } else {
                            self->state_ = OverlayState::Suspended;
                            self->stateReason_ = L"Display settings changed";
                        }
                    }
                    self->SyncGeometryCommand(self->CanPublishActiveCapture(), ev);
                }
            } else {
                self->HideOverlayImmediate();
                self->ResetCaptureGeneration(true, true);
                if (self->state_ == OverlayState::Visible) {
                    self->state_ = OverlayState::Suspended;
                    self->stateReason_ = L"Display settings changed";
                }
                GeometryEval empty{};
                self->SyncGeometryCommand(false, empty);
            }
        }
        if (self->target_.valid) self->RefreshAttachedPeak(); // also while paused or blocked
        self->PushUiSnapshot();
        return 0;
    }

    case kMsgHostDetachTarget:
        if (self->target_.valid &&
            static_cast<uint64_t>(w) == self->shared_->activeGeneration.load(std::memory_order_acquire)) {
            self->DetachTarget(L"Target capture item closed");
        }
        return 0;

    case kMsgHostPanic:
        self->PanicHideAndDetach();
        return 0;

    case kMsgHostVerifyTrans:
        self->PushUiSnapshot();
        return 0;

    default:
        return DefWindowProcW(h, m, w, l);
    }
}

LRESULT CALLBACK OverlayHost::OverlayWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(h, m, w, l);
    }
}

bool OverlayHost::EnsureOverlayWindowCreated() {
    if (overlayHwnd_ && IsWindow(overlayHwnd_)) return true;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = &OverlayHost::OverlayWndProc;
    wc.lpszClassName = kOverlayClass;
    wc.hbrBackground = nullptr;
    wc.hCursor = nullptr;
    RegisterClassExW(&wc);

    const DWORD ex = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT;
    overlayHwnd_ = CreateWindowExW(ex, kOverlayClass, L"", WS_POPUP,
                                   0, 0, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!overlayHwnd_) return false;

    if (!SetLayeredWindowAttributes(overlayHwnd_, 0, 255, LWA_ALPHA)) {
        DestroyWindow(overlayHwnd_);
        overlayHwnd_ = nullptr;
        return false;
    }
    if (!VerifyOverlayAffinity()) {
        DestroyWindow(overlayHwnd_);
        overlayHwnd_ = nullptr;
        return false;
    }
    shared_->overlayHwnd.store(overlayHwnd_, std::memory_order_release);
    return true;
}

bool OverlayHost::VerifyOverlayAffinity() {
    if (!overlayHwnd_) return false;
    if (!SetWindowDisplayAffinity(overlayHwnd_, WDA_NONE)) return false;
    DWORD aff = 99;
    if (!GetWindowDisplayAffinity(overlayHwnd_, &aff) || aff != WDA_NONE) return false;
    affinityVerified_ = true;
    return true;
}

bool OverlayHost::RegisterConfiguredHotkeys(bool& outAllOk, bool& outPanicOk) {
    AssertOwnerThread();
    UnregisterConfiguredHotkeys();
    outAllOk = false;
    outPanicOk = false;
    if (!hostHwnd_) return false;

    bool okToggle = RegisterHotKey(hostHwnd_, kHotKeyIdToggleOverlay, hotkeys_.modsToggle, hotkeys_.vkToggle) != FALSE;
    bool okSplit  = RegisterHotKey(hostHwnd_, kHotKeyIdToggleSplit, hotkeys_.modsSplit, hotkeys_.vkSplit) != FALSE;
    bool okPanic  = RegisterHotKey(hostHwnd_, kHotKeyIdPanic, hotkeys_.modsPanic, hotkeys_.vkPanic) != FALSE;
    bool okShot   = RegisterHotKey(hostHwnd_, kHotKeyIdScreenshot, hotkeys_.modsShot, hotkeys_.vkShot) != FALSE;
    bool okAnalysis = RegisterHotKey(hostHwnd_, kHotKeyIdAnalysis, hotkeys_.modsAnalysis, hotkeys_.vkAnalysis) != FALSE;

    hotkeysRegistered_ = true;
    allHotkeysOk_ = okToggle && okSplit && okPanic && okShot && okAnalysis;
    panicHotkeyOk_ = okPanic;
    outAllOk = allHotkeysOk_;
    outPanicOk = panicHotkeyOk_;
    return okPanic;
}

void OverlayHost::UnregisterConfiguredHotkeys() {
    if (hostHwnd_ && hotkeysRegistered_) {
        UnregisterHotKey(hostHwnd_, kHotKeyIdToggleOverlay);
        UnregisterHotKey(hostHwnd_, kHotKeyIdToggleSplit);
        UnregisterHotKey(hostHwnd_, kHotKeyIdPanic);
        UnregisterHotKey(hostHwnd_, kHotKeyIdScreenshot);
        UnregisterHotKey(hostHwnd_, kHotKeyIdAnalysis);
    }
    hotkeysRegistered_ = false;
    allHotkeysOk_ = false;
    panicHotkeyOk_ = false;
}

bool OverlayHost::Init(bool registerHotkeys) {
    ownerThreadId_ = GetCurrentThreadId();
    shared_->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    shared_->renderCmdEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    shared_->panicEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    shared_->telemetryWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!shared_->stopEvent || !shared_->renderCmdEvent || !shared_->panicEvent || !shared_->telemetryWakeEvent) {
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    WNDCLASSEXW hc{};
    hc.cbSize = sizeof(hc);
    hc.hInstance = GetModuleHandleW(nullptr);
    hc.lpfnWndProc = &OverlayHost::HostWndProc;
    hc.lpszClassName = kHostClass;
    RegisterClassExW(&hc);

    // [P1-3] Hidden top-level WS_OVERLAPPED window (NOT HWND_MESSAGE) so it receives
    // broadcast WM_DISPLAYCHANGE / WM_SETTINGCHANGE messages.
    hostHwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kHostClass, L"",
                                WS_OVERLAPPED, -32000, -32000, 0, 0,
                                nullptr, nullptr, GetModuleHandleW(nullptr), this);
    if (!hostHwnd_) {
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    shared_->hostHwnd.store(hostHwnd_, std::memory_order_release);

    if (!EnsureOverlayWindowCreated()) {
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    RefreshCatalog();
    RefreshPresets();

    if (registerHotkeys) {
        bool allOk = false, panicOk = false;
        RegisterConfiguredHotkeys(allOk, panicOk);
    } else {
        panicHotkeyOk_ = true;
        allHotkeysOk_ = true;
    }

    showRevoked_ = false;
    screenshotWorker_ = std::make_unique<ScreenshotWorker>(shared_);
    if (!screenshotWorker_->Start()) {
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
        stateReason_ = L"Screenshot worker failed to start";
        return false;
    }

    renderLoop_ = std::make_unique<RenderLoop>(shared_, screenshotWorker_.get(), &learnWorker_);
    if (!renderLoop_->Start()) {
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    telemetryWorker_ = std::make_unique<TelemetryWorker>(shared_);
    if (!telemetryWorker_->Start()) {
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
        stateReason_ = L"Driver telemetry worker failed to start";
        return false;
    }

    // Optional: HDR works without it, and Refresh tries again.
    bool maskIo = false;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        maskIo = shared_->enableMaskIo;
    }
    if (maskIo) RequestMask(MaskLeaf{}, true);

    PushUiSnapshot();
    return true;
}

void OverlayHost::Shutdown() noexcept {
    shared_->stopFlag.store(true, std::memory_order_release);
    if (shared_->stopEvent) SetEvent(shared_->stopEvent);

    showRevoked_ = true;
    HideOverlayImmediate();
    UnregisterConfiguredHotkeys();
    ++maskRequestSerial_; // nothing still in flight can be adopted
    if (maskWorker_) maskWorker_->SignalStop();
    learnWorker_.SignalStop();

    if (renderLoop_) {
        renderLoop_->SignalStop();
        // [P1-3] Pumped infinite join guarantees worker exits before object destruction.
        JoinWithMessagePump(renderLoop_->ThreadHandle(), INFINITE);
        renderLoop_.reset();
    }
    if (screenshotWorker_) {
        // After the render loop: captured frames already queued are still written.
        screenshotWorker_->SignalStop();
        JoinWithMessagePump(screenshotWorker_->ThreadHandle(), INFINITE);
        screenshotWorker_.reset();
    }
    if (telemetryWorker_) {
        telemetryWorker_->SignalStop();
        JoinWithMessagePump(telemetryWorker_->ThreadHandle(), INFINITE);
        telemetryWorker_.reset();
    }
    if (maskWorker_) {
        JoinWithMessagePump(maskWorker_->ThreadHandle(), INFINITE);
        maskWorker_.reset();
    }
    JoinWithMessagePump(learnWorker_.ThreadHandle(), INFINITE);

    if (overlayHwnd_ && IsWindow(overlayHwnd_)) {
        DestroyWindow(overlayHwnd_);
        overlayHwnd_ = nullptr;
    }
    shared_->overlayHwnd.store(nullptr, std::memory_order_release);

    if (hostHwnd_ && IsWindow(hostHwnd_)) {
        DestroyWindow(hostHwnd_);
        hostHwnd_ = nullptr;
    }
    shared_->hostHwnd.store(nullptr, std::memory_order_release);

    SafeCloseHandle(shared_->stopEvent);
    SafeCloseHandle(shared_->renderCmdEvent);
    SafeCloseHandle(shared_->panicEvent);
    SafeCloseHandle(shared_->telemetryWakeEvent);
}

void OverlayHost::HideOverlayImmediate() {
    AssertOwnerThread();
    shared_->testHideCalls.fetch_add(1, std::memory_order_relaxed);
    shared_->hostVisible.store(false, std::memory_order_release);
    if (overlayHwnd_ && IsWindow(overlayHwnd_)) {
        if (IsWindowVisible(overlayHwnd_) &&
            !SetWindowPos(overlayHwnd_, nullptr, 0, 0, 0, 0,
                          SWP_HIDEWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER)) {
            shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
            ShowWindow(overlayHwnd_, SW_HIDE);
        }
        // Opacity returns to 255 only once the window is confirmed hidden.
        if (alpha0Active_ && !IsWindowVisible(overlayHwnd_)) {
            if (SetLayeredWindowAttributes(overlayHwnd_, 0, 255, LWA_ALPHA)) {
                alpha0Active_ = false;
            } else {
                shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    lastShownTarget_ = nullptr;
    lastShownRect_ = {};
}

bool OverlayHost::ShowOverlayAdjacent(const RECT& clientScreenRect) {
    AssertOwnerThread();
    placementInjected_ = false;
    if (!overlayHwnd_ || !IsWindow(overlayHwnd_)) return false;
    if (showRevoked_ || shared_->stopFlag.load(std::memory_order_acquire)) return false;
    const int w = clientScreenRect.right - clientScreenRect.left;
    const int h = clientScreenRect.bottom - clientScreenRect.top;
    if (w <= 0 || h <= 0) return false;

    if (shared_->testFailOverlayPlacementOnce.exchange(false, std::memory_order_acq_rel)) {
        placementInjected_ = true;
        HideOverlayImmediate();
        return false;
    }

    // [P1-4] Skip redundant 125 Hz SetWindowDisplayAffinity/SetWindowPos when already visible, adjacent & rect-matched.
    bool alreadyAdj = false;
    HWND insertAfter = target_.valid
        ? WindowTracker::FindNormalInsertAfter(target_.hwnd, overlayHwnd_, alreadyAdj)
        : HWND_TOP;
    bool alreadyShown = IsWindowVisible(overlayHwnd_) != FALSE;
    if (affinityVerified_ && alreadyShown && alreadyAdj &&
        target_.hwnd == lastShownTarget_ && SameRect(clientScreenRect, lastShownRect_)) {
        if (!alpha0Active_) shared_->hostVisible.store(true, std::memory_order_release);
        return true;
    }

    if (!affinityVerified_ && !VerifyOverlayAffinity()) {
        HideOverlayImmediate();
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->telemetry.lastError = L"Overlay display affinity verification failed";
        return false;
    }

    auto recordPlacementError = [&](const wchar_t* msg, DWORD gle) {
        std::wstring text = msg;
        if (gle != 0) {
            text += L" (err=" + std::to_wstring(gle) + L")";
        }
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->telemetry.lastError = std::move(text);
    };

    UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW;
    if (alreadyAdj) flags |= SWP_NOZORDER;

    SetLastError(0);
    bool swpOk = SetWindowPos(overlayHwnd_, alreadyAdj ? nullptr : insertAfter,
                              clientScreenRect.left, clientScreenRect.top, w, h, flags) != FALSE;
    DWORD swpErr = swpOk ? 0 : GetLastError();
    bool isTopmost = (GetWindowLongPtrW(overlayHwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    bool placedOk = swpOk && !isTopmost && (!target_.valid || IsOverlayPlacedAboveTarget(target_.hwnd, overlayHwnd_));

    // If placement against an elevated/UIPI-protected insertAfter failed or promoted the overlay
    // into WS_EX_TOPMOST, try one non-topmost fallback (HWND_NOTOPMOST clears WS_EX_TOPMOST and
    // places at the top of the normal band; HWND_TOP preserves the normal band when not promoted).
    if (!placedOk && !alreadyAdj && insertAfter != HWND_TOP) {
        const HWND fbAfter = isTopmost ? HWND_NOTOPMOST : HWND_TOP;
        const UINT fbFlags = SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW;
        SetLastError(0);
        swpOk = SetWindowPos(overlayHwnd_, fbAfter,
                             clientScreenRect.left, clientScreenRect.top, w, h, fbFlags) != FALSE;
        swpErr = swpOk ? 0 : GetLastError();
        isTopmost = (GetWindowLongPtrW(overlayHwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        placedOk = swpOk && !isTopmost && (!target_.valid || IsOverlayPlacedAboveTarget(target_.hwnd, overlayHwnd_));
    }

    auto hideDemoted = [&]() {
        if (GetWindowLongPtrW(overlayHwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST) {
            SetWindowPos(overlayHwnd_, HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_HIDEWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER);
        }
        HideOverlayImmediate();
    };

    if (!swpOk) {
        hideDemoted();
        recordPlacementError(L"ShowOverlayAdjacent SetWindowPos failed", swpErr);
        return false;
    }

    // Verify never promoted to topmost and verify post-call adjacency (2-retry cap)
    if (isTopmost) {
        hideDemoted();
        recordPlacementError(L"ShowOverlayAdjacent promoted overlay to WS_EX_TOPMOST", swpErr);
        return false;
    }
    if (target_.valid && !IsOverlayPlacedAboveTarget(target_.hwnd, overlayHwnd_)) {
        // Hide immediately on post-SetWindowPos adjacency mismatch before retrying
        HideOverlayImmediate();
        recordPlacementError(L"ShowOverlayAdjacent adjacency check failed", swpErr);
        if (++swpRetryCount_ >= 2) {
            swpRetryCount_ = 0;
            return false;
        }
        return false;
    }

    swpRetryCount_ = 0;
    lastShownTarget_ = target_.hwnd;
    lastShownRect_ = clientScreenRect;
    if (!alpha0Active_) {
        shared_->hostVisible.store(true, std::memory_order_release);
    }
    return true;
}

bool OverlayHost::CanPublishActiveCapture() const {
    return target_.valid &&
           sourceAckSdr_ &&
           !explicitNative_ &&
           !nativeLatch_ &&
           !conflictLatched_ &&
           !faulted_ &&
           overlayEnabled_ &&
           !shared_->panicFlag.load(std::memory_order_acquire);
}

void OverlayHost::SyncGeometryCommand(bool valid, const GeometryEval& eval) {
    AssertOwnerThread();
    GeometryCommand cmd{};
    cmd.generation = shared_->activeGeneration.load(std::memory_order_acquire);
    cmd.attachId = attachId_;
    cmd.valid = valid && CanPublishActiveCapture();
    if (cmd.valid) {
        cmd.targetHwnd = target_.hwnd;
        cmd.overlayHwnd = overlayHwnd_;
        cmd.monitor = eval.output.monitor;
        cmd.adapterLuid = eval.output.adapterLuid;
        cmd.deviceName = eval.output.deviceName;
        cmd.clientScreenRect = eval.clientScreenRect;
        cmd.cropX = eval.cropX;
        cmd.cropY = eval.cropY;
        cmd.width = eval.width;
        cmd.height = eval.height;
        cmd.sdrWhiteLevel = eval.output.sdrWhiteLevel;
        AdoptReportedPeak(eval.output);
        cmd.effectivePeakCap = currentEffectivePeakCap_;
        cmd.allowSdrOutput = allowSdrForSmoke_;
        cmd.isHdrOutput = eval.output.isHdr;
        cmd.sourceMode = explicitNative_ ? SourceMode::Native : (sourceAckSdr_ ? SourceMode::Sdr8 : SourceMode::Unknown);
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            cmd.activeConflictBlock = conflictLatched_ ||
                                      (ConflictMatches(shared_->conflict) &&
                                       shared_->conflict.activeMatchedConflict);
        }
        cmd.overlayEnabled = overlayEnabled_ && !shared_->panicFlag.load(std::memory_order_acquire);
    }
    PushGeometryCommand(std::move(cmd));
}

void OverlayHost::PushGeometryCommand(GeometryCommand cmd) {
    // [P1-4] Only update mailbox and wake RenderLoop when GeometryCommand actually changed!
    if (hasLastPushedGeom_ && cmd == lastPushedGeom_) {
        return;
    }
    hasLastPushedGeom_ = true;
    lastPushedGeom_ = cmd;

    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->latestGeom = std::move(cmd);
    }
    if (shared_->renderCmdEvent) SetEvent(shared_->renderCmdEvent);
}

bool OverlayHost::RefreshCatalog() {
    return catalog_.Refresh(shared_->testReportedPeakNits.load(std::memory_order_acquire));
}

void OverlayHost::AdoptReportedPeak(const OutputInfo& output) {
    const DisplayPeakReport report = ResolveDisplayPeak(output.hasMaxLuminance, output.rawMaxLuminance);
    // Another display starts afresh; its report is never jitter of the previous one's.
    if (output.deviceName != attachedPeakDevice_ || ReportedPeakDiffers(report, attachedPeak_)) {
        attachedPeakDevice_ = output.deviceName;
        attachedPeak_ = report;
    }
    const bool pinned = allowSdrForSmoke_ && shared_->testReportedPeakNits.load(std::memory_order_acquire) == 0.0f;
    currentEffectivePeakCap_ = pinned ? 1207.0f : attachedPeak_.capNits;
    if (telemetryWorker_) {
        telemetryWorker_->AckAdoptedPeak(output.deviceName, shared_->activeGeneration.load(std::memory_order_acquire),
                                         attachedPeak_);
    }
}

void OverlayHost::RefreshAttachedPeak() {
    AssertOwnerThread();
    OutputInfo oi{};
    if (!target_.valid || !catalog_.FindByDeviceName(targetDeviceName_.c_str(), oi)) return;
    AdoptReportedPeak(oi);
    // Republish exactly what the renderer already works to, with only the limit changed.
    if (hasLastPushedGeom_ && lastPushedGeom_.valid && CanPublishActiveCapture() &&
        lastPushedGeom_.deviceName == oi.deviceName &&
        lastPushedGeom_.generation == shared_->activeGeneration.load(std::memory_order_acquire) &&
        lastPushedGeom_.effectivePeakCap != currentEffectivePeakCap_) {
        GeometryCommand cmd = lastPushedGeom_;
        cmd.effectivePeakCap = currentEffectivePeakCap_;
        PushGeometryCommand(std::move(cmd));
    }
}

void OverlayHost::RefreshListedOutputs() {
    AssertOwnerThread();
    std::vector<WindowListEntry> list;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        list = shared_->windowList; // only this thread ever writes it
    }
    if (list.empty()) return;
    WindowTracker::RefreshWindowOutputs(catalog_, list);
    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->windowList = std::move(list);
}

bool OverlayHost::StartHdrTarget(HWND targetHwnd, bool allowSdrForSmoke,
                                 DWORD expectedPid, DWORD expectedTid) {
    AssertOwnerThread();
    // Manual Start HDR / Switch cancels any pending timed countdown.
    countdownActive_ = false;

    if (!panicHotkeyOk_ && !allowSdrForSmoke) {
        attachErrorBanner_ = L"Emergency Stop shortcut (Ctrl+Alt+Shift+Backspace) unavailable. Retry in Diagnostics.";
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
        if (!target_.valid) {
            state_ = OverlayState::Blocked;
            stateReason_ = attachErrorBanner_;
        }
        PushUiSnapshot();
        return false;
    }

    TargetIdentity id{};
    if (!WindowTracker::CaptureIdentity(targetHwnd, id)) {
        attachErrorBanner_ = L"Selected window is no longer available.";
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
        if (!target_.valid) {
            state_ = OverlayState::Blocked;
            stateReason_ = attachErrorBanner_;
        }
        PushUiSnapshot();
        return false;
    }

    if ((expectedPid != 0 && id.pid != expectedPid) ||
        (expectedTid != 0 && id.tid != expectedTid)) {
        attachErrorBanner_ = L"Selected window changed. Refresh and try again.";
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
        if (!target_.valid) {
            state_ = OverlayState::Blocked;
            stateReason_ = attachErrorBanner_;
        }
        PushUiSnapshot();
        return false;
    }

    RefreshCatalog();
    GeometryEval ev{};
    if (!WindowTracker::EvaluateGeometry(catalog_, targetHwnd, 0, 0, allowSdrForSmoke, ev)) {
        attachErrorBanner_ = L"Cannot start: " + FriendlyBannerReason(OverlayState::Blocked, ev.reason);
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
        if (!target_.valid) {
            state_ = OverlayState::Blocked;
            stateReason_ = ev.reason;
        }
        PushUiSnapshot();
        return false;
    }

    // Check latched conflict clear proof & commit transition atomically under lock.
    const bool matchesLatchedConflict = conflictLatched_ &&
                                        lastConflictPid_ == id.pid &&
                                        lastConflictDevice_ == ev.output.deviceName;
    bool blockedByPositive = false;
    bool blockedByUnverifiedClear = false;
    bool cancelledShots = false;
    const bool switchedTarget = target_.valid &&
                                (target_.hwnd != id.hwnd || target_.pid != id.pid || target_.tid != id.tid);
    uint64_t newGen = 0;

    {
        std::lock_guard<std::mutex> boundary(shared_->shotCommitMutex);
        std::lock_guard<std::mutex> lock(shared_->mutex);

        const bool pendingPosForTarget = shared_->hasPendingPositive &&
                                         shared_->pendingPositive.targetPid == id.pid &&
                                         shared_->pendingPositive.targetDevice == ev.output.deviceName;
        const bool curConflictPosForTarget = shared_->conflict.valid &&
                                             !shared_->conflict.isStale &&
                                             shared_->conflict.targetPid == id.pid &&
                                             shared_->conflict.targetDevice == ev.output.deviceName &&
                                             shared_->conflict.generation >= attachGeneration_ &&
                                             shared_->conflict.activeMatchedConflict;

        if (pendingPosForTarget || curConflictPosForTarget) {
            // Preserve pendingPositive — never lose a positive arriving during validation!
            blockedByPositive = true;
        } else if (matchesLatchedConflict &&
                   !HasFreshVerifiedConflictClearLocked(id.pid, ev.output.deviceName)) {
            blockedByUnverifiedClear = true;
        } else {
            target_ = id;
            targetDeviceName_ = ev.output.deviceName;
            attachErrorBanner_.clear();
            attachErrorUntilMs_ = 0.0;
            allowSdrForSmoke_ = allowSdrForSmoke;
            AdoptReportedPeak(ev.output);
            sourceAckSdr_ = true;
            if (!explicitNative_) overlayEnabled_ = true;
            nativeLatch_ = false;
            conflictLatched_ = false;
            lastConflictPid_ = 0;
            lastConflictDevice_.clear();
            recovering_ = false;
            heartbeatStalled_ = false;
            primingTimedOut_ = false;
            faulted_ = false;
            renderReadyForGen_ = false;
            telemetryWasKnown_ = false;
            telemetryDropped_ = false;
            safetyReadUnresolved_ = false;
            ++attachId_;
            shared_->activeAttachId.store(attachId_, std::memory_order_release);
            newGen = shared_->activeGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
            attachGeneration_ = newGen;
            shared_->hasPendingPositive = false;
            cancelledShots = !shared_->shotRequests.empty();
            shared_->shotRequests.clear();
            lastWhiteLevel_ = ev.output.sdrWhiteLevel;
            lastOutputIsHdr_ = ev.output.isHdr;
            hasLastPushedGeom_ = false;
            shared_->latestGeom = GeometryCommand{};
        }
    }

    if (blockedByPositive) {
        HideOverlayImmediate();
        if (target_.valid && target_.pid == id.pid && targetDeviceName_ == ev.output.deviceName) {
            conflictLatched_ = true;
            lastConflictPid_ = id.pid;
            lastConflictDevice_ = ev.output.deviceName;
            ResetCaptureGeneration(true, true);
            state_ = OverlayState::Blocked;
            stateReason_ = L"Driver HDR is active. Turn off RTX HDR for this window, then click Retry.";
        }
        GeometryEval empty{};
        SyncGeometryCommand(false, empty);
        attachErrorBanner_ = L"Driver HDR is active. Turn off RTX HDR for this window, then click Retry.";
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
        if (shared_->telemetryWakeEvent) SetEvent(shared_->telemetryWakeEvent);
        PushUiSnapshot();
        return false;
    }

    if (blockedByUnverifiedClear) {
        HideOverlayImmediate();
        GeometryEval empty{};
        SyncGeometryCommand(false, empty);
        if (shared_->telemetryWakeEvent) SetEvent(shared_->telemetryWakeEvent);
        attachErrorBanner_ = L"Waiting for a fresh clear driver HDR check. Turn off RTX HDR and click Retry.";
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
        PushUiSnapshot();
        return false;
    }

    HideOverlayImmediate();
    if (switchedTarget) { // both were lined up on another window
        ClearMaskOverlay();
        ReleaseHeldLearnDraft();
    }
    shared_->panicFlag.store(false, std::memory_order_release);
    shared_->verifyTransportRequest.store(false, std::memory_order_release);
    if (shared_->panicEvent) ResetEvent(shared_->panicEvent);
    if (cancelledShots) {
        SetShotStatus(*shared_, L"Screenshot cancelled: a new target was attached", 8000.0, true);
    }

    if (telemetryWorker_) {
        telemetryWorker_->SetTarget(newGen, target_.pid, targetDeviceName_,
                                    ev.output.sdrWhiteLevel, ev.output.isHdr,
                                    attachedPeak_);
    }

    if (explicitNative_) {
        state_ = OverlayState::Blocked;
        stateReason_ = L"HDR conversion is turned off in Advanced -> Diagnostics.";
    } else {
        state_ = OverlayState::Priming;
        stateReason_ = L"Starting HDR";
    }
    SyncGeometryCommand(CanPublishActiveCapture(), ev);
    PushUiSnapshot();
    return true;
}

void OverlayHost::ResumeFromSdr(uint64_t expectedAttachId) {
    AssertOwnerThread();
    if (!target_.valid) return;
    if (expectedAttachId == 0 || expectedAttachId != attachId_) return;
    ConsumePendingPositive();
    if (conflictLatched_) {
        attachErrorBanner_ = L"Driver HDR is active. Turn off RTX HDR for this window, then click Retry.";
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
        PushUiSnapshot();
        return;
    }
    if (nativeLatch_) {
        attachErrorBanner_ = L"Input looks like HDR or invalid pixels. Check in-game HDR and Auto HDR, then click Retry.";
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
        PushUiSnapshot();
        return;
    }
    if (safetyReadUnresolved_) {
        attachErrorBanner_ = L"Driver HDR check stopped and GPU check unreadable. Click Retry to restart safely.";
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
        PushUiSnapshot();
        return;
    }
    if (explicitNative_ || faulted_) {
        PushUiSnapshot();
        return;
    }
    telemetryDropped_ = false;
    attachErrorBanner_.clear();
    attachErrorUntilMs_ = 0.0;
    sourceAckSdr_ = true;
    ResetCaptureGeneration(true, true);
    GeometryEval ev{};
    bool ok = WindowTracker::EvaluateGeometry(catalog_, target_.hwnd, 0, 0, allowSdrForSmoke_, ev);
    SyncGeometryCommand(ok && CanPublishActiveCapture(), ev);
    PushUiSnapshot();
}

void OverlayHost::RetryCurrentTarget(uint64_t expectedAttachId) {
    AssertOwnerThread();
    countdownActive_ = false;
    if (!target_.valid) return;
    if (expectedAttachId == 0 || expectedAttachId != attachId_) return;
    ConsumePendingPositive();

    if (conflictLatched_) {
        // Require a fresh, per-PID attributable clear sample with targetClearedVerified == true.
        bool freshClear = false;
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            freshClear = HasFreshVerifiedConflictClearLocked(target_.pid, targetDeviceName_);
        }
        if (!freshClear) {
            if (shared_->telemetryWakeEvent) SetEvent(shared_->telemetryWakeEvent);
            attachErrorBanner_ = L"Waiting for a fresh clear driver HDR check. Turn off RTX HDR and click Retry.";
            attachErrorUntilMs_ = QpcNowMs() + 5000.0;
            PushUiSnapshot();
            return;
        }
    }

    // Also allow Retry to recover from telemetryDropped && safetyReadUnresolved via fresh attachment.
    StartHdrTarget(target_.hwnd, allowSdrForSmoke_, target_.pid, target_.tid);
}

void OverlayHost::RetryHotkeys() {
    AssertOwnerThread();
    bool allOk = false, panicOk = false;
    RegisterConfiguredHotkeys(allOk, panicOk);
    if (panicOk && allOk) {
        attachErrorBanner_.clear();
        attachErrorUntilMs_ = 0.0;
    } else if (!panicOk) {
        attachErrorBanner_ = L"Emergency Stop shortcut (Ctrl+Alt+Shift+Backspace) is still unavailable.";
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
    } else {
        attachErrorBanner_ = L"Some secondary shortcuts are still unavailable.";
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
    }
    PushUiSnapshot();
}

bool OverlayHost::AttachTarget(HWND targetHwnd, bool allowSdrForSmoke) {
    AssertOwnerThread();
    if (!panicHotkeyOk_ && !allowSdrForSmoke) {
        state_ = OverlayState::Blocked;
        stateReason_ = L"Emergency Stop shortcut (Ctrl+Alt+Shift+Backspace) unavailable";
        attachErrorBanner_ = stateReason_;
        attachErrorUntilMs_ = QpcNowMs() + 4000.0;
        PushUiSnapshot();
        return false;
    }

    TargetIdentity id{};
    if (!WindowTracker::CaptureIdentity(targetHwnd, id)) {
        state_ = OverlayState::Blocked;
        stateReason_ = L"Invalid target window identity";
        attachErrorBanner_ = stateReason_;
        attachErrorUntilMs_ = QpcNowMs() + 4000.0;
        PushUiSnapshot();
        return false;
    }

    RefreshCatalog();
    GeometryEval ev{};
    if (!WindowTracker::EvaluateGeometry(catalog_, targetHwnd, 0, 0, allowSdrForSmoke, ev)) {
        state_ = OverlayState::Blocked;
        stateReason_ = ev.reason;
        attachErrorBanner_ = L"Cannot start: " + FriendlyBannerReason(OverlayState::Blocked, ev.reason);
        attachErrorUntilMs_ = QpcNowMs() + 4000.0;
        PushUiSnapshot();
        return false;
    }

    // [P1-3] Reset SDR acknowledgement whenever target identity changes.
    const bool sameTarget = target_.valid &&
                            target_.hwnd == id.hwnd &&
                            target_.pid == id.pid &&
                            target_.tid == id.tid;
    if (!sameTarget && !allowSdrForSmoke) {
        sourceAckSdr_ = false;
    }
    if (target_.valid && !sameTarget) { // both were lined up on another window
        ClearMaskOverlay();
        ReleaseHeldLearnDraft();
    }

    // Hide first, then clear any stale alpha-0 state, so a re-attach never flashes opaque.
    HideOverlayImmediate();

    shared_->panicFlag.store(false, std::memory_order_release);
    shared_->verifyTransportRequest.store(false, std::memory_order_release);
    if (shared_->panicEvent) ResetEvent(shared_->panicEvent);

    target_ = id;
    targetDeviceName_ = ev.output.deviceName;
    attachErrorBanner_.clear();
    attachErrorUntilMs_ = 0.0;
    allowSdrForSmoke_ = allowSdrForSmoke;
    AdoptReportedPeak(ev.output);
    nativeLatch_ = false;
    conflictLatched_ = false;
    lastConflictPid_ = 0;
    lastConflictDevice_.clear();
    recovering_ = false;
    heartbeatStalled_ = false;
    primingTimedOut_ = false;
    faulted_ = false;
    renderReadyForGen_ = false;
    telemetryWasKnown_ = false;
    telemetryDropped_ = false;
    safetyReadUnresolved_ = false;
    ++attachId_; // the only thing that clears the render loop's safety latch
    CancelShotRequests(L"Screenshot cancelled: a new target was attached");
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->hasPendingPositive = false; // a latched positive belongs to one attachment
    }
    lastWhiteLevel_ = ev.output.sdrWhiteLevel;
    lastOutputIsHdr_ = ev.output.isHdr;
    hasLastPushedGeom_ = false;
    const uint64_t newGen = AdvanceGeneration(&attachId_);
    attachGeneration_ = newGen;

    if (telemetryWorker_) {
        telemetryWorker_->SetTarget(newGen, target_.pid, targetDeviceName_,
                                    ev.output.sdrWhiteLevel, ev.output.isHdr,
                                    attachedPeak_);
    }

    state_ = sourceAckSdr_ ? OverlayState::Priming : OverlayState::Blocked;
    stateReason_ = sourceAckSdr_ ? L"Starting HDR" : L"Acknowledge SDR-only source before arming";
    SyncGeometryCommand(CanPublishActiveCapture(), ev);
    PushUiSnapshot();
    return true;
}

void OverlayHost::DetachTarget(const std::wstring& reason) {
    AssertOwnerThread();
    CancelShotRequests(L"Screenshot cancelled: stopped");
    HideOverlayImmediate();
    ClearMaskOverlay(); // the file and its data are kept
    ReleaseHeldLearnDraft(); // after a save nothing is being learned any more, so AbortLearn would not do it
    if (learnAttachId_ != 0) AbortLearn(kLearnStopped);
    const uint64_t none = 0;
    AdvanceGeneration(&none);
    target_ = {};
    targetDeviceName_.clear();
    currentEffectivePeakCap_ = 0.0f;
    attachedPeak_ = {};
    attachedPeakDevice_.clear();
    attachErrorBanner_.clear();
    attachErrorUntilMs_ = 0.0;
    allowSdrForSmoke_ = false;
    sourceAckSdr_ = false;
    renderReadyForGen_ = false;
    nativeLatch_ = false;
    conflictLatched_ = false;
    lastConflictPid_ = 0;
    lastConflictDevice_.clear();
    recovering_ = false;
    heartbeatStalled_ = false;
    primingTimedOut_ = false;
    faulted_ = false;
    telemetryWasKnown_ = false;
    telemetryDropped_ = false;
    safetyReadUnresolved_ = false;
    countdownActive_ = false;
    hasLastPushedGeom_ = false;
    if (telemetryWorker_) telemetryWorker_->ClearTarget();
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->hasPendingPositive = false;
    }
    GeometryEval empty{};
    SyncGeometryCommand(false, empty);
    state_ = OverlayState::Detached;
    stateReason_ = reason;
    PushUiSnapshot();
}

void OverlayHost::PanicHideAndDetach() {
    AssertOwnerThread();
    {
        // Cancel everything submitted before this point, queued or already swapped out.
        std::lock_guard<std::mutex> boundary(shared_->shotCommitMutex); // no pixel copy straddles Stop/Panic
        std::lock_guard<std::mutex> lock(shared_->mutex);
        const uint64_t epoch = shared_->panicEpoch.fetch_add(1, std::memory_order_acq_rel) + 1;
        std::erase_if(shared_->cmdQueue, [epoch](const HostCommand& c) { return c.panicEpoch < epoch; });
    }
    AbortLearn(kLearnStopped); // also one that is still waiting for a window
    shared_->verifyTransportRequest.store(false, std::memory_order_release);
    shared_->panicFlag.store(true, std::memory_order_release);
    if (shared_->panicEvent) SetEvent(shared_->panicEvent);
    HideOverlayImmediate();
    DetachTarget(L"Stopped");
}

void OverlayHost::ToggleOverlay(uint64_t expectedAttachId) {
    AssertOwnerThread();
    if (expectedAttachId != 0 && expectedAttachId != attachId_) return;
    overlayEnabled_ = !overlayEnabled_;
    if (!overlayEnabled_) {
        HideOverlayImmediate();
        ResetCaptureGeneration(true, true);
        if (target_.valid && state_ != OverlayState::Blocked && state_ != OverlayState::Fault) {
            state_ = OverlayState::ArmedHidden;
            stateReason_ = L"Paused — window still selected";
        }
    } else {
        ResetCaptureGeneration(true, true);
        if (target_.valid && state_ == OverlayState::ArmedHidden && CanPublishActiveCapture()) {
            state_ = OverlayState::Priming;
            stateReason_ = L"Starting HDR";
        }
    }
    if (target_.valid) {
        GeometryEval ev{};
        bool ok = WindowTracker::EvaluateGeometry(catalog_, target_.hwnd, 0, 0, allowSdrForSmoke_, ev);
        SyncGeometryCommand(ok && CanPublishActiveCapture(), ev);
    }
    PushUiSnapshot();
}

void OverlayHost::ToggleSplitPreview() {
    AssertOwnerThread();
    Settings s{};
    bool maskOverlay = false;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        s = shared_->settings;
        maskOverlay = shared_->maskFrame.overlay;
    }
    if (maskOverlay && s.preview == DebugMode::Split) {
        ClearMaskOverlay(); // Split was selected underneath: show it, and keep where it returns to
        PushUiSnapshot();
        return;
    }
    if (s.preview == DebugMode::Split) {
        s.preview = prevPreviewBeforeSplit_;
    } else {
        prevPreviewBeforeSplit_ = s.preview;
        s.preview = DebugMode::Split;
    }
    ApplySettings(s, false, kMaskClearOverlay);
}

void OverlayHost::SetSourceAcknowledgedSdr(bool ack) {
    AssertOwnerThread();
    sourceAckSdr_ = ack;
    if (ack) telemetryDropped_ = false;
    if (!ack) {
        HideOverlayImmediate();
        ResetCaptureGeneration(true, true);
        if (target_.valid && state_ != OverlayState::Fault) {
            state_ = OverlayState::Blocked;
            stateReason_ = L"Acknowledge SDR-only source before arming";
        }
    } else {
        ResetCaptureGeneration(true, true);
    }
    if (target_.valid) {
        GeometryEval ev{};
        bool ok = WindowTracker::EvaluateGeometry(catalog_, target_.hwnd, 0, 0, allowSdrForSmoke_, ev);
        SyncGeometryCommand(ok && CanPublishActiveCapture(), ev);
    }
    PushUiSnapshot();
}

void OverlayHost::SetExplicitNativeBypass(bool native) {
    AssertOwnerThread();
    explicitNative_ = native;
    if (native) {
        HideOverlayImmediate();
        ResetCaptureGeneration(true, true);
        if (target_.valid && state_ != OverlayState::Fault) {
            state_ = OverlayState::Blocked;
            stateReason_ = L"HDR conversion is turned off in Advanced -> Diagnostics.";
        }
    }
    if (target_.valid) {
        GeometryEval ev{};
        bool ok = WindowTracker::EvaluateGeometry(catalog_, target_.hwnd, 0, 0, allowSdrForSmoke_, ev);
        SyncGeometryCommand(ok && CanPublishActiveCapture(), ev);
    }
    PushUiSnapshot();
}

void OverlayHost::StartForegroundCountdown() {
    AssertOwnerThread();
    if (countdownActive_) return; // atomic duplicate-start suppression
    countdownActive_ = true;
    ++countdownSeq_;
    countdownDeadlineMs_ = QpcNowMs() + 5000.0;
    PushUiSnapshot();
}

void OverlayHost::CancelForegroundCountdown(uint64_t expectedSeq) {
    AssertOwnerThread();
    if (!countdownActive_ || expectedSeq == 0 || expectedSeq != countdownSeq_) return;
    countdownActive_ = false;
    PushUiSnapshot();
}

void OverlayHost::RefreshWindowList() {
    AssertOwnerThread();
    RefreshCatalog();
    std::vector<WindowListEntry> list;
    WindowTracker::EnumerateEligibleWindows(catalog_, shared_->studioHwnd.load(std::memory_order_acquire), list);
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->windowList = std::move(list);
    }
    PushUiSnapshot();
}

void OverlayHost::RefreshPresets() {
    AssertOwnerThread();
    std::vector<std::wstring> names;
    if (const std::wstring dir = PresetsDir(); !dir.empty()) ProfileStore::ListPresets(dir, names);
    if (names.empty()) names.push_back(L"Default");
    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->presetNames = std::move(names);
}

Settings OverlayHost::CurrentSettings() const {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    return shared_->settings;
}

std::wstring OverlayHost::PresetsDir() const {
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        if (!shared_->testPresetsDir.empty()) return shared_->testPresetsDir;
        if (!shared_->presetAppFolderIo) return {}; // a test without its own folder
    }
    return ProfileStore::DefaultPresetsDir();
}

void OverlayHost::ApplySettings(const Settings& s, bool replacesBaseline, uint32_t maskApply) {
    AssertOwnerThread();
    if (!s.IsValid()) return;
    const Settings applied = s.Clamped();
    const MaskLeaf& leaf = applied.uiMaskFile;
    MaskPixels displaced; // released after the lock
    bool leafChanged = false;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->settings = applied;
        ++shared_->settingsVersion;
        if (replacesBaseline) ++shared_->presetBaselineRevision;
        // The name and what is drawn for it change in one step: no frame uses one file under another's name.
        MaskFrameState& m = shared_->maskFrame;
        leafChanged = !(m.leaf == leaf);
        const bool overlay = m.overlay && !leaf.empty() && !(maskApply & kMaskClearOverlay);
        if (leafChanged) {
            m.leaf = leaf;
            displaced = std::move(m.pixels);
            m.pixels.reset();
            m.contentId = ++maskContentSerial_;
        }
        if (leafChanged || overlay != m.overlay) ++m.revision;
        m.overlay = overlay;
    }
    presetDirty_ = !applied.PersistedEquals(cleanSettings_); // returning to the saved values is clean again
    if (shared_->renderCmdEvent) SetEvent(shared_->renderCmdEvent);
    if (leafChanged) {
        maskStatus_ = leaf.empty() ? MaskStatus::None : MaskStatus::Loading;
        maskRefreshing_ = false;
        RequestMask(leaf, false);
    } else if ((maskApply & kMaskReload) && !leaf.empty()) {
        maskRefreshing_ = true; // good data stays on screen until the new read finishes
        RequestMask(leaf, false);
    }
    PushUiSnapshot();
}

std::wstring OverlayHost::MasksDir() const {
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        if (!shared_->enableMaskIo) return {};
        if (!shared_->testMasksDir.empty()) return shared_->testMasksDir;
        if (!shared_->maskAppFolderIo) return {}; // a test without its own folder
    }
    const std::wstring exeDir = GetExeDirectory();
    return exeDir.empty() ? std::wstring{} : exeDir + L"masks";
}

bool OverlayHost::EnsureMaskWorker() {
    if (maskWorker_ && maskWorker_->ThreadHandle() &&
        WaitForSingleObject(maskWorker_->ThreadHandle(), 0) == WAIT_TIMEOUT) return true;
    std::wstring dir = MasksDir();
    if (dir.empty()) return false;
    maskWorker_ = std::make_unique<MaskWorker>(std::move(dir));
    if (maskWorker_->Start()) return true;
    maskWorker_.reset();
    return false;
}

void OverlayHost::RequestMask(const MaskLeaf& leaf, bool createFolder) {
    ++maskRequestSerial_;
    if (learnHoldDraft_ && learnHoldMaskSerial_ != 0 && maskRequestSerial_ != learnHoldMaskSerial_) ReleaseHeldLearnDraft();
    if (EnsureMaskWorker() && maskWorker_->Submit({ maskRequestSerial_, leaf, createFolder || !maskScanned_ })) return;
    // Without file access (every host that did not ask for it) a selected file is simply unavailable.
    maskRefreshing_ = false;
    if (leaf.empty()) {
        bool wanted = false;
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            wanted = shared_->enableMaskIo;
        }
        maskStatus_ = wanted ? MaskStatus::WorkerFailed : MaskStatus::None;
    } else {
        PublishMaskContent(nullptr, MaskStatus::WorkerFailed);
    }
}

void OverlayHost::PublishMaskContent(MaskPixels pixels, MaskStatus status) {
    MaskPixels displaced;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        MaskFrameState& m = shared_->maskFrame;
        displaced = std::move(m.pixels);
        m.pixels = std::move(pixels);
        m.contentId = ++maskContentSerial_;
        ++m.revision;
        if (!m.pixels) m.overlay = false;
    }
    maskStatus_ = status;
    maskRefreshing_ = false;
    if (shared_->renderCmdEvent) SetEvent(shared_->renderCmdEvent);
}

void OverlayHost::ClearMaskOverlay() {
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        if (!shared_->maskFrame.overlay) return;
        shared_->maskFrame.overlay = false;
        ++shared_->maskFrame.revision;
    }
    if (shared_->renderCmdEvent) SetEvent(shared_->renderCmdEvent);
}

void OverlayHost::AdoptMaskCatalog(const std::shared_ptr<const MaskCatalog>& found) {
    static const MaskCatalog kNone{};
    const MaskCatalog& now = found ? *found : kNone; // the folder could not be read: offer nothing
    if (now.leaves == maskCatalog_->leaves && now.truncated == maskCatalog_->truncated) return;
    auto next = std::make_shared<MaskCatalog>(now);
    next->serial = ++maskCatalogSerial_;
    maskCatalog_ = std::move(next);
}

void OverlayHost::PollMask() {
    bool changed = false;
    MaskRenderResult feedback{};
    MaskLeaf leaf{};
    uint64_t contentId = 0;
    bool hasPixels = false;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        feedback = shared_->maskRender;
        leaf = shared_->maskFrame.leaf;
        contentId = shared_->maskFrame.contentId;
        hasPixels = shared_->maskFrame.pixels != nullptr;
    }
    if (feedback.changes != maskRenderSeen_) {
        maskRenderSeen_ = feedback.changes;
        if (feedback.uploadFailed && feedback.contentId == contentId && hasPixels) {
            // The decoded data stays for the next device or Refresh; until then nothing is masked.
            maskStatus_ = MaskStatus::UploadFailed;
            ClearMaskOverlay();
            changed = true;
        } else if (maskStatus_ == MaskStatus::UploadFailed && hasPixels) {
            maskStatus_ = MaskStatus::Ready;
            changed = true;
        }
    }

    MaskResult r;
    while (maskWorker_ && maskWorker_->TryTake(r)) {
        if (r.serial != maskRequestSerial_ || !(r.leaf == leaf)) continue; // superseded, including A -> B -> A
        maskScanned_ = true;
        AdoptMaskCatalog(r.catalog);
        if (leaf.empty()) {
            maskStatus_ = r.status;
            maskRefreshing_ = false;
        } else {
            PublishMaskContent(std::move(r.pixels), r.status);
        }
        changed = true;
    }
    // The name may have been selected before the save, so an older status says nothing about this request.
    if (learnHoldDraft_ &&
        (maskRequestSerial_ != learnHoldMaskSerial_ || (maskStatus_ != MaskStatus::Loading && !maskRefreshing_))) {
        ReleaseHeldLearnDraft();
    }
    if (changed) PushUiSnapshot();
}

// ============================================================================
// Learn HUD
// ============================================================================
// Says what was seen most, never why: the numbers cannot tell a camera that was too fast from an effect.
const wchar_t* LearnFailureText(LearnFailure f, const LearnProgress& counts, double timedOutSec) {
    if (f == LearnFailure::NoMotion) {
        if (static_cast<double>(counts.seen) < 5.0 * timedOutSec) {
            return L"Too few new pictures arrived. Keep the game visible and running smoothly while you look around, then try again.";
        }
        const uint64_t compared = static_cast<uint64_t>(counts.accepted) + counts.tooSimilar + counts.noDetail + counts.notCamera;
        auto most = [compared](uint32_t n) { return compared != 0 && static_cast<uint64_t>(n) * 100 >= compared * 60; };
        if (most(counts.noDetail)) return L"The picture was too dark or too plain to follow. Go to a brighter, more detailed area, then try again.";
        if (most(counts.tooSimilar)) return L"The picture hardly moved. Look around in a wider sweep across detailed scenery, then try again.";
        if (most(counts.notCamera)) return L"The camera movement was hard to follow. Turn smoothly and steadily, away from effects and menus, then try again.";
    }
    switch (f) {
    case LearnFailure::NoMotion:     return L"Not enough camera movement. Look left, right, up and down in a detailed place, then try again.";
    case LearnFailure::SidewaysOnly: return L"Only sideways camera movement was seen. Look up and down too, then try again.";
    case LearnFailure::VerticalOnly: return L"Only up and down camera movement was seen. Look left and right too, then try again.";
    case LearnFailure::NothingFound: return L"No fixed HUD was found. Make sure it is visible while you look around, then try again.";
    case LearnFailure::TooMuch:      return L"Most of the picture stood still. Turn the camera further, then try again.";
    case LearnFailure::NoMemory:     return L"Not enough memory to learn the HUD. Close other apps, then try again.";
    default:                         return L"Learn HUD stopped. Try again.";
    }
}

namespace {

std::wstring LearnSaveText(MaskStatus s, bool canRetry) {
    std::wstring text = L"Not saved: ";
    switch (s) {
    case MaskStatus::Unsafe:   text += L"the masks folder is a link. Use a plain folder"; break;
    case MaskStatus::NoMemory: text += L"out of memory. Close other apps"; break;
    case MaskStatus::TooLarge: text += L"the masks folder holds too many files. Move some out"; break;
    default:                   text += L"the masks folder could not be written. Check it"; break;
    }
    return text + (canRetry ? L", then click Save Mask again." : L", then click Learn HUD again.");
}

} // namespace

void OverlayHost::PublishDraft(MaskPixels pixels, bool overlay) {
    MaskPixels displaced; // released after the lock
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        MaskFrameState& m = shared_->maskFrame;
        if (!pixels && !m.draftPixels) return;
        displaced = std::move(m.draftPixels);
        m.draftPixels = std::move(pixels);
        m.draftContentId = m.draftPixels ? ++learnDraftSerial_ : 0;
        m.draftOverlay = m.draftPixels && overlay;
        ++m.revision;
    }
    if (shared_->renderCmdEvent) SetEvent(shared_->renderCmdEvent);
}

void OverlayHost::ReleaseHeldLearnDraft() {
    if (!learnHoldDraft_ && learnHoldMaskSerial_ == 0) return;
    learnHoldDraft_ = false;
    learnHoldMaskSerial_ = 0;
    PublishDraft(nullptr, false);
}

void OverlayHost::StopLearnSampling() {
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        if (shared_->learnRun == 0) return;
        shared_->learnRun = 0;
    }
    if (shared_->renderCmdEvent) SetEvent(shared_->renderCmdEvent); // gives the graphics memory back now
}

void OverlayHost::EndLearn(LearnHudState state, const wchar_t* message) {
    const uint64_t session = learn_.session;
    StopLearnSampling();
    learnWorker_.Cancel();
    learnRun_ = 0;
    learnRebuilds_ = 0;
    learnAbortAfterSave_ = false;
    learnBase_.reset();
    learnTarget_ = {};
    learnAttachId_ = 0;
    learnW_ = learnH_ = 0;
    learnBeganMs_ = learnTimedOutSec_ = 0.0;
    learn_ = {};
    learn_.session = session;
    learn_.state = state;
    if (message) learn_.message = message;
    if (!learnHoldDraft_) {
        learnHoldMaskSerial_ = 0;
        PublishDraft(nullptr, false);
    }
    PushUiSnapshot();
}

void OverlayHost::AbortLearn(const wchar_t* message) {
    if (!LearnHudBusy(learn_.state)) return;
    if (!LearnSaving()) return EndLearn(LearnHudState::Failed, message);
    learnAbortAfterSave_ = true;
    PublishDraft(nullptr, false);
}

void OverlayHost::StartLearnHud(bool addToMask, const HostCommand* clicked) {
    AssertOwnerThread();
    if (LearnHudBusy(learn_.state)) return;
    MaskPixels base;
    bool invert = false;
    if (addToMask) {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        const MaskFrameState& m = shared_->maskFrame;
        if (m.leaf.empty() || !m.pixels || maskStatus_ == MaskStatus::UploadFailed) return;
        // Exactly the picture that was shown at the click, checked in the same step that takes it.
        if (clicked && (!(clicked->expectedMaskLeaf == m.leaf) || clicked->expectedMaskContentId == 0 ||
                        clicked->expectedMaskContentId != m.contentId ||
                        clicked->expectedMaskInvert != shared_->settings.invertMask)) return;
        base = m.pixels;
        invert = shared_->settings.invertMask;
    }
    learnHoldDraft_ = false;
    learnAbortAfterSave_ = false;
    ++learnSessionSerial_;
    EndLearn(LearnHudState::Idle, nullptr); // also clears the last message and any draft
    learn_.session = learnSessionSerial_;
    if (MasksDir().empty() || !learnWorker_.Start()) {
        EndLearn(LearnHudState::Failed, L"The masks folder is not available, so a learned mask could not be saved.");
        return;
    }
    learnBase_ = std::move(base);
    learnBaseInvert_ = invert;
    learn_.adding = addToMask;
    learn_.state = LearnHudState::Armed;
    if (target_.valid) {
        learnTarget_ = target_;
        learnAttachId_ = attachId_;
    }
    PushUiSnapshot();
}

void OverlayHost::CancelLearnHud(uint64_t session) {
    AssertOwnerThread();
    if (session == 0 || session != learn_.session || !LearnHudBusy(learn_.state) || LearnSaving()) return;
    EndLearn(LearnHudState::Idle, nullptr);
}

void OverlayHost::RetryLearnHud(uint64_t session) {
    AssertOwnerThread();
    if (session == 0 || session != learn_.session || learn_.state != LearnHudState::Review) return;
    // The same recording again, on top of the same mask even if another one was selected meanwhile.
    const bool adding = learn_.adding;
    MaskPixels base = learnBase_;
    const bool invert = learnBaseInvert_;
    EndLearn(LearnHudState::Idle, nullptr);
    StartLearnHud(false);
    if (learn_.state != LearnHudState::Armed) return;
    learn_.adding = adding;
    learnBase_ = std::move(base);
    learnBaseInvert_ = invert;
    PushUiSnapshot();
}

void OverlayHost::ToggleLearnRegion(uint64_t session, uint32_t region) {
    AssertOwnerThread();
    if (session == 0 || session != learn_.session || learn_.state != LearnHudState::Review || !learn_.draft ||
        region >= learn_.draft->regions.size()) return;
    learn_.included ^= 1ull << region;
    learn_.message.clear();
    ++learnRebuilds_;
    learnWorker_.Rebuild(learnRun_, learn_.included);
    PushUiSnapshot();
}

void OverlayHost::SaveLearnHud(uint64_t session, uint64_t included) {
    AssertOwnerThread();
    if (session == 0 || session != learn_.session || learn_.state != LearnHudState::Review || included != learn_.included ||
        included == 0) return;
    std::wstring dir = MasksDir();
    if (dir.empty()) return;
    learn_.state = LearnHudState::Processing;
    learn_.saving = true;
    learn_.message.clear();
    learnWorker_.Save(learnRun_, included, std::move(dir));
    PushUiSnapshot();
}

bool OverlayHost::LearnPictureLive() const {
    if (state_ != OverlayState::Visible || !renderReadyForGen_ || !shared_->hostVisible.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    const RenderTelemetry& t = shared_->telemetry;
    return t.generation == shared_->activeGeneration.load(std::memory_order_acquire) && !t.nativeBypassLatched &&
           t.lastConsumedQpcMs > 0.0 && QpcNowMs() - t.lastConsumedQpcMs < 1000.0;
}

void OverlayHost::CheckLearnAborts() {
    if (!LearnHudBusy(learn_.state)) return;
    if (learnAttachId_ == 0) {
        if (!target_.valid) return; // armed before HDR was started on anything
        learnTarget_ = target_;
        learnAttachId_ = attachId_;
    }
    if (!target_.valid) {
        return AbortLearn(kLearnStopped);
    }
    const bool sameWindow = target_.hwnd == learnTarget_.hwnd && target_.pid == learnTarget_.pid && target_.tid == learnTarget_.tid;
    if (attachId_ != learnAttachId_) {
        // Restarting HDR on the same window before anything was recorded changes nothing.
        if (!sameWindow || learn_.state != LearnHudState::Armed) {
            return AbortLearn(L"Learn HUD stopped because HDR was restarted or moved to another window.");
        }
        learnAttachId_ = attachId_;
    }
    if (nativeLatch_ || conflictLatched_ || explicitNative_) {
        return AbortLearn(L"Learn HUD stopped because HDR conversion was blocked. See the message at the top.");
    }
    if (recovering_ || faulted_) {
        return AbortLearn(L"Learn HUD stopped because graphics restarted. Your mask has not changed. Try again.");
    }
    if (learnW_ != 0 && hasLastPushedGeom_ && lastPushedGeom_.valid &&
        (lastPushedGeom_.width != learnW_ || lastPushedGeom_.height != learnH_)) {
        return AbortLearn(L"Learn HUD stopped because the game window changed size. Try again at the size you play in.");
    }
}

void OverlayHost::PollLearn(double nowMs) {
    if (!LearnHudBusy(learn_.state)) return;
    CheckLearnAborts();
    if (!LearnHudBusy(learn_.state)) return;

    const LearnHudStatus before = learn_;
    learn_.hasTarget = target_.valid;
    switch (learn_.state) {
    case LearnHudState::Armed:
        if (!LearnPictureLive()) break;
        learnW_ = lastPushedGeom_.width;
        learnH_ = lastPushedGeom_.height;
        learn_.state = LearnHudState::Countdown;
        {
            const uint32_t test = shared_->testLearnCountdownMs.load(std::memory_order_acquire);
            learnDeadlineMs_ = nowMs + (test ? test : kLearnCountdownMs);
        }
        learn_.countdownSec = static_cast<uint32_t>(std::ceil((learnDeadlineMs_ - nowMs) / 1000.0));
        break;
    case LearnHudState::Countdown:
    case LearnHudState::Recording:
        if (!LearnPictureLive() && (learn_.state == LearnHudState::Countdown || state_ != OverlayState::Visible)) {
            // The game went out of view: start over when it is back. Parts of two sweeps are never mixed.
            StopLearnSampling();
            learnWorker_.Cancel();
            learnRun_ = 0;
            learnW_ = learnH_ = 0;
            learn_.state = LearnHudState::Armed;
            learn_.progressPercent = 0;
            break;
        }
        if (learn_.state == LearnHudState::Countdown) {
            learn_.countdownSec = static_cast<uint32_t>(std::max(1.0, std::ceil((learnDeadlineMs_ - nowMs) / 1000.0)));
            if (nowMs < learnDeadlineMs_) break;
            learnRun_ = ++learnRunSerial_;
            learnWorker_.Begin(learnRun_, learnW_, learnH_, learnBase_, learnBaseInvert_);
            {
                std::lock_guard<std::mutex> lock(shared_->mutex);
                shared_->learnRun = learnRun_;
            }
            const uint32_t test = shared_->testLearnTimeoutMs.load(std::memory_order_acquire);
            learnDeadlineMs_ = nowMs + (test ? test : kLearnTimeoutMs);
            learnBeganMs_ = nowMs;
            learnTimedOutSec_ = 0.0;
            learn_.state = LearnHudState::Recording;
            learn_.progressPercent = 0;
            learn_.needX = learn_.needY = true;
            break;
        }
        {
            bool noMemory = false;
            {
                std::lock_guard<std::mutex> lock(shared_->mutex);
                noMemory = shared_->learnRender.failed && shared_->learnRender.run == learnRun_;
            }
            if (noMemory) {
                AbortLearn(L"Not enough graphics memory to learn the HUD. HDR and your mask are unaffected.");
                return;
            }
            const LearnProgress p = learnWorker_.ProgressOf(learnRun_);
            learn_.progressPercent = static_cast<uint32_t>(p.Fraction() * 100.0f);
            learn_.needX = !p.movedX;
            learn_.needY = !p.movedY;
            if (p.ready || nowMs >= learnDeadlineMs_) {
                if (!p.ready) learnTimedOutSec_ = (nowMs - learnBeganMs_) / 1000.0;
                StopLearnSampling();
                learnWorker_.Finish(learnRun_);
                learn_.state = LearnHudState::Processing;
            }
        }
        break;
    default:
        break;
    }

    LearnEvent e;
    while (learnWorker_.TryTake(e)) {
        if (e.run != learnRun_ || learnRun_ == 0) continue;
        switch (e.kind) {
        case LearnEvent::Kind::Draft:
            learn_.state = LearnHudState::Review;
            learn_.draft = e.draft;
            learn_.included = e.included;
            learn_.coverage = e.coverage;
            PublishDraft(std::move(e.pixels), true);
            break;
        case LearnEvent::Kind::Preview:
            if (learnRebuilds_ > 0) --learnRebuilds_;
            if (learnAbortAfterSave_) break;
            if (learnRebuilds_ != 0 || e.included != learn_.included) break; // a later click is already on its way
            learn_.coverage = e.coverage;
            PublishDraft(std::move(e.pixels), true);
            break;
        case LearnEvent::Kind::Failed:
            if (LearnSaving()) break; // a preview that failed; the save still answers for itself
            EndLearn(LearnHudState::Failed, LearnFailureText(e.failure, e.progress, learnTimedOutSec_));
            return;
        case LearnEvent::Kind::SaveFailed:
            if (learnAbortAfterSave_) { // there is no game left to review it on
                EndLearn(LearnHudState::Failed, LearnSaveText(e.saveStatus, false).c_str());
                return;
            }
            learn_.state = LearnHudState::Review; // the draft is still there
            learn_.saving = false;
            learn_.message = LearnSaveText(e.saveStatus, true);
            break;
        case LearnEvent::Kind::Saved: {
            // From here on it is an ordinary mask, chosen the way the arrows would choose it. The draft
            // stays on screen without its color until the file has been read back.
            Settings s = CurrentSettings();
            s.uiMaskFile = e.leaf;
            s.invertMask = false;
            {
                std::lock_guard<std::mutex> lock(shared_->mutex);
                if (shared_->maskFrame.draftPixels) {
                    shared_->maskFrame.draftOverlay = false;
                    ++shared_->maskFrame.revision;
                }
            }
            learnHoldDraft_ = !learnAbortAfterSave_;
            EndLearn(LearnHudState::Idle, nullptr);
            ApplySettings(s, false, kMaskClearOverlay | kMaskReload); // the new file may have the name already selected
            if (learnHoldDraft_) {
                learnHoldMaskSerial_ = maskRequestSerial_;
                if (maskStatus_ != MaskStatus::Loading && !maskRefreshing_) { // nothing is on its way
                    learnHoldDraft_ = false;
                    learnHoldMaskSerial_ = 0;
                    PublishDraft(nullptr, false);
                }
            }
            return;
        }
        }
    }
    if (learn_.state != before.state || learn_.progressPercent != before.progressPercent || learn_.countdownSec != before.countdownSec ||
        learn_.needX != before.needX || learn_.needY != before.needY || learn_.hasTarget != before.hasTarget ||
        learn_.coverage != before.coverage || learn_.message != before.message) {
        PushUiSnapshot();
    }
}

void OverlayHost::CycleMask(int step, uint64_t catalogSerial) {
    AssertOwnerThread();
    if ((step != 1 && step != -1) || catalogSerial != maskCatalog_->serial || LearnHudBusy(learn_.state)) return;
    Settings s = CurrentSettings();
    const std::vector<MaskLeaf>& files = maskCatalog_->leaves;
    // Ring position 0 is None. The position always comes from the selected name.
    const auto at = std::find_if(files.begin(), files.end(), [&](const MaskLeaf& f) {
        return !s.uiMaskFile.empty() && MaskLeafSameFile(f, s.uiMaskFile);
    });
    size_t next = 0; // a selected file that is not listed: either arrow first returns to None
    if (s.uiMaskFile.empty() || at != files.end()) {
        const size_t n = files.size() + 1;
        const size_t pos = s.uiMaskFile.empty() ? 0 : static_cast<size_t>(at - files.begin()) + 1;
        next = (pos + (step > 0 ? 1 : n - 1)) % n;
    }
    const MaskLeaf leaf = next == 0 ? MaskLeaf{} : files[next - 1];
    if (leaf == s.uiMaskFile) return;
    s.uiMaskFile = leaf;
    if (leaf.empty()) s.invertMask = false;
    ApplySettings(s, false);
}

void OverlayHost::RefreshMasks() {
    AssertOwnerThread();
    const MaskLeaf leaf = CurrentSettings().uiMaskFile;
    maskRefreshing_ = true;
    RequestMask(leaf, true);
    PushUiSnapshot();
}

void OverlayHost::ToggleMaskOverlay(const MaskLeaf& expectedLeaf, uint64_t expectedContentId, bool onlyOff) {
    AssertOwnerThread();
    if (!onlyOff && LearnHudBusy(learn_.state)) return; // queued before the recording began
    bool on = false;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        MaskFrameState& m = shared_->maskFrame;
        on = m.overlay;
        if (!onlyOff && (!(m.leaf == expectedLeaf) || m.contentId != expectedContentId)) return; // another image by now
        if (!on) {
            if (onlyOff || !m.pixels || m.leaf.empty() || maskStatus_ == MaskStatus::UploadFailed) return;
            m.overlay = true;
            ++m.revision;
        }
    }
    if (on) ClearMaskOverlay();
    else if (shared_->renderCmdEvent) SetEvent(shared_->renderCmdEvent);
    PushUiSnapshot();
}

void OverlayHost::CaptureUndo() {
    undo_ = { true, CurrentSettings(), presetName_, cleanSettings_, prevPreviewBeforeSplit_ };
}

void OverlayHost::UndoLastChange() {
    AssertOwnerThread();
    if (!undo_.valid) return;
    const UndoState u = std::move(undo_);
    undo_ = {};
    // Name and settings return together: old settings never end up under a newly loaded name.
    presetName_ = u.presetName;
    cleanSettings_ = u.cleanSettings;
    prevPreviewBeforeSplit_ = u.prevPreview;
    presetError_.clear();
    ApplySettings(u.settings, true, kMaskClearOverlay); // the restored baseline brings the matching dirty marker back with it
}

bool OverlayHost::FinishPresetOp(bool ok, const std::wstring& err, uint64_t opToken) {
    if (ok) presetError_.clear();
    else presetError_ = err;
    presetOpToken_ = std::max(presetOpToken_, opToken);
    presetOpOk_ = ok;
    return ok;
}

bool OverlayHost::LoadPreset(const std::wstring& name, std::wstring& outErr, bool recordUndo, uint64_t opToken) {
    AssertOwnerThread();
    Settings loaded{};
    const std::wstring dir = PresetsDir();
    if (dir.empty()) outErr = kNoPresetsFolder;
    if (dir.empty() || !ProfileStore::LoadPreset(dir, name, loaded, outErr)) {
        FinishPresetOp(false, outErr, opToken);
        PushUiSnapshot();
        return false;
    }
    // Reloading what is already active and unedited changes nothing, so it keeps the older undo step.
    if (recordUndo && (!loaded.PersistedEquals(CurrentSettings()) || _wcsicmp(name.c_str(), presetName_.c_str()) != 0)) {
        CaptureUndo();
    }
    presetName_ = ProfileStore::LogicalName(name);
    cleanSettings_ = loaded.Clamped();
    prevPreviewBeforeSplit_ = DebugMode::Off; // Split history belongs to the previous settings
    FinishPresetOp(true, {}, opToken);
    ApplySettings(loaded, true, kMaskClearOverlay | kMaskReload); // an explicit Load always rereads the PNG
    return true;
}

bool OverlayHost::SavePreset(const std::wstring& name, std::wstring& outErr, bool replaceIfExists,
                             bool onlyIfActive, uint64_t opToken) {
    AssertOwnerThread();
    const Settings cur = CurrentSettings();
    bool ok = false;
    if (onlyIfActive && _wcsicmp(name.c_str(), presetName_.c_str()) != 0) {
        // A Load queued ahead of this Save would otherwise put its settings into the old file.
        outErr = L"Not saved: a different preset was loaded first. Click Save again.";
    } else if (const std::wstring dir = PresetsDir(); dir.empty()) {
        outErr = kNoPresetsFolder;
    } else {
        ok = ProfileStore::SavePresetAtomic(dir, name, cur, outErr, &lastSavedPreset_, replaceIfExists);
    }
    if (!FinishPresetOp(ok, outErr, opToken)) {
        PushUiSnapshot();
        return false;
    }
    presetName_ = ProfileStore::LogicalName(name);
    cleanSettings_ = cur;
    presetDirty_ = false;
    undo_ = {};
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        ++shared_->presetBaselineRevision;
    }
    RefreshPresets();
    PushUiSnapshot();
    return true;
}

void OverlayHost::RestoreDefaults() {
    AssertOwnerThread();
    const Settings def{};
    if (!def.PersistedEquals(CurrentSettings())) CaptureUndo();
    prevPreviewBeforeSplit_ = DebugMode::Off;
    presetError_.clear();
    ApplySettings(def, true, kMaskClearOverlay);
}

void OverlayHost::ApplyStarter(DisplayStarter starter) {
    AssertOwnerThread();
    const Settings before = CurrentSettings();
    Settings s = before;
    s.ApplyDisplayStarter(starter);
    s = s.Clamped();
    if (s.PersistedEquals(before)) {
        ClearMaskOverlay();
        PushUiSnapshot();
        return;
    }
    CaptureUndo();
    ApplySettings(s, true, kMaskClearOverlay);
}

void OverlayHost::MatchEdgeWhite() {
    AssertOwnerThread();
    Settings s = CurrentSettings();
    ApplySettingEdit(s, SettingField::MarginWhite, SettingOp::Set, s.paperWhiteNits);
    ApplySettings(s.Clamped());
}

void OverlayHost::MatchDisplayPeak(uint64_t expectedAttachId, HWND hwnd, DWORD pid, DWORD tid) {
    AssertOwnerThread();
    auto refuse = [&](const wchar_t* why) {
        attachErrorBanner_ = why;
        attachErrorUntilMs_ = QpcNowMs() + 5000.0;
        PushUiSnapshot();
    };
    // The click named one attachment or one listed window; anything else is stale.
    if (target_.valid ? (expectedAttachId == 0 || expectedAttachId != attachId_) : (expectedAttachId != 0)) return;

    RefreshCatalog();
    RefreshListedOutputs();
    OutputInfo oi{};
    if (target_.valid) {
        RefreshAttachedPeak();
        if (!catalog_.FindByDeviceName(targetDeviceName_.c_str(), oi)) {
            refuse(L"Could not read the display's reported peak. Set Peak Brightness by eye.");
            return;
        }
    } else {
        TargetIdentity id{};
        if (!WindowTracker::CaptureIdentity(hwnd, id) || id.pid != pid || id.tid != tid) {
            refuse(L"Selected window changed. Refresh and try again.");
            return;
        }
        RECT cr{};
        if (!WindowTracker::FindWindowOutput(catalog_, hwnd, cr, oi)) {
            refuse(L"Could not find the window's display. Restore the window and try again.");
            return;
        }
    }
    std::wstring why;
    if (!WindowTracker::VerifyTargetMonitorMatch(oi, target_.valid && allowSdrForSmoke_, why)) {
        refuse(FriendlyBannerReason(OverlayState::Blocked, why).c_str());
        return;
    }
    const DisplayPeakReport report = ResolveDisplayPeak(oi.hasMaxLuminance, oi.rawMaxLuminance);
    if (!report.Usable()) {
        refuse(L"This display does not report a usable peak. Set Peak Brightness by eye.");
        return;
    }
    const Settings before = CurrentSettings();
    Settings s = before;
    s.displayPeakNits = report.rawNits;
    s = s.Clamped(); // also keeps Limit at or below the new peak
    if (s.PersistedEquals(before)) {
        PushUiSnapshot();
        return;
    }
    CaptureUndo();
    ApplySettings(s);
}

void OverlayHost::DragDisplayPeak(uint64_t gestureId, float peakNits, bool cancel) {
    AssertOwnerThread();
    if (gestureId == 0 || !std::isfinite(peakNits)) return;
    Settings s = CurrentSettings();
    const bool continuing = peakDrag_.id == gestureId && s.displayPeakNits == peakDrag_.lastPeak &&
                            s.marginWhiteNits == peakDrag_.lastEdge;
    if (cancel) {
        if (!continuing) return; // nothing applied yet, or a newer edit owns these values
        s.displayPeakNits = peakDrag_.startPeak;
        s.marginWhiteNits = peakDrag_.startEdge;
        peakDrag_ = {};
        ApplySettings(s.Clamped(), false);
        return;
    }
    if (!continuing) peakDrag_ = { gestureId, s.displayPeakNits, s.marginWhiteNits, 0.0f, 0.0f };
    // Always limited from the starting Limit, so dragging back up restores it.
    s.displayPeakNits = peakNits;
    s.marginWhiteNits = peakDrag_.startEdge;
    s = s.Clamped();
    peakDrag_.lastPeak = s.displayPeakNits;
    peakDrag_.lastEdge = s.marginWhiteNits;
    ApplySettings(s, false);
}

void OverlayHost::RequestVerifyTransport() {
    AssertOwnerThread();
    if (target_.valid) {
        // The diagnostic occupies the render thread long enough to trip the stall watchdog.
        attachErrorBanner_ = L"Check Capture Path refused while active; click Stop first.";
        attachErrorUntilMs_ = QpcNowMs() + 4000.0;
        PushUiSnapshot();
        return;
    }
    shared_->verifyTransportRequest.store(true, std::memory_order_release);
    if (shared_->renderCmdEvent) SetEvent(shared_->renderCmdEvent);
}

void OverlayHost::EditSetting(SettingField field, SettingOp op, float value) {
    AssertOwnerThread();
    // Applied to the latest settings, never to a stale Studio snapshot.
    Settings s = CurrentSettings();
    const DebugMode previewBefore = s.preview;
    ApplySettingEdit(s, field, op, value);
    if (previewBefore != DebugMode::Split && s.preview == DebugMode::Split) prevPreviewBeforeSplit_ = previewBefore;
    ApplySettings(s.Clamped(), false);
}

void OverlayHost::ToggleAnalysis() {
    EditSetting(SettingField::AnalysisOverlay, SettingOp::Toggle, 0.0f);
}

void OverlayHost::CaptureScreenshotForAttach(uint64_t expectedAttachId) {
    AssertOwnerThread();
    if (!target_.valid || expectedAttachId == 0 || expectedAttachId != attachId_) {
        SetShotStatus(*shared_, L"Screenshot cancelled: target changed", 8000.0, true);
        PushUiSnapshot();
        return;
    }
    CaptureScreenshot(expectedAttachId);
}

void OverlayHost::CaptureScreenshot(uint64_t expectedAttachId) {
    AssertOwnerThread();
    if (expectedAttachId != 0 && (!target_.valid || expectedAttachId != attachId_)) {
        SetShotStatus(*shared_, L"Screenshot cancelled: target changed", 8000.0, true);
        PushUiSnapshot();
        return;
    }
    if (!target_.valid) {
        SetShotStatus(*shared_, L"Screenshot needs an active window", 8000.0, true);
    } else if (!CanPublishActiveCapture()) {
        SetShotStatus(*shared_, L"Screenshot needs an active, unpaused target", 8000.0, true);
    } else {
        // Bind the request to exactly what is attached now.
        ScreenshotRequest r{};
        r.attachmentId = attachId_;
        r.generation = shared_->activeGeneration.load(std::memory_order_acquire);
        r.panicEpoch = shared_->panicEpoch.load(std::memory_order_acquire);
        bool full = false;
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            full = shared_->shotRequests.size() >= kMaxQueuedShotRequests;
            if (!full) {
                r.seq = ++shared_->shotRequestSeq;
                r.mode = shared_->settings.shotMode;
                r.sizeMode = shared_->settings.shotSize;
                r.includeHud = shared_->settings.shotIncludeHud;
                shared_->shotRequests.push_back(r);
            }
        }
        if (full) {
            shared_->shotRejectedCount.fetch_add(1, std::memory_order_relaxed);
            SetShotStatus(*shared_, L"Screenshot queue is full", 8000.0, true);
        }
        if (shared_->renderCmdEvent) SetEvent(shared_->renderCmdEvent);
    }
    PushUiSnapshot();
}

void OverlayHost::CancelShotRequests(const wchar_t* reason) {
    bool cancelled = false;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        cancelled = !shared_->shotRequests.empty();
        shared_->shotRequests.clear();
    }
    if (cancelled) SetShotStatus(*shared_, reason, 8000.0, true);
}

// A positive driver observation is retained until consumed here, so a later negative sample
// cannot erase it before the host has seen it.
void OverlayHost::ConsumePendingPositive() {
    ConflictSnapshot p{};
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        if (!shared_->hasPendingPositive) return;
        p = shared_->pendingPositive;
        shared_->hasPendingPositive = false;
    }
    if (target_.valid && p.targetPid == target_.pid && p.targetDevice == targetDeviceName_ &&
        p.generation >= attachGeneration_) {
        LatchConflict();
    }
}

void OverlayHost::ResetSessionMax() {
    AssertOwnerThread();
    shared_->resetSessionMax.store(true, std::memory_order_release);
    if (shared_->renderCmdEvent) SetEvent(shared_->renderCmdEvent);
}

void OverlayHost::RevokeShowPermission() {
    AssertOwnerThread();
    showRevoked_ = true;
    HideOverlayImmediate();
}

bool OverlayHost::ConflictMatches(const ConflictSnapshot& c) const {
    return c.valid && target_.valid &&
           c.generation == shared_->activeGeneration.load(std::memory_order_acquire) &&
           c.targetPid == target_.pid &&
           c.targetDevice == targetDeviceName_;
}

bool OverlayHost::HasFreshVerifiedConflictClearLocked(DWORD pid, const std::wstring& deviceName) const {
    const bool pendingPos = shared_->hasPendingPositive &&
                            shared_->pendingPositive.targetPid == pid &&
                            shared_->pendingPositive.targetDevice == deviceName;
    if (pendingPos) return false;
    const ConflictSnapshot& c = shared_->conflict;
    const bool freshMatch = c.valid && !c.isStale &&
                            (QpcNowMs() - c.timestampMs <= 1000.0) &&
                            c.generation == shared_->activeGeneration.load(std::memory_order_acquire) &&
                            c.targetPid == pid &&
                            c.targetDevice == deviceName;
    if (!freshMatch || c.activeMatchedConflict || c.uncertainWarning || !c.targetClearedVerified) {
        return false;
    }
    const bool nvapiInactive = c.nvapiStateQueried && !c.nvapiActive;
    const bool shmInactiveForTarget = c.shmAvailable && c.shmCoherent && c.shmDisplayResolved &&
                                      (c.shmStatusActive == 0 || (pid != 0 && c.shmStatusPid == pid));
    return nvapiInactive || shmInactiveForTarget;
}

void OverlayHost::LatchConflict() {
    if (target_.valid) {
        lastConflictPid_ = target_.pid;
        lastConflictDevice_ = targetDeviceName_;
    }
    if (conflictLatched_) return; // rising edge only: sustained conflicts never re-wake the worker
    conflictLatched_ = true;
    attachErrorBanner_.clear();
    attachErrorUntilMs_ = 0.0;
    HideOverlayImmediate();
    ResetCaptureGeneration(true, true);
    state_ = OverlayState::Blocked;
    stateReason_ = L"Driver HDR is active. Turn off RTX HDR for this window, then click Retry.";
}

void OverlayHost::RevokeAckForUnknownTelemetry() {
    if (!sourceAckSdr_) return;
    telemetryDropped_ = true;
    SetSourceAcknowledgedSdr(false);
    if (!conflictLatched_ && !nativeLatch_ && !safetyReadUnresolved_) {
        attachErrorBanner_ = L"Driver HDR check stopped. Click Resume SDR or Stop.";
        attachErrorUntilMs_ = 0.0; // pinned until Resume SDR / Retry / Stop
    } else {
        attachErrorBanner_.clear();
        attachErrorUntilMs_ = 0.0;
    }
}

void OverlayHost::ApplyConflictSample(const ConflictSnapshot& c) {
    if (!ConflictMatches(c)) return; // other generation, process or output: discard
    if (c.activeMatchedConflict) LatchConflict();
    // Coherent shared memory alone proves nothing unless it is attributed to this display.
    const bool known = !c.isStale &&
        (c.nvapiStateQueried || (c.shmAvailable && c.shmCoherent && c.shmDisplayResolved));
    if (known) {
        telemetryWasKnown_ = true;
        telemetryDeadlineMs_ = QpcNowMs() + 1500.0;
    } else if (telemetryWasKnown_) {
        telemetryWasKnown_ = false;
        RevokeAckForUnknownTelemetry();
    }
}

uint64_t OverlayHost::AdvanceGeneration(const uint64_t* newAttachId) {
    std::lock_guard<std::mutex> boundary(shared_->shotCommitMutex);
    if (newAttachId) shared_->activeAttachId.store(*newAttachId, std::memory_order_release);
    return shared_->activeGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
}

void OverlayHost::OnValidatedFrame(uint64_t generation) {
    renderReadyForGen_ = true;
    readyGeneration_ = generation;
    recovering_ = false; // explicit Recovering -> ready: a validated frame was presented
}

ShowSnapshot OverlayHost::SampleShowSnapshot() {
    ShowSnapshot now{};
    if (!target_.valid) return now;
    now.geomOk = WindowTracker::EvaluateGeometry(catalog_, target_.hwnd, 0, 0, allowSdrForSmoke_, now.ev);
    if (!now.geomOk) return now;
    HWND studio = shared_->studioHwnd.load(std::memory_order_acquire);
    RECT studioRect{};
    if (studio && IsWindow(studio)) DisplayCatalog::GetExtendedFrameBounds(studio, studioRect);
    HWND fgTest = shared_->testForegroundOverride.load(std::memory_order_acquire);
    now.fg = WindowTracker::EvaluateForeground(target_.hwnd, studio, now.ev.output.monitor,
                                               now.ev.output.desktopRect, fgTest, fgTest != nullptr);
    now.obstructionClear = WindowTracker::CheckObstruction(target_.hwnd, overlayHwnd_, studio,
                                                           now.ev.clientScreenRect, studioRect).clear;
    return now;
}

bool OverlayHost::CanShowOverlayNow(const ShowSnapshot& now, bool overlayMustBePlaced) {
    const uint64_t generation = shared_->activeGeneration.load(std::memory_order_acquire);
    if (!renderReadyForGen_ || readyGeneration_ != generation) return false;
    if (!target_.valid || !WindowTracker::IsTargetAlive(target_)) return false; // HWND, PID and TID
    if (!overlayHwnd_ || !overlayEnabled_ || !sourceAckSdr_ || explicitNative_ || nativeLatch_ ||
        conflictLatched_ || faulted_ || recovering_ || primingTimedOut_ || heartbeatStalled_ || showRevoked_ ||
        shared_->panicFlag.load(std::memory_order_acquire) || shared_->stopFlag.load(std::memory_order_acquire)) {
        return false;
    }
    const uint64_t beat = shared_->renderHeartbeatTicks.load(std::memory_order_acquire);
    LARGE_INTEGER frequency{};
    if (beat == 0 || !QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0 ||
        static_cast<double>(QpcNowTicks() - beat) * 1000.0 / static_cast<double>(frequency.QuadPart) > 250.0) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        const ConflictSnapshot& p = shared_->pendingPositive;
        if (shared_->hasPendingPositive && p.targetPid == target_.pid && p.targetDevice == targetDeviceName_) {
            return false;
        }
        if (ConflictMatches(shared_->conflict) && shared_->conflict.activeMatchedConflict) return false;
    }
    // Same output and same size as the frame that was rendered, at the target's current rectangle.
    const GeometryCommand& g = lastPushedGeom_;
    if (!now.geomOk || !hasLastPushedGeom_ || !g.valid || g.generation != generation ||
        now.ev.output.monitor != g.monitor || now.ev.output.adapterLuid.LowPart != g.adapterLuid.LowPart ||
        now.ev.output.adapterLuid.HighPart != g.adapterLuid.HighPart || now.ev.output.deviceName != g.deviceName ||
        now.ev.output.sdrWhiteLevel != g.sdrWhiteLevel || now.ev.width != g.width || now.ev.height != g.height ||
        !SameRect(now.ev.clientScreenRect, g.clientScreenRect)) {
        return false;
    }
    if (now.fg != ForegroundVerdict::AllowTarget && now.fg != ForegroundVerdict::AllowOffMonitorStudio &&
        now.fg != ForegroundVerdict::AllowOffMonitorOther) {
        return false;
    }
    if (!now.obstructionClear) return false;
    if (overlayMustBePlaced) {
        RECT actual{};
        if (!IsWindowVisible(overlayHwnd_) || !IsOverlayPlacedAboveTarget(target_.hwnd, overlayHwnd_) ||
            !GetWindowRect(overlayHwnd_, &actual) || !SameRect(actual, now.ev.clientScreenRect)) {
            return false;
        }
    }
    return true;
}

bool OverlayHost::RevalidateShowPermit(GeometryEval& ev) {
    if (!target_.valid || !overlayEnabled_ || !sourceAckSdr_ || explicitNative_ || nativeLatch_ ||
        conflictLatched_ || faulted_ || showRevoked_ || !overlayHwnd_ ||
        shared_->panicFlag.load(std::memory_order_acquire) ||
        shared_->stopFlag.load(std::memory_order_acquire)) {
        return false;
    }
    if (!WindowTracker::EvaluateGeometry(catalog_, target_.hwnd, 0, 0, allowSdrForSmoke_, ev)) return false;
    // The frame about to become visible must match the bounds it was rendered for.
    if (!hasLastPushedGeom_ || !lastPushedGeom_.valid ||
        !SameRect(ev.clientScreenRect, lastPushedGeom_.clientScreenRect)) {
        return false;
    }
    HWND studio = shared_->studioHwnd.load(std::memory_order_acquire);
    RECT studioRect{};
    if (studio && IsWindow(studio)) DisplayCatalog::GetExtendedFrameBounds(studio, studioRect);
    HWND fgTest = shared_->testForegroundOverride.load(std::memory_order_acquire);
    const ForegroundVerdict fgv = WindowTracker::EvaluateForeground(
        target_.hwnd, studio, ev.output.monitor, ev.output.desktopRect, fgTest, fgTest != nullptr);
    if (fgv != ForegroundVerdict::AllowTarget && fgv != ForegroundVerdict::AllowOffMonitorStudio &&
        fgv != ForegroundVerdict::AllowOffMonitorOther) {
        return false;
    }
    return WindowTracker::CheckObstruction(target_.hwnd, overlayHwnd_, studio, ev.clientScreenRect, studioRect).clear;
}

void OverlayHost::SuspendAfterShowFailure(const wchar_t* reason, bool countError, bool injected) {
    if (countError) {
        (injected ? shared_->injectedErrorCount : shared_->errorCount).fetch_add(1, std::memory_order_relaxed);
        if (!injected && reason && reason[0] != L'\0') {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            if (shared_->telemetry.lastError.empty()) {
                shared_->telemetry.lastError = reason;
            }
        }
    }
    HideOverlayImmediate();
    renderReadyForGen_ = false;
    ResetCaptureGeneration(true, true);
    state_ = OverlayState::Suspended;
    stateReason_ = reason;
}

void OverlayHost::Tick() {
    AssertOwnerThread();
    if (shared_->stopFlag.load(std::memory_order_acquire)) {
        RevokeShowPermission(); // hide before any worker is joined
        return;
    }
    DrainCommands();
    PollMask(); // also while detached or hidden

    double nowMs = QpcNowMs();
    PollLearn(nowMs);

    // 5-second Focus foreground countdown
    if (countdownActive_) {
        if (nowMs >= countdownDeadlineMs_) {
            countdownActive_ = false;
            HWND fg = GetForegroundWindow();
            HWND studio = shared_->studioHwnd.load(std::memory_order_acquire);
            std::wstring why;
            if (!WindowTracker::IsWindowEligibleForStart(fg, studio, overlayHwnd_, hostHwnd_, why)) {
                attachErrorBanner_ = L"Focus timer cancelled: " + why;
                attachErrorUntilMs_ = nowMs + 5000.0;
                if (!target_.valid) stateReason_ = attachErrorBanner_;
            } else {
                RefreshCatalog();
                GeometryEval fgEv{};
                if (!WindowTracker::EvaluateGeometry(catalog_, fg, 0, 0, false, fgEv)) {
                    attachErrorBanner_ = L"Focus timer cancelled: " +
                                         FriendlyBannerReason(OverlayState::Blocked, fgEv.reason);
                    attachErrorUntilMs_ = nowMs + 5000.0;
                    if (!target_.valid) stateReason_ = attachErrorBanner_;
                } else {
                    StartHdrTarget(fg, false);
                }
            }
        }
        PushUiSnapshot();
    }

    if (target_.valid) {
        if (!WindowTracker::IsTargetAlive(target_)) {
            DetachTarget(L"Target window closed");
            return;
        }

        // [P0-3] Persistent render heartbeat stall check (>250 ms). Only a shown or ready overlay
        // needs protecting; a hidden slow rebuild must not be reset over and over.
        uint64_t hb = shared_->renderHeartbeatTicks.load(std::memory_order_acquire);
        const bool protecting = renderReadyForGen_ ||
                                (overlayHwnd_ && IsWindowVisible(overlayHwnd_));
        if (hb != 0 && !recovering_ && protecting) {
            static const double invFreqMs = []() {
                LARGE_INTEGER f{};
                QueryPerformanceFrequency(&f);
                return (f.QuadPart > 0) ? (1000.0 / static_cast<double>(f.QuadPart)) : 0.0;
            }();
            double stallMs = static_cast<double>(QpcNowTicks() - hb) * invFreqMs;
            if (stallMs > 250.0) {
                // [N-3] Advance generation ONCE upon entering stalled state (not every 8 ms tick).
                if (!heartbeatStalled_) {
                    heartbeatStalled_ = true;
                    stallRecoverAfterMs_ = nowMs + 250.0;
                    ResetCaptureGeneration(true, true);
                }
            } else if (heartbeatStalled_ && nowMs >= stallRecoverAfterMs_) {
                heartbeatStalled_ = false;
            }
        } else {
            heartbeatStalled_ = false;
        }
        if (primingTimedOut_ && nowMs >= stallRecoverAfterMs_) {
            primingTimedOut_ = false;
        }

        GeometryEval ev{};
        bool geomOk = WindowTracker::EvaluateGeometry(catalog_, target_.hwnd, 0, 0, allowSdrForSmoke_, ev);
        if (geomOk && !ev.output.deviceName.empty()) {
            const bool outputChanged = ev.output.deviceName != targetDeviceName_ ||
                                       ev.output.sdrWhiteLevel != lastWhiteLevel_ ||
                                       ev.output.isHdr != lastOutputIsHdr_;
            const bool sizeChanged = hasLastPushedGeom_ && lastPushedGeom_.valid &&
                                     (ev.width != lastPushedGeom_.width || ev.height != lastPushedGeom_.height);
            targetDeviceName_ = ev.output.deviceName;
            lastWhiteLevel_ = ev.output.sdrWhiteLevel;
            lastOutputIsHdr_ = ev.output.isHdr;
            AdoptReportedPeak(ev.output);
            // Old pixels are never shown at a new size, scale or output: require a fresh frame.
            if (outputChanged || sizeChanged) ResetCaptureGeneration(true, true);
        }

        ConsumePendingPositive();
        const uint64_t tickGeneration = shared_->activeGeneration.load(std::memory_order_acquire);
        if (tickGeneration != telemetryGeneration_) {
            telemetryGeneration_ = tickGeneration;
            telemetryDeadlineMs_ = nowMs + 1500.0;
        }
        if (telemetryWasKnown_ && nowMs > telemetryDeadlineMs_) {
            telemetryWasKnown_ = false; // silence after a known status is uncertainty
            RevokeAckForUnknownTelemetry();
        }
        HWND studio = shared_->studioHwnd.load(std::memory_order_acquire);
        RECT studioRect{};
        if (studio && IsWindow(studio)) DisplayCatalog::GetExtendedFrameBounds(studio, studioRect);

        HWND fgTest = shared_->testForegroundOverride.load(std::memory_order_acquire);
        ForegroundVerdict fgv = geomOk
            ? WindowTracker::EvaluateForeground(target_.hwnd, studio, ev.output.monitor, ev.output.desktopRect,
                                                fgTest, fgTest != nullptr)
            : ForegroundVerdict::DenyNullOrUninspectable;

        ObstructionResult obs{};
        if (geomOk) {
            obs = WindowTracker::CheckObstruction(target_.hwnd, overlayHwnd_, studio, ev.clientScreenRect, studioRect);
        }

        // [P1-3] 1-second telemetry expiration check + latched conflict
        bool conflictActive = false;
        bool telemetryWentStale = false;
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            if (ConflictMatches(shared_->conflict)) {
                if (nowMs - shared_->conflict.timestampMs > 1000.0) {
                    shared_->conflict.isStale = true;
                    shared_->conflict.uncertainWarning = true;
                    shared_->conflict.summary = L"WARN: Conflict telemetry stale (>1 s)";
                    telemetryWentStale = true;
                } else {
                    shared_->conflict.isStale = false;
                    conflictActive = shared_->conflict.activeMatchedConflict;
                }
            }
        }
        if (conflictActive) LatchConflict();
        if (telemetryWentStale && telemetryWasKnown_) {
            telemetryWasKnown_ = false;
            RevokeAckForUnknownTelemetry();
        }

        OverlayDecisionInput di{};
        di.attached = true;
        di.panicActive = shared_->panicFlag.load(std::memory_order_acquire);
        di.overlayEnabled = overlayEnabled_;
        di.sourceAcknowledgedSdr = sourceAckSdr_;
        di.explicitNativeBypass = explicitNative_;
        di.activeConflictBlock = conflictActive;
        di.conflictLatched = conflictLatched_;
        di.targetAlive = true;
        di.geometryValid = geomOk;
        di.obstructionClear = obs.clear;
        di.obstructionReason = obs.reason;
        di.fgVerdict = fgv;
        di.renderReady = renderReadyForGen_;
        di.alpha0Priming = alpha0Active_;
        di.heartbeatStalled = heartbeatStalled_;
        di.primingTimedOut = primingTimedOut_;
        di.recovering = recovering_;
        di.nativeLatch = nativeLatch_;
        di.faulted = faulted_;

        OverlayDecisionOutput dec = EvaluateState(di);

        // [P0-3] When leaving shouldCapture (e.g. Suspended/Blocked/ArmedHidden),
        // invalidate readiness and advance generation so resume never flashes a stale frame!
        if (!dec.shouldCapture && (renderReadyForGen_ || alpha0Active_)) {
            HideOverlayImmediate();
            ResetCaptureGeneration(true, true);
            di.renderReady = false;
            di.alpha0Priming = false;
            dec = EvaluateState(di);
        }

        // Require 100 ms clear stability before leaving Suspended into Priming
        if (state_ == OverlayState::Suspended && dec.shouldCapture) {
            if (suspendClearSinceMs_ <= 0.0) suspendClearSinceMs_ = nowMs;
            if (nowMs - suspendClearSinceMs_ < 100.0) {
                dec.shouldShow = false;
                dec.shouldCapture = false;
                dec.nextState = OverlayState::Suspended;
                dec.reason = L"Stabilizing foreground/geometry";
            }
        } else {
            suspendClearSinceMs_ = 0.0;
        }

        state_ = dec.nextState;
        stateReason_ = dec.reason;

        // Publish geometry first: the final gate compares against what the renderer is working to.
        SyncGeometryCommand(geomOk && dec.shouldCapture && CanPublishActiveCapture(), ev);

        // [P0-2] Keep alpha-0 priming window shown while DXGI un-occlusion handshake is in flight.
        if (dec.shouldShow) {
            const ShowSnapshot now{ geomOk, ev, fgv, obs.clear };
            if (!CanShowOverlayNow(now, false)) {
                SuspendAfterShowFailure(L"Show conditions changed");
            } else if (!ShowOverlayAdjacent(ev.clientScreenRect)) {
                SuspendAfterShowFailure(L"Failed positioning overlay", true, placementInjected_);
                placementInjected_ = false;
            } else if (!CanShowOverlayNow(SampleShowSnapshot(), true)) {
                SuspendAfterShowFailure(L"Overlay is not where the frame belongs");
            }
        } else if (dec.nextState == OverlayState::PrimingAlpha0) {
            if (!ShowOverlayAdjacent(ev.clientScreenRect)) {
                HideOverlayImmediate();
                ResetCaptureGeneration(true, true);
                state_ = OverlayState::Suspended;
                stateReason_ = L"Failed positioning alpha-0 prime";
            }
        } else {
            HideOverlayImmediate();
        }
    }

    // The stopped picker describes each window's current display, not the one at the last Refresh.
    if (!target_.valid && nowMs - lastListCheckMs_ >= 1000.0) {
        lastListCheckMs_ = nowMs;
        RefreshListedOutputs();
    }

    if (nowMs - lastStatusPushMs_ >= 200.0) {
        lastStatusPushMs_ = nowMs;
        PushUiSnapshot();
    }
}

void OverlayHost::PushUiSnapshot() {
    AssertOwnerThread();
    UiStatusSnapshot snap{};
    snap.state = state_;
    snap.stateReason = stateReason_;
    snap.sourceAcknowledgedSdr = sourceAckSdr_;
    snap.explicitNativeBypass = explicitNative_;
    snap.overlayEnabled = overlayEnabled_;
    snap.hotkeysOk = allHotkeysOk_;
    snap.panicHotkeyOk = panicHotkeyOk_;
    snap.countdownActive = countdownActive_;
    snap.countdownSeq = countdownSeq_;
    snap.countdownRemainingMs = countdownActive_
        ? std::max(0, static_cast<int>(countdownDeadlineMs_ - QpcNowMs()))
        : 0;
    snap.presetDirty = presetDirty_;
    snap.presetName = presetName_;
    snap.presetError = presetError_;
    snap.presetOpToken = presetOpToken_;
    snap.hasUndo = undo_.valid;
    snap.presetOpOk = presetOpOk_;
    snap.hotkeys = hotkeys_;
    snap.hasAttachedTarget = target_.valid;
    snap.attachedHwnd = target_.valid ? target_.hwnd : nullptr;
    snap.attachedPid = target_.valid ? target_.pid : 0;
    snap.attachedTid = target_.valid ? target_.tid : 0;
    snap.attachId = attachId_;
    snap.telemetryDropped = telemetryDropped_;
    snap.conflictLatched = conflictLatched_;
    snap.nativeLatch = nativeLatch_;
    snap.safetyReadUnresolved = safetyReadUnresolved_;
    snap.effectivePeakCap = currentEffectivePeakCap_;
    snap.attachedPeak = attachedPeak_;
    if (target_.valid) {
        snap.attachedLabel = target_.exeBaseName.empty() ? L"Attached window" : target_.exeBaseName;
    }
    snap.maskCatalog = maskCatalog_;
    snap.maskStatus = maskStatus_;
    snap.maskRefreshing = maskRefreshing_;
    snap.learn = learn_;

    const double nowMs = QpcNowMs();
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        snap.settings = shared_->settings;
        const MaskFrameState& mask = shared_->maskFrame;
        snap.maskUsable = !mask.leaf.empty() && mask.pixels && maskStatus_ != MaskStatus::UploadFailed;
        snap.maskOverlay = mask.overlay;
        snap.maskContentId = mask.contentId;
        snap.maskWidth = mask.pixels ? mask.pixels->width : 0;
        snap.maskHeight = mask.pixels ? mask.pixels->height : 0;
        if (ConflictMatches(shared_->conflict)) snap.conflict = shared_->conflict;
        snap.render = shared_->telemetry;
        if (!target_.valid || snap.render.generation < attachGeneration_) {
            // Live values belong to the attachment that produced them; keep only the durable results.
            RenderTelemetry idle{};
            idle.transportStatus = std::move(snap.render.transportStatus);
            idle.lastError = std::move(snap.render.lastError);
            idle.errorCount = snap.render.errorCount;
            snap.render = std::move(idle);
        }
        if (nowMs < shared_->shotStatusUntilMs) {
            snap.shotStatus = shared_->shotStatus;
            snap.shotStatusIsError = shared_->shotStatusIsError;
        }
        const bool driverKnown = snap.conflict.valid && !snap.conflict.isStale &&
                                 (snap.conflict.nvapiStateQueried ||
                                  (snap.conflict.shmAvailable && snap.conflict.shmCoherent && snap.conflict.shmDisplayResolved));
        snap.telemetryUnavailable = target_.valid && !telemetryWasKnown_ && !telemetryDropped_ &&
                                    !conflictLatched_ && !driverKnown;
        if (conflictLatched_) {
            snap.driverCheckStatus = L"Driver HDR conflict detected — turn off RTX HDR for this window, then click Retry";
        } else if (nativeLatch_) {
            snap.driverCheckStatus = L"Input looks like HDR or invalid pixels — check in-game HDR/Auto HDR, then click Retry";
        } else if (state_ == OverlayState::Fault) {
            snap.driverCheckStatus = L"Graphics error — click Retry or Stop";
        } else if (telemetryDropped_ && safetyReadUnresolved_) {
            snap.driverCheckStatus = L"Driver HDR check stopped and GPU check unreadable — click Retry";
        } else if (telemetryDropped_) {
            snap.driverCheckStatus = L"Driver HDR check stopped — click Resume SDR to continue";
        } else if (!target_.valid) {
            snap.driverCheckStatus = L"Idle (no window active)";
        } else if (driverKnown) {
            snap.driverCheckStatus = L"Driver HDR check active (no conflict detected)";
        } else {
            snap.driverCheckStatus = L"Driver HDR check unavailable — GPU pixel guard active";
        }

        // Clean single-line warning/notice matching the primary action priority!
        // Initial unknown-at-start telemetry stays in Diagnostics and never overwrites HDR Active.
        if (!panicHotkeyOk_) {
            snap.warningText = L"Emergency Stop shortcut (Ctrl+Alt+Shift+Backspace) unavailable";
        } else if (!attachErrorBanner_.empty() && (attachErrorUntilMs_ == 0.0 || nowMs < attachErrorUntilMs_)) {
            snap.warningText = attachErrorBanner_;
        } else if (snap.conflict.activeMatchedConflict || conflictLatched_) {
            snap.warningText = L"Driver HDR is active. Turn off RTX HDR for this window, then click Retry.";
        } else if (nativeLatch_) {
            snap.warningText = L"Input looks like HDR or invalid pixels. Check in-game HDR and Auto HDR, then click Retry.";
        } else if (state_ == OverlayState::Fault) {
            snap.warningText = L"Could not start graphics. Click Retry or Stop.";
        } else if (telemetryDropped_ && safetyReadUnresolved_) {
            snap.warningText = L"Driver HDR check stopped and GPU check unreadable. Click Retry to restart safely.";
        } else if (telemetryDropped_) {
            snap.warningText = L"Driver HDR check stopped. Click Resume SDR or Stop.";
        } else if (state_ == OverlayState::Blocked || state_ == OverlayState::Suspended ||
                   state_ == OverlayState::Recovering) {
            snap.warningText = FriendlyBannerReason(state_, snap.stateReason);
        } else if (!allHotkeysOk_) {
            snap.warningText = L"One or more secondary shortcuts unavailable — retry in Advanced -> Diagnostics.";
        }
        shared_->uiStatus = snap;
    }

    HWND studio = shared_->studioHwnd.load(std::memory_order_acquire);
    if (studio && IsWindow(studio)) {
        PostMessageW(studio, kMsgStudioNotify, 0, 0);
    }
}

} // namespace wgc_itm
