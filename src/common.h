#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#ifndef WDA_NONE
#define WDA_NONE 0x00000000
#endif

using Microsoft::WRL::ComPtr;

namespace wgc_itm {

// ============================================================================
// Constants & Flags
// ============================================================================
constexpr uint32_t kFlagRcas         = 1u << 0;
constexpr uint32_t kFlagDenoise      = 1u << 1;
constexpr uint32_t kFlagDeband       = 1u << 2;
constexpr uint32_t kFlagMultiScale   = 1u << 3;
constexpr uint32_t kFlagAnimateTaps  = 1u << 4;
constexpr uint32_t kFlagMarginDimmer    = 1u << 5;
constexpr uint32_t kFlagLocalHighlights = 1u << 6;
constexpr uint32_t kFlagOutputDither    = 1u << 7;

constexpr float kDefaultHdrRatio = 1.15f;
constexpr float kDefaultAplLow   = 0.10f;
constexpr float kDefaultAplHigh  = 0.50f;
constexpr float kDefaultAplFloor = 0.35f;

constexpr uint32_t kHotKeyIdToggleOverlay = 1;
constexpr uint32_t kHotKeyIdToggleSplit   = 2;
constexpr uint32_t kHotKeyIdPanic         = 3;
constexpr uint32_t kHotKeyIdScreenshot    = 4;
constexpr uint32_t kHotKeyIdAnalysis      = 5;

// Analysis overlay panel bits (AnalysisCB.panelFlags)
constexpr uint32_t kPanelMetrics  = 1u << 0;
constexpr uint32_t kPanelWaveform = 1u << 1;
constexpr uint32_t kPanelCie      = 1u << 2;

constexpr uint32_t kHudWidth   = 520;
constexpr uint32_t kHudHeight  = 210;
constexpr uint32_t kWaveWidth  = 512;
constexpr uint32_t kWaveHeight = 256;
constexpr uint32_t kCieSize    = 256;

constexpr UINT kMsgHostRenderAck     = WM_APP + 10;
constexpr UINT kMsgHostPrimeAlpha    = WM_APP + 11;
constexpr UINT kMsgHostStateChanged  = WM_APP + 12;
constexpr UINT kMsgHostTelemetry     = WM_APP + 13;
constexpr UINT kMsgHostDetachTarget  = WM_APP + 14;
constexpr UINT kMsgHostPanic         = WM_APP + 15;
constexpr UINT kMsgHostVerifyTrans   = WM_APP + 16;
constexpr UINT kMsgHostCommand       = WM_APP + 17;
constexpr UINT kMsgHostWhiteChanged  = WM_APP + 18;
constexpr UINT kMsgHostPeakChanged   = WM_APP + 19; // reported peak only: never hides or resets capture
constexpr UINT kMsgStudioNotify      = WM_APP + 20;
constexpr UINT kMsgSmokeHitTest      = WM_APP + 30;

// ============================================================================
// Settings (immutable snapshot published atomically to RenderLoop)
// ============================================================================
enum class SourceEotf : uint32_t { Gamma22 = 0, Gamma24 = 1, Srgb = 2 };
enum class ToneCurve : uint32_t { SmoothPQ = 0, Rational = 1, RenoFX = 2 }; // shown as PQ Quartic, Classic, RenoFX ITM
enum class DebugMode : uint32_t { Off = 0, Split = 1, Heatmap = 2, Gate = 3, Gamut = 4, Clip = 5 };
constexpr uint32_t kDebugModeCount = 6;
enum class ShotMode : uint32_t { After = 0, Pair = 1, SideBySide = 2 };
enum class ShotSize : uint32_t { Discord = 0, Lossless = 1 };
enum class AdaptationMode : uint32_t { Off = 0, SmoothAsymmetric = 1 };
enum class PresentationMode : uint32_t { LowLatency = 0, Synchronized = 1 };
enum class SourceMode : uint32_t { Unknown = 0, Sdr8 = 1, Native = 2 };
enum class GamutTarget : uint32_t { Rec709 = 0, DisplayP3 = 1, Bt2020 = 2 };
enum class DisplayStarter : uint32_t { MiniLed = 0, Oled = 1, Reference = 2 };

// One PNG file name inside the masks folder, stored inline so Settings copies never allocate.
// Built only by TryMaskLeaf: 1-48 ASCII characters plus ".png", zero-filled to the end. Empty means None.
struct MaskLeaf {
    std::array<char, 53> bytes{}; // 48 ASCII stem + ".png" + NUL
    bool empty() const noexcept { return bytes[0] == 0; }
    std::string_view view() const noexcept {
        size_t n = 0;
        while (n < bytes.size() && bytes[n] != 0) ++n;
        return { bytes.data(), n };
    }
    bool operator==(const MaskLeaf&) const = default;
};
bool TryMaskLeaf(std::wstring_view input, MaskLeaf& out) noexcept;
bool ValidStoredLeaf(const MaskLeaf& leaf) noexcept; // includes the canonical empty value

struct Settings {
    SourceEotf sourceEotf = SourceEotf::Gamma22;
    float targetGamma = 2.2f;
    float paperWhiteNits = 203.0f;
    float displayPeakNits = 1207.0f;
    float saturation = 1.0f;
    ToneCurve toneCurve = ToneCurve::SmoothPQ;
    float expansionStart = 0.70f;
    float rationalShape = 2.0f;
    float renofxStart = 0.15f;    // RenoFX ITM only: linear level where the boost begins
    float renofxRamp = 1.0f;      // RenoFX ITM only: how early highlights rise
    float renofxGamutExp = 0.75f; // RenoFX ITM only: share of the color expansion that is kept
    AdaptationMode adaptation = AdaptationMode::Off;
    float aplFloor = kDefaultAplFloor;
    float releaseSeconds = 0.75f;
    float emissiveLift = 0.20f;
    GamutTarget gamutTarget = GamutTarget::DisplayP3;
    float highlightSat = 0.0f;
    float specularBlowout = 0.0f;
    bool localHighlights = false;
    float localHighlightFloor = 0.35f;
    bool outputDither = false;
    bool rcas = true;
    float rcasAmount = 1.0f;
    bool denoise = true;
    bool deband = true;
    bool multiScale = true;
    float fineRadius = 10.0f;
    float wideRadius = 36.0f;
    float threshold = 1.75f;
    float grainProtect = 1.25f;
    bool animateTaps = false;
    bool marginDimmer = false;
    float marginWhiteNits = 203.0f;
    float marginFeather = 0.03f;
    float top = 0.08f;
    float bottom = 0.14f;
    float left = 0.0f;
    float right = 0.0f;
    DebugMode preview = DebugMode::Off;
    float split = 0.50f;
    PresentationMode presentation = PresentationMode::LowLatency;
    bool analysisOverlay = false;
    bool showMetricsHud = true;
    bool showWaveform = true;
    bool showCie = true;
    ShotMode shotMode = ShotMode::After;
    ShotSize shotSize = ShotSize::Discord;
    bool shotIncludeHud = false;
    MaskLeaf uiMaskFile{};    // empty: no custom UI mask
    bool invertMask = false;  // always false while uiMaskFile is empty

    static bool IsFalseColorView(DebugMode d) {
        return d == DebugMode::Heatmap || d == DebugMode::Gamut || d == DebugMode::Clip;
    }

    uint32_t Flags() const {
        uint32_t f = 0;
        if (rcas) f |= kFlagRcas;
        if (denoise) f |= kFlagDenoise;
        if (deband) f |= kFlagDeband;
        if (multiScale) f |= kFlagMultiScale;
        if (animateTaps) f |= kFlagAnimateTaps;
        if (marginDimmer) f |= kFlagMarginDimmer;
        if (localHighlights) f |= kFlagLocalHighlights;
        if (outputDither) f |= kFlagOutputDither;
        return f;
    }

    static bool IsFiniteRange(float v, float lo, float hi) {
        return std::isfinite(v) && v >= lo && v <= hi;
    }

    bool IsValid() const {
        return IsFiniteRange(targetGamma, 2.0f, 2.6f) &&
               IsFiniteRange(paperWhiteNits, 80.0f, 350.0f) &&
               IsFiniteRange(displayPeakNits, 400.0f, 4000.0f) &&
               IsFiniteRange(saturation, 0.0f, 1.5f) &&
               IsFiniteRange(expansionStart, 0.20f, 0.90f) &&
               IsFiniteRange(rationalShape, 1.3f, 4.0f) &&
               IsFiniteRange(renofxStart, 0.05f, 0.60f) &&
               IsFiniteRange(renofxRamp, 0.25f, 4.0f) &&
               IsFiniteRange(renofxGamutExp, 0.0f, 1.0f) &&
               IsFiniteRange(aplFloor, 0.20f, 0.85f) &&
               IsFiniteRange(releaseSeconds, 0.05f, 5.0f) &&
               IsFiniteRange(emissiveLift, 0.0f, 0.35f) &&
               IsFiniteRange(highlightSat, 0.0f, 0.40f) &&
               IsFiniteRange(specularBlowout, 0.0f, 1.0f) &&
               IsFiniteRange(localHighlightFloor, 0.15f, 0.85f) &&
               IsFiniteRange(rcasAmount, 0.0f, 1.0f) &&
               IsFiniteRange(fineRadius, 2.0f, 64.0f) &&
               IsFiniteRange(wideRadius, 4.0f, 128.0f) &&
               IsFiniteRange(threshold, 0.5f, 6.0f) &&
               IsFiniteRange(grainProtect, 0.25f, 6.0f) &&
               IsFiniteRange(marginWhiteNits, 80.0f, 4000.0f) &&
               marginWhiteNits <= displayPeakNits && // same range Clamped() would enforce
               IsFiniteRange(marginFeather, 0.005f, 0.20f) &&
               IsFiniteRange(top, 0.0f, 0.5f) &&
               IsFiniteRange(bottom, 0.0f, 0.5f) &&
               IsFiniteRange(left, 0.0f, 0.5f) &&
               IsFiniteRange(right, 0.0f, 0.5f) &&
               IsFiniteRange(split, 0.0f, 1.0f) &&
               static_cast<uint32_t>(sourceEotf) <= 2u &&
               static_cast<uint32_t>(toneCurve) <= 2u &&
               static_cast<uint32_t>(adaptation) <= 1u &&
               static_cast<uint32_t>(gamutTarget) <= 2u &&
               static_cast<uint32_t>(preview) < kDebugModeCount &&
               static_cast<uint32_t>(shotMode) <= 2u &&
               static_cast<uint32_t>(shotSize) <= 1u &&
               static_cast<uint32_t>(presentation) <= 1u &&
               ValidStoredLeaf(uiMaskFile) &&
               !(uiMaskFile.empty() && invertMask);
    }

    Settings Clamped() const {
        Settings s = *this;
        s.targetGamma         = std::clamp(std::isfinite(s.targetGamma) ? s.targetGamma : 2.2f, 2.0f, 2.6f);
        s.paperWhiteNits      = std::clamp(std::isfinite(s.paperWhiteNits) ? s.paperWhiteNits : 203.0f, 80.0f, 350.0f);
        s.displayPeakNits     = std::clamp(std::isfinite(s.displayPeakNits) ? s.displayPeakNits : 1207.0f, 400.0f, 4000.0f);
        s.saturation          = std::clamp(std::isfinite(s.saturation) ? s.saturation : 1.0f, 0.0f, 1.5f);
        s.expansionStart      = std::clamp(std::isfinite(s.expansionStart) ? s.expansionStart : 0.70f, 0.20f, 0.90f);
        s.rationalShape       = std::clamp(std::isfinite(s.rationalShape) ? s.rationalShape : 2.0f, 1.3f, 4.0f);
        s.renofxStart         = std::clamp(std::isfinite(s.renofxStart) ? s.renofxStart : 0.15f, 0.05f, 0.60f);
        s.renofxRamp          = std::clamp(std::isfinite(s.renofxRamp) ? s.renofxRamp : 1.0f, 0.25f, 4.0f);
        s.renofxGamutExp      = std::clamp(std::isfinite(s.renofxGamutExp) ? s.renofxGamutExp : 0.75f, 0.0f, 1.0f);
        s.aplFloor            = std::clamp(std::isfinite(s.aplFloor) ? s.aplFloor : kDefaultAplFloor, 0.20f, 0.85f);
        s.releaseSeconds      = std::clamp(std::isfinite(s.releaseSeconds) ? s.releaseSeconds : 0.75f, 0.05f, 5.0f);
        s.emissiveLift        = std::clamp(std::isfinite(s.emissiveLift) ? s.emissiveLift : 0.20f, 0.0f, 0.35f);
        s.highlightSat        = std::clamp(std::isfinite(s.highlightSat) ? s.highlightSat : 0.0f, 0.0f, 0.40f);
        s.specularBlowout     = std::clamp(std::isfinite(s.specularBlowout) ? s.specularBlowout : 0.0f, 0.0f, 1.0f);
        s.localHighlightFloor = std::clamp(std::isfinite(s.localHighlightFloor) ? s.localHighlightFloor : 0.35f, 0.15f, 0.85f);
        s.rcasAmount          = std::clamp(std::isfinite(s.rcasAmount) ? s.rcasAmount : 1.0f, 0.0f, 1.0f);
        s.fineRadius          = std::clamp(std::isfinite(s.fineRadius) ? s.fineRadius : 10.0f, 2.0f, 64.0f);
        s.wideRadius          = std::clamp(std::isfinite(s.wideRadius) ? s.wideRadius : 36.0f, 4.0f, 128.0f);
        s.threshold           = std::clamp(std::isfinite(s.threshold) ? s.threshold : 1.75f, 0.5f, 6.0f);
        s.grainProtect        = std::clamp(std::isfinite(s.grainProtect) ? s.grainProtect : 1.25f, 0.25f, 6.0f);
        s.marginWhiteNits     = std::clamp(std::isfinite(s.marginWhiteNits) ? s.marginWhiteNits : 203.0f, 80.0f, std::max(s.displayPeakNits, s.paperWhiteNits));
        s.marginFeather       = std::clamp(std::isfinite(s.marginFeather) ? s.marginFeather : 0.03f, 0.005f, 0.20f);
        s.top                 = std::clamp(std::isfinite(s.top) ? s.top : 0.08f, 0.0f, 0.5f);
        s.bottom              = std::clamp(std::isfinite(s.bottom) ? s.bottom : 0.14f, 0.0f, 0.5f);
        s.left                = std::clamp(std::isfinite(s.left) ? s.left : 0.0f, 0.0f, 0.5f);
        s.right               = std::clamp(std::isfinite(s.right) ? s.right : 0.0f, 0.0f, 0.5f);
        s.split               = std::clamp(std::isfinite(s.split) ? s.split : 0.5f, 0.0f, 1.0f);
        if (!ValidStoredLeaf(s.uiMaskFile)) s.uiMaskFile = {};
        if (s.uiMaskFile.empty()) s.invertMask = false;
        return s;
    }

    // Every field is persisted in a preset, so memberwise equality is "matches the saved file".
    bool operator==(const Settings& o) const = default;
    bool PersistedEquals(const Settings& o) const { return *this == o; }

    bool ColorEquals(const Settings& o) const {
        return sourceEotf == o.sourceEotf &&
               targetGamma == o.targetGamma &&
               paperWhiteNits == o.paperWhiteNits &&
               displayPeakNits == o.displayPeakNits &&
               saturation == o.saturation &&
               toneCurve == o.toneCurve &&
               expansionStart == o.expansionStart &&
               rationalShape == o.rationalShape &&
               renofxStart == o.renofxStart &&
               renofxRamp == o.renofxRamp &&
               renofxGamutExp == o.renofxGamutExp &&
               adaptation == o.adaptation &&
               aplFloor == o.aplFloor &&
               releaseSeconds == o.releaseSeconds &&
               emissiveLift == o.emissiveLift &&
               gamutTarget == o.gamutTarget &&
               highlightSat == o.highlightSat &&
               specularBlowout == o.specularBlowout &&
               localHighlights == o.localHighlights &&
               localHighlightFloor == o.localHighlightFloor &&
               outputDither == o.outputDither;
    }

    void ApplyDisplayStarter(DisplayStarter starter) {
        // Always preserve the user's calibrated display peak, paper white and UI mask!
        toneCurve = ToneCurve::SmoothPQ;
        renofxStart = 0.15f;
        renofxRamp = 1.0f;
        renofxGamutExp = 0.75f;
        gamutTarget = GamutTarget::DisplayP3;
        saturation = 1.0f;
        localHighlights = false;
        rcas = true;
        deband = true;
        switch (starter) {
        case DisplayStarter::MiniLed:
            emissiveLift = 0.20f;
            highlightSat = 0.10f;
            specularBlowout = 0.15f;
            adaptation = AdaptationMode::SmoothAsymmetric;
            aplFloor = 0.35f;
            marginDimmer = true;
            // The limit is shared with the UI mask, so a selected mask keeps the calibrated value.
            if (uiMaskFile.empty()) {
                marginWhiteNits = std::clamp(paperWhiteNits, 80.0f, std::max(displayPeakNits, paperWhiteNits));
            }
            break;
        case DisplayStarter::Oled:
            emissiveLift = 0.20f;
            highlightSat = 0.10f;
            specularBlowout = 0.15f;
            adaptation = AdaptationMode::Off;
            aplFloor = 0.55f;
            marginDimmer = false;
            break;
        case DisplayStarter::Reference:
            emissiveLift = 0.0f;
            highlightSat = 0.0f;
            specularBlowout = 0.0f;
            adaptation = AdaptationMode::Off;
            marginDimmer = false;
            break;
        }
    }
};

// ============================================================================
// Custom UI mask runtime objects. Never members of Settings, never saved.
// ============================================================================
struct DecodedMask {
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> r8; // coverage, top-down, tightly packed
};
using MaskPixels = std::shared_ptr<const DecodedMask>;

struct MaskFrameState {
    uint64_t revision = 0;  // advances on every change that can alter the picture
    uint64_t contentId = 0; // unique per committed payload or clear
    MaskLeaf leaf{};
    MaskPixels pixels{};
    bool overlay = false;   // requested temporary cyan view
    // Learn HUD result being reviewed. Drawn instead of the mask above while present, but never part of
    // the settings, a preset, Undo or a clean screenshot.
    uint64_t draftContentId = 0;
    MaskPixels draftPixels{};
    bool draftOverlay = false; // with the cyan view
};

enum class MaskStatus : uint8_t {
    None, Loading, Ready, Missing, Folder, Unsafe, TooLarge,
    InvalidPng, ReadFailed, NoMemory, WorkerFailed, UploadFailed
};
constexpr uint32_t kMaskStatusCount = 12;
inline bool IsMaskError(MaskStatus s) { return s >= MaskStatus::Missing; }

struct MaskCatalog {
    uint64_t serial = 0;          // advances only when the list itself changes
    std::vector<MaskLeaf> leaves; // sorted real files, excludes None
    bool truncated = false;
};

// ============================================================================
// Learn HUD: a short recording of camera movement becomes a reviewed UI mask (hud_learner.h).
// ============================================================================
enum class LearnHudState : uint32_t {
    Idle = 0,
    Armed,      // waiting until the game is on screen with HDR running
    Countdown,
    Recording,
    Processing, // finding the HUD, or writing the PNG
    Review,     // a draft is shown and can be changed
    Failed      // like Idle, with a message
};
constexpr uint32_t kLearnHudStateCount = 7;
inline bool LearnHudBusy(LearnHudState s) { return s != LearnHudState::Idle && s != LearnHudState::Failed; }
struct LearnHudDraft;

struct LearnHudStatus {
    LearnHudState state = LearnHudState::Idle;
    uint64_t session = 0;          // one per click on Learn HUD or Add to Mask
    bool adding = false;           // the result is added to the current mask
    bool saving = false;           // Processing: writing the PNG
    bool hasTarget = false;        // Armed: HDR was started on a window
    uint32_t countdownSec = 0;
    uint32_t progressPercent = 0;
    bool needX = false, needY = false; // Recording: this direction of camera movement is still missing
    std::shared_ptr<const LearnHudDraft> draft;
    uint64_t included = 0;         // one bit per region of the draft
    float coverage = 0.0f;         // share of the picture the mask would cover
    std::wstring message;          // Failed, or Review after a failed save
};

// Render thread: what it was asked to sample, what went wrong, and where samples were lost on their way.
// The numbers belong to `run` alone, stay readable after it has ended, and are never written anywhere.
struct LearnRenderReport {
    uint64_t run = 0;
    bool failed = false; // no graphics memory for the samples
    uint32_t eligible = 0;      // new frames drawn while a sample was due; one that could not be taken stays due
    uint32_t queued = 0;        // sampled on the GPU
    uint32_t ringFull = 0;      // not sampled: every copy was still on its way
    uint32_t unsafeDropped = 0; // sampled, then thrown away: not proven to be SDR
    uint32_t mapped = 0;        // read back
    uint32_t submitted = 0;     // handed to the analysis
    uint32_t queueFull = 0;     // not handed over: the analysis was busy. Any other refusal: the recording was over
    bool operator==(const LearnRenderReport&) const = default;
};

// What the render thread last did with one payload, on one device.
struct MaskRenderResult {
    uint64_t contentId = 0;
    uint64_t deviceSerial = 0;
    bool uploadFailed = false;
    uint64_t changes = 0; // advances on every new result, including invalidation at teardown
};

// ============================================================================
// Field-level settings edits: applied by the host to the LATEST settings, so two
// Studio clicks queued before one drain can never overwrite each other.
// ============================================================================
enum class SettingField : uint32_t {
    None = 0,
    SourceEotfF, TargetGamma, PaperWhite, DisplayPeak, Saturation, ToneCurveF,
    ExpansionStart, RationalShape, RenofxStart, RenofxRamp, RenofxGamutExp, Adaptation, AplFloor, ReleaseSeconds,
    EmissiveLift, GamutTargetF, HighlightSat, SpecularBlowout,
    LocalHighlights, LocalHighlightFloor, OutputDither,
    Rcas, RcasAmount,
    Denoise, Deband, MultiScale, FineRadius, WideRadius, Threshold, GrainProtect,
    AnimateTaps, MarginDimmer, MarginWhite, MarginFeather, Top, Bottom, Left, Right,
    Preview, Split, Presentation,
    AnalysisOverlay, ShowMetricsHud, ShowWaveform, ShowCie,
    ShotModeF, ShotSizeF, ShotIncludeHud, InvertMask
};
enum class SettingOp : uint32_t { Set = 0, Toggle = 1, Cycle = 2 };

// Single accessor table used for Set / Toggle / Cycle and drag revert.
template <class Fn>
inline void VisitSettingField(Settings& s, SettingField f, Fn&& fn) {
    switch (f) {
    case SettingField::SourceEotfF:         fn(s.sourceEotf, 3u); break;
    case SettingField::TargetGamma:         fn(s.targetGamma, 0u); break;
    case SettingField::PaperWhite:          fn(s.paperWhiteNits, 0u); break;
    case SettingField::DisplayPeak:         fn(s.displayPeakNits, 0u); break;
    case SettingField::Saturation:          fn(s.saturation, 0u); break;
    case SettingField::ToneCurveF:          fn(s.toneCurve, 3u); break;
    case SettingField::ExpansionStart:      fn(s.expansionStart, 0u); break;
    case SettingField::RationalShape:       fn(s.rationalShape, 0u); break;
    case SettingField::RenofxStart:         fn(s.renofxStart, 0u); break;
    case SettingField::RenofxRamp:          fn(s.renofxRamp, 0u); break;
    case SettingField::RenofxGamutExp:      fn(s.renofxGamutExp, 0u); break;
    case SettingField::Adaptation:          fn(s.adaptation, 2u); break;
    case SettingField::AplFloor:            fn(s.aplFloor, 0u); break;
    case SettingField::ReleaseSeconds:      fn(s.releaseSeconds, 0u); break;
    case SettingField::EmissiveLift:        fn(s.emissiveLift, 0u); break;
    case SettingField::GamutTargetF:        fn(s.gamutTarget, 3u); break;
    case SettingField::HighlightSat:        fn(s.highlightSat, 0u); break;
    case SettingField::SpecularBlowout:     fn(s.specularBlowout, 0u); break;
    case SettingField::LocalHighlights:     fn(s.localHighlights, 2u); break;
    case SettingField::LocalHighlightFloor: fn(s.localHighlightFloor, 0u); break;
    case SettingField::OutputDither:        fn(s.outputDither, 2u); break;
    case SettingField::Rcas:                fn(s.rcas, 2u); break;
    case SettingField::RcasAmount:          fn(s.rcasAmount, 0u); break;
    case SettingField::Denoise:             fn(s.denoise, 2u); break;
    case SettingField::Deband:              fn(s.deband, 2u); break;
    case SettingField::MultiScale:          fn(s.multiScale, 2u); break;
    case SettingField::FineRadius:          fn(s.fineRadius, 0u); break;
    case SettingField::WideRadius:          fn(s.wideRadius, 0u); break;
    case SettingField::Threshold:           fn(s.threshold, 0u); break;
    case SettingField::GrainProtect:        fn(s.grainProtect, 0u); break;
    case SettingField::AnimateTaps:         fn(s.animateTaps, 2u); break;
    case SettingField::MarginDimmer:        fn(s.marginDimmer, 2u); break;
    case SettingField::MarginWhite:         fn(s.marginWhiteNits, 0u); break;
    case SettingField::MarginFeather:       fn(s.marginFeather, 0u); break;
    case SettingField::Top:                 fn(s.top, 0u); break;
    case SettingField::Bottom:              fn(s.bottom, 0u); break;
    case SettingField::Left:                fn(s.left, 0u); break;
    case SettingField::Right:               fn(s.right, 0u); break;
    case SettingField::Preview:             fn(s.preview, kDebugModeCount); break;
    case SettingField::Split:               fn(s.split, 0u); break;
    case SettingField::Presentation:        fn(s.presentation, 2u); break;
    case SettingField::AnalysisOverlay:     fn(s.analysisOverlay, 2u); break;
    case SettingField::ShowMetricsHud:      fn(s.showMetricsHud, 2u); break;
    case SettingField::ShowWaveform:        fn(s.showWaveform, 2u); break;
    case SettingField::ShowCie:             fn(s.showCie, 2u); break;
    case SettingField::ShotModeF:           fn(s.shotMode, 3u); break;
    case SettingField::ShotSizeF:           fn(s.shotSize, 2u); break;
    case SettingField::ShotIncludeHud:      fn(s.shotIncludeHud, 2u); break;
    case SettingField::InvertMask:          fn(s.invertMask, 2u); break;
    case SettingField::None: break;
    }
}

inline void ApplySettingEdit(Settings& s, SettingField f, SettingOp op, float value) {
    VisitSettingField(s, f, [op, value](auto& v, uint32_t count) {
        using T = std::remove_reference_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
            v = (op == SettingOp::Set) ? (value != 0.0f) : !v;
        } else if constexpr (std::is_same_v<T, float>) {
            if (op == SettingOp::Set && std::isfinite(value)) v = value;
        } else {
            if (op == SettingOp::Set) v = static_cast<T>(static_cast<uint32_t>(value));
            else if (count > 0u) v = static_cast<T>((static_cast<uint32_t>(v) + 1u) % count);
        }
    });
}

inline float GetSettingValue(const Settings& s, SettingField f) {
    Settings copy = s;
    float out = 0.0f;
    VisitSettingField(copy, f, [&out](auto& v, uint32_t) { out = static_cast<float>(v); });
    return out;
}

// ============================================================================
// HLSL ABI Structures (verified by static_assert and D3DReflect)
// ============================================================================
struct alignas(16) FrameCB {
    uint32_t width = 0, height = 0, frameIndex = 0, flags = 0;            // 0
    float invSizeX = 0.0f, invSizeY = 0.0f, scaleS = 1.0f, invS = 1.0f;    // 16
    uint32_t sourceEotf = 0, curve = 0, debugMode = 0, adaptation = 0;     // 32
    float paper = 203.0f, peak = 1207.0f, targetGamma = 2.2f, saturation = 1.0f; // 48
    float expansionStart = 0.70f, rationalShape = 2.0f, split = 0.50f, dt = 0.0f; // 64
    float rcasAmount = 1.0f, fineRadius = 10.0f, wideRadius = 36.0f, T = 1.75f; // 80
    float grainLimit = 1.25f, feather = 0.03f, marginWhite = 203.0f, tau = 0.75f; // 96
    float marginTop = 0.08f, marginBottom = 0.14f, marginLeft = 0.0f, marginRight = 0.0f; // 112
    uint32_t tileCount = 0, minHdrPixels = 2, resetState = 0, epoch = 1;   // 128
    float aplLow = kDefaultAplLow, aplHigh = kDefaultAplHigh, aplFloor = kDefaultAplFloor, hdrRatio = kDefaultHdrRatio; // 144
    uint32_t transport = 0, freshFrame = 0, sourceMode = 0, gamutTarget = 1; // 160
    float emissiveLift = 0.20f, highlightSat = 0.0f, specularBlowout = 0.0f, localHighlightFloor = 0.35f; // 176
    uint32_t hansW = 0, hansH = 0, maskActive = 0, maskInvert = 0;           // 192
    float renofxStart = 0.15f, renofxRamp = 1.0f, renofxGamutExp = 0.75f, padReno = 0.0f; // 208
};

static_assert(sizeof(FrameCB) == 224 && alignof(FrameCB) == 16, "FrameCB must be exactly 224 bytes");
static_assert(offsetof(FrameCB, invSizeX) == 16, "FrameCB.invSize offset");
static_assert(offsetof(FrameCB, sourceEotf) == 32, "FrameCB.sourceEotf offset");
static_assert(offsetof(FrameCB, paper) == 48, "FrameCB.paper offset");
static_assert(offsetof(FrameCB, expansionStart) == 64, "FrameCB.expansionStart offset");
static_assert(offsetof(FrameCB, rcasAmount) == 80, "FrameCB.rcasAmount offset");
static_assert(offsetof(FrameCB, grainLimit) == 96, "FrameCB.grainLimit offset");
static_assert(offsetof(FrameCB, marginTop) == 112, "FrameCB.margins offset");
static_assert(offsetof(FrameCB, tileCount) == 128, "FrameCB.tileCount offset");
static_assert(offsetof(FrameCB, aplLow) == 144, "FrameCB.aplLow offset");
static_assert(offsetof(FrameCB, hdrRatio) == 156, "FrameCB.hdrRatio offset");
static_assert(offsetof(FrameCB, transport) == 160, "FrameCB.transport offset");
static_assert(offsetof(FrameCB, gamutTarget) == 172, "FrameCB.gamutTarget offset");
static_assert(offsetof(FrameCB, emissiveLift) == 176, "FrameCB.emissiveLift offset");
static_assert(offsetof(FrameCB, highlightSat) == 180, "FrameCB.highlightSat offset");
static_assert(offsetof(FrameCB, specularBlowout) == 184, "FrameCB.specularBlowout offset");
static_assert(offsetof(FrameCB, localHighlightFloor) == 188, "FrameCB.localHighlightFloor offset");
static_assert(offsetof(FrameCB, hansW) == 192, "FrameCB.hansW offset");
static_assert(offsetof(FrameCB, hansH) == 196, "FrameCB.hansH offset");
static_assert(offsetof(FrameCB, maskActive) == 200, "FrameCB.maskActive offset");
static_assert(offsetof(FrameCB, maskInvert) == 204, "FrameCB.maskInvert offset");
static_assert(offsetof(FrameCB, renofxStart) == 208, "FrameCB.renofxStart offset");
static_assert(offsetof(FrameCB, renofxRamp) == 212, "FrameCB.renofxRamp offset");
static_assert(offsetof(FrameCB, renofxGamutExp) == 216, "FrameCB.renofxGamutExp offset");

struct TileRecord {
    uint32_t valid = 0;
    uint32_t bright = 0;
    uint32_t wide = 0;
    uint32_t invalid = 0;
    float sumY = 0.0f;
    float compensation = 0.0f;
    float maxY = 0.0f;
    float pad = 0.0f;
};
static_assert(sizeof(TileRecord) == 32, "TileRecord must be 32 bytes");

struct StateRecord {
    uint32_t bypass = 0;
    uint32_t valid = 0;
    uint32_t evidence = 0;
    uint32_t epoch = 0;
    float meanY = 0.0f;
    float workingPeak = 1207.0f;
    float peakGoal = 1207.0f;
    float initialized = 0.0f;
};
static_assert(sizeof(StateRecord) == 32, "StateRecord must be 32 bytes");

// Lilium-style analysis (shaders.hlsl: LiliumTile / LiliumMetrics / AnalysisCB)
struct LiliumTile {
    float maxY, maxCll, minY, sumY, compY;
    uint32_t valid, gtPaper, gt1000, c709, cP3, c2020, cOog;
};
static_assert(sizeof(LiliumTile) == 48, "LiliumTile must be 48 bytes");

struct LiliumMetrics {
    float maxY = 0.0f;
    float maxCll = 0.0f;
    float minY = 0.0f;
    float meanY = 0.0f;
    uint32_t valid = 0;
    uint32_t gtPaper = 0;
    uint32_t gt1000 = 0;
    uint32_t c709 = 0;
    uint32_t cP3 = 0;
    uint32_t c2020 = 0;
    uint32_t cOog = 0;
    uint32_t pad = 0;
};
static_assert(sizeof(LiliumMetrics) == 48, "LiliumMetrics must be 48 bytes");

struct alignas(16) AnalysisCB {
    uint32_t viewMode = 0, panelFlags = 0, pad0 = 0, pad1 = 0;   // 0
    float hudRect[4]{};                                         // 16: x, y, w, h (pixels)
    float waveRect[4]{};                                        // 32
    float cieRect[4]{};                                         // 48
    float panelNits = 180.0f, panelAlpha = 0.80f, panelScale = 1.0f, pad2 = 0.0f; // 64
};
static_assert(sizeof(AnalysisCB) == 80, "AnalysisCB must be 80 bytes");

// FP16 RGBA surfaces copied off the GPU for one screenshot request.
struct ShotSurfaces {
    uint32_t width = 0;
    uint32_t height = 0;
    std::unique_ptr<uint16_t[]> after;  // final (or composited) FP16 scRGB
    std::unique_ptr<uint16_t[]> before; // same frame's raw capture (Pair / Side-by-Side only)
};

// ============================================================================
// Pure utility helpers
// ============================================================================
inline uint64_t CeilDiv64(uint64_t a, uint64_t b) {
    return (b == 0) ? 0 : ((a + b - 1) / b);
}

inline uint32_t MinHdrPixelsFor(uint32_t width, uint32_t height) {
    uint64_t n = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (n < 2) return 2u;
    uint64_t a = std::min<uint64_t>(64u, CeilDiv64(n, 100u));
    uint64_t b = CeilDiv64(n, 2000u);
    return static_cast<uint32_t>(std::max<uint64_t>(2u, std::max(a, b)));
}

inline bool CheckedAllocSize(uint32_t w, uint32_t h, uint64_t bytesPerPixel, uint64_t maxBytes, uint64_t& outBytes) {
    outBytes = 0;
    if (w == 0 || h == 0 || w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || h > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
        return false;
    }
    uint64_t pixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    if (pixels > (UINT64_MAX / std::max<uint64_t>(1, bytesPerPixel))) return false;
    uint64_t bytes = pixels * bytesPerPixel;
    if (bytes > maxBytes) return false;
    outBytes = bytes;
    return true;
}

inline double QpcNowMs() {
    static const double sInvFreqMs = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? (1000.0 / static_cast<double>(f.QuadPart)) : 0.0;
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * sInvFreqMs;
}

inline uint64_t QpcNowTicks() {
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<uint64_t>(c.QuadPart);
}

inline bool IsDeviceLostHr(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG;
}

inline void SafeCloseHandle(HANDLE& h) noexcept {
    if (h && h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        h = nullptr;
    }
}

inline std::wstring GetExeDirectory() {
    std::wstring buf(32768, L'\0');
    DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0 || n >= buf.size()) return L"";
    buf.resize(n);
    size_t slash = buf.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? buf.substr(0, slash + 1) : L"";
}

inline std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

inline void WriteStreamLine(DWORD stdHandleId, const std::string& line) {
    HANDLE h = GetStdHandle(stdHandleId);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    std::string buf = line;
    buf.push_back('\n');
    DWORD written = 0;
    WriteFile(h, buf.data(), static_cast<DWORD>(buf.size()), &written, nullptr);
}

inline std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char hex[8]{};
                std::snprintf(hex, sizeof(hex), "\\u%04x", c);
                out += hex;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    return out;
}

inline void EmitJsonCheck(const std::string& testName, bool passed, double actual, double limit,
                          const std::string& detail = "", const std::string& metricsJson = "") {
    std::string line;
    line.reserve(256 + detail.size() + metricsJson.size());
    char head[512]{};
    std::snprintf(head, sizeof(head),
        "{\"test\":\"%s\",\"status\":\"%s\",\"actual\":%.9g,\"limit\":%.9g",
        JsonEscape(testName).c_str(), passed ? "pass" : "fail", actual, limit);
    line = head;
    if (!detail.empty()) {
        line += ",\"detail\":\"";
        line += JsonEscape(detail);
        line += "\"";
    }
    if (!metricsJson.empty()) {
        line += ",\"metrics\":";
        line += metricsJson;
    }
    line += "}";
    WriteStreamLine(STD_OUTPUT_HANDLE, line);
}

inline void EmitJsonSkip(const std::string& testName, const std::string& detail) {
    char buf[512]{};
    std::snprintf(buf, sizeof(buf),
        "{\"test\":\"%s\",\"status\":\"skip\",\"detail\":\"%s\"}",
        JsonEscape(testName).c_str(), JsonEscape(detail).c_str());
    WriteStreamLine(STD_OUTPUT_HANDLE, buf);
}

// [P1-3] Main/HWND-thread safe worker join that pumps Win32 messages to avoid DXGI SendMessage deadlocks.
inline bool JoinWithMessagePump(HANDLE threadHandle, DWORD timeoutMs = INFINITE) {
    if (!threadHandle) return true;
    const double deadlineMs = (timeoutMs == INFINITE) ? 1e30 : (QpcNowMs() + static_cast<double>(timeoutMs));
    for (;;) {
        DWORD waitMs = INFINITE;
        if (timeoutMs != INFINITE) {
            double rem = deadlineMs - QpcNowMs();
            if (rem <= 0.0) waitMs = 0;
            else waitMs = static_cast<DWORD>(std::min(rem, 50.0));
        }
        DWORD r = MsgWaitForMultipleObjectsEx(1, &threadHandle, waitMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0) {
            return true;
        }
        if (r == WAIT_OBJECT_0 + 1) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            continue;
        }
        if (r == WAIT_TIMEOUT && timeoutMs != INFINITE && QpcNowMs() >= deadlineMs) {
            return false;
        }
        if (r == WAIT_FAILED) {
            return false;
        }
    }
}

// ============================================================================
// State Machine & Shared Telemetry Structures
// ============================================================================
enum class OverlayState : uint32_t {
    Detached = 0,
    ArmedHidden,
    Priming,
    PrimingAlpha0,
    Visible,
    Suspended,
    Blocked,
    Recovering,
    Fault
};

inline const wchar_t* OverlayStateLabel(OverlayState s) {
    switch (s) {
    case OverlayState::Detached:      return L"Detached";
    case OverlayState::ArmedHidden:   return L"Armed (Hidden)";
    case OverlayState::Priming:       return L"Priming";
    case OverlayState::PrimingAlpha0: return L"Priming (Alpha 0)";
    case OverlayState::Visible:       return L"Visible";
    case OverlayState::Suspended:     return L"Suspended";
    case OverlayState::Blocked:       return L"Blocked";
    case OverlayState::Recovering:    return L"Recovering";
    case OverlayState::Fault:         return L"Fault";
    default:                          return L"Unknown";
    }
}

struct TargetIdentity {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    DWORD tid = 0;
    std::wstring exeBaseName;
    bool valid = false;
};

// What a display says its peak is, kept apart from the limit derived from it.
enum class PeakReportKind : uint32_t { Unknown = 0, BelowRange, Usable, AboveRange };

struct DisplayPeakReport {
    PeakReportKind kind = PeakReportKind::Unknown;
    float rawNits = 0.0f;    // exactly as reported; 0 when unknown
    float capNits = 4000.0f; // bounded rendering limit
    bool Usable() const { return kind == PeakReportKind::Usable; }
};

// The only place a reported peak becomes a rendering limit. An unknown or filler report never
// throttles a manual peak; a report below the supported range keeps the 400-nit floor.
inline DisplayPeakReport ResolveDisplayPeak(bool hasReport, float rawNits) {
    if (!hasReport || !std::isfinite(rawNits) || rawNits <= 0.0f) return {};
    if (rawNits < 400.0f) return { PeakReportKind::BelowRange, rawNits, 400.0f };
    if (rawNits > 4000.0f) return { PeakReportKind::AboveRange, rawNits, 4000.0f };
    return { PeakReportKind::Usable, rawNits, rawNits };
}

// Sub-nit jitter is not a change, unless it crosses a supported boundary: that decides Match.
inline bool ReportedPeakDiffers(const DisplayPeakReport& a, const DisplayPeakReport& b) {
    return a.kind != b.kind || std::fabs(a.rawNits - b.rawNits) > 0.5f;
}

struct OutputInfo {
    HMONITOR monitor = nullptr;
    LUID adapterLuid{};
    std::wstring deviceName;
    RECT desktopRect{};
    RECT workRect{};
    uint32_t dpiX = 96;
    uint32_t dpiY = 96;
    bool isHdr = false;
    uint32_t dxgiColorSpace = 0;
    bool hasMaxLuminance = false;  // false: missing or non-finite report
    float rawMaxLuminance = 0.0f;  // as reported; see ResolveDisplayPeak for the usable limit
    float maxFullFrameLuminance = 0.0f;
    uint32_t sdrWhiteLevel = 1000;
    float sdrWhiteNits = 80.0f;
    bool validWhite = false;
    bool ambiguousPath = false;
    UINT adapterIdx = 0;
    UINT outputIdx = 0;
};

struct ConflictSnapshot {
    uint64_t generation = 0;
    uint32_t targetPid = 0;
    std::wstring targetDevice;
    double timestampMs = 0.0;
    bool valid = false;
    bool isStale = false;
    bool shmAvailable = false;
    bool shmCoherent = false;
    uint32_t shmRecordValid = 0;
    uint8_t shmEnable = 0;
    uint32_t shmPid = 0;
    uint8_t shmAny = 0;
    uint32_t shmDisplayId = 0;
    uint32_t shmStatusPid = 0;
    uint8_t shmStatusActive = 0;
    uint8_t shmStatusErrorMask = 0;
    uint8_t shmStatusAny = 0;
    uint32_t shmStatusDisplayId = 0;
    bool shmDisplayResolved = false; // SHM status display ID equals the target's resolved ID
    bool nvapiLoaded = false;
    bool nvapiInitialized = false;
    uint32_t nvapiVersion = 0;
    bool nvapiStateQueried = false;
    bool nvapiActive = false;
    uint32_t nvapiRtErrors = 0;
    uint32_t nvapiDisplayId = 0;
    bool activeMatchedConflict = false;
    bool uncertainWarning = false;
    bool targetClearedVerified = false;
    std::wstring summary;
};

struct GpuTimingSnapshot {
    double unpackMs = 0.0;
    double filterMs = 0.0;
    double toneMs = 0.0;
    double totalMs = 0.0;
    double ageMs = 0.0;
    bool valid = false;
};

struct RenderTelemetry {
    uint64_t generation = 0;
    uint64_t capturedCallbacks = 0;
    uint64_t consumedFrames = 0;
    uint64_t supersededFrames = 0;
    uint64_t presentedFrames = 0;
    uint64_t occludedPresents = 0;
    uint64_t drainFaults = 0;
    uint64_t errorCount = 0;
    uint32_t recoveryAttempt = 0;
    double arrivalIntervalP50Ms = 0.0;
    double arrivalIntervalP95Ms = 0.0;
    double lastFrameIntervalMs = 0.0;
    double lastFrameAgeMs = 0.0;
    double lastConsumedQpcMs = 0.0;
    double lastQpcMinusRelMs = 0.0;
    float workingPeakNits = 0.0f;  // 0: nothing rendered yet
    float effectivePeakCap = 0.0f;
    float meanSourceY = 0.0f;
    bool nativeBypassLatched = false;
    uint32_t lastEvidence = 0;
    uint32_t lastValidPixels = 0;
    bool tearingRequested = false;
    bool tearingActive = false;
    bool borderlessRequested = false;
    bool borderReadbackFalse = false;
    bool rateLimited = false;
    int mediaMode = -1; // -1 unknown, else DXGI_FRAME_PRESENTATION_MODE
    double mediaAgeMs = 0.0;
    GpuTimingSnapshot gpuTiming{};
    std::wstring lastError;
    uint32_t sdrWhiteLevel = 1000;
    float sdrWhiteNits = 80.0f;
    std::wstring outputName;
    bool outputIsHdr = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t transport = 0;
    std::wstring transportStatus;
    uint64_t presenterCreates = 0;
    bool tearingFallbackLatched = false;
};

struct GeometryCommand {
    uint64_t generation = 0;
    uint64_t attachId = 0; // bumps only on an explicit AttachTarget (scopes the safety latch)
    HWND targetHwnd = nullptr;
    HWND overlayHwnd = nullptr;
    HMONITOR monitor = nullptr;
    LUID adapterLuid{};
    std::wstring deviceName;
    RECT clientScreenRect{};
    int cropX = 0;
    int cropY = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t sdrWhiteLevel = 1000;
    float effectivePeakCap = 1207.0f;
    bool allowSdrOutput = false; // true ONLY for Display 2 synthetic --smoke-ms
    bool isHdrOutput = false;
    SourceMode sourceMode = SourceMode::Unknown;
    bool activeConflictBlock = false;
    bool overlayEnabled = false;
    bool valid = false;

    bool operator==(const GeometryCommand& o) const {
        return generation == o.generation &&
               attachId == o.attachId &&
               targetHwnd == o.targetHwnd &&
               overlayHwnd == o.overlayHwnd &&
               monitor == o.monitor &&
               adapterLuid.LowPart == o.adapterLuid.LowPart &&
               adapterLuid.HighPart == o.adapterLuid.HighPart &&
               deviceName == o.deviceName &&
               clientScreenRect.left == o.clientScreenRect.left &&
               clientScreenRect.top == o.clientScreenRect.top &&
               clientScreenRect.right == o.clientScreenRect.right &&
               clientScreenRect.bottom == o.clientScreenRect.bottom &&
               cropX == o.cropX &&
               cropY == o.cropY &&
               width == o.width &&
               height == o.height &&
               sdrWhiteLevel == o.sdrWhiteLevel &&
               effectivePeakCap == o.effectivePeakCap &&
               allowSdrOutput == o.allowSdrOutput &&
               isHdrOutput == o.isHdrOutput &&
               sourceMode == o.sourceMode &&
               activeConflictBlock == o.activeConflictBlock &&
               overlayEnabled == o.overlayEnabled &&
               valid == o.valid;
    }
    bool operator!=(const GeometryCommand& o) const { return !(*this == o); }
};

struct WindowListEntry {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    DWORD tid = 0;
    std::wstring title;
    std::wstring exeBaseName;
    RECT clientRect{};
    std::wstring outputName;
    bool isHdr = false; // the display the window is on, not the window's own content
    bool hasMaxLuminance = false;
    float rawMaxLuminance = 0.0f;
};

struct HotkeyConfig {
    UINT modsToggle = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
    UINT vkToggle   = 'O';
    UINT modsSplit  = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
    UINT vkSplit    = 'B';
    // [P1-1] Default Panic hotkey is Ctrl+Alt+Shift+Backspace (NOT Escape).
    UINT modsPanic  = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
    UINT vkPanic    = VK_BACK;
    UINT modsShot   = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
    UINT vkShot     = 'S';
    UINT modsAnalysis = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
    UINT vkAnalysis   = 'A';
};

struct UiStatusSnapshot {
    OverlayState state = OverlayState::Detached;
    std::wstring stateReason;
    std::wstring warningText;
    bool sourceAcknowledgedSdr = false;
    bool explicitNativeBypass = false;
    bool overlayEnabled = false;
    bool hotkeysOk = false;
    bool panicHotkeyOk = false;
    bool countdownActive = false;
    int countdownRemainingMs = 0;
    bool presetDirty = false;
    std::wstring presetName = L"Default";
    std::wstring presetError;
    std::wstring attachedLabel;
    HWND attachedHwnd = nullptr;
    DWORD attachedPid = 0;
    DWORD attachedTid = 0;
    bool hasAttachedTarget = false;
    uint64_t attachId = 0;
    uint64_t countdownSeq = 0;
    uint64_t presetOpToken = 0; // latest completed preset command (HostCommand::presetOpToken)
    bool presetOpOk = true;
    bool hasUndo = false;
    bool telemetryDropped = false;
    bool telemetryUnavailable = false;
    bool conflictLatched = false;
    bool nativeLatch = false;
    bool safetyReadUnresolved = false;
    float effectivePeakCap = 0.0f;   // 0 while detached
    DisplayPeakReport attachedPeak{}; // meaningful only while hasAttachedTarget
    std::wstring driverCheckStatus;
    ConflictSnapshot conflict{};
    RenderTelemetry render{};
    Settings settings{};
    HotkeyConfig hotkeys{};
    std::wstring shotStatus; // transient screenshot status (empty when expired)
    bool shotStatusIsError = false;

    // Custom UI mask. The selected file is settings.uiMaskFile.
    std::shared_ptr<const MaskCatalog> maskCatalog;
    MaskStatus maskStatus = MaskStatus::None;
    bool maskUsable = false;     // decoded data for the selected file, no reported upload failure
    bool maskRefreshing = false;
    bool maskOverlay = false;
    uint64_t maskContentId = 0;
    uint32_t maskWidth = 0;
    uint32_t maskHeight = 0;
    LearnHudStatus learn{};
};

// [P0-1] Typed mailbox commands executed strictly on the Main/Overlay thread.
enum class HostCommandType : uint32_t {
    RefreshWindowList = 0,
    AttachTarget,
    DetachTarget,
    PanicHideAndDetach,
    ToggleOverlay,
    ToggleSplit,
    SetSourceAcknowledgedSdr,
    SetExplicitNativeBypass,
    StartForegroundCountdown,
    CancelForegroundCountdown,
    ApplySettings,
    LoadPreset,
    SavePreset,
    RestoreDefaults,
    VerifyTransport,
    EditSetting,
    CaptureScreenshot,
    ResetSessionMax,
    ApplyDisplayStarter,
    StartHdrTarget,
    ResumeFromSdr,
    RetryCurrentTarget,
    RetryHotkeys,
    UndoLastChange,
    MatchEdgeWhite,
    MatchDisplayPeak,
    DragDisplayPeak,
    CycleMask,
    RefreshMasks,
    ToggleMaskOverlay,
    StartLearnHud,
    CancelLearnHud,
    ToggleLearnRegion,
    SaveLearnHud,
    RetryLearnHud
};

enum class PrimaryActionKind : uint32_t {
    StartHdr = 0,
    Switch,
    Retry,
    ResumeSdr,
    RestartHdr
};

struct HostCommand {
    HostCommandType type = HostCommandType::RefreshWindowList;
    HWND targetHwnd = nullptr;
    DWORD targetPid = 0;
    DWORD targetTid = 0;
    bool flag = false;
    bool allowSdrForSmoke = false;
    Settings settings{};
    std::wstring text;
    SettingField field = SettingField::None;
    SettingOp op = SettingOp::Set;
    float value = 0.0f;
    uint64_t attachId = 0;
    uint64_t countdownSeq = 0;
    uint64_t gestureId = 0;     // DragDisplayPeak: one mouse drag
    bool onlyIfActive = false;  // SavePreset: refuse if another preset became active since the click
    uint64_t presetOpToken = 0; // Load / Save: identifies this request in the status snapshot
    int maskStep = 0;                   // CycleMask: -1 or +1 from the latest selection
    uint64_t maskCatalogSerial = 0;     // CycleMask: the list that was on screen
    MaskLeaf expectedMaskLeaf{};        // InvertMask edit / ToggleMaskOverlay / Add to Mask: the file the click was about
    uint64_t expectedMaskContentId = 0; // ToggleMaskOverlay (flag = only turn off) / Add to Mask
    bool expectedMaskInvert = false;    // Add to Mask
    uint64_t learnSession = 0;  // every Learn HUD command: the recording the click was about, for Start the last one
    uint64_t learnIncluded = 0; // SaveLearnHud: the areas that were on screen
    uint32_t learnRegion = 0;   // ToggleLearnRegion
    uint64_t panicEpoch = 0; // stamped on enqueue; commands older than the last Stop/Panic are dropped
};

// A screenshot is bound to the attachment that asked for it; the render thread revalidates
// all of it immediately before any pixel is copied.
struct ScreenshotRequest {
    uint64_t seq = 0;
    uint64_t attachmentId = 0;
    uint64_t generation = 0;
    uint64_t panicEpoch = 0;
    ShotMode mode = ShotMode::After;
    ShotSize sizeMode = ShotSize::Discord;
    bool includeHud = false;
};
constexpr size_t kMaxQueuedShotRequests = 2;

// The cancellation boundary for screenshot pixels. The render thread holds `boundary` while it
// re-checks the request and issues the staging copies; the host holds it while it advances the
// Panic epoch, generation or attachment. A copy therefore either commits before a cancellation
// or never happens.
struct ShotCommitGuard {
    std::mutex* boundary = nullptr;
    const std::atomic<uint64_t>* panicEpoch = nullptr;
    const std::atomic<uint64_t>* generation = nullptr;
    const std::atomic<uint64_t>* attachment = nullptr;
    uint64_t expectedPanicEpoch = 0;
    uint64_t expectedGeneration = 0;
    uint64_t expectedAttachment = 0;
    uint64_t seq = 0;

    bool Current() const { // call with *boundary held
        return panicEpoch && generation && attachment &&
               panicEpoch->load(std::memory_order_acquire) == expectedPanicEpoch &&
               generation->load(std::memory_order_acquire) == expectedGeneration &&
               attachment->load(std::memory_order_acquire) == expectedAttachment;
    }
};

// Shared mailbox for thread-safe immutable settings & command handoff
struct FileIdentity {
    DWORD volSerial = 0;
    DWORD indexHi = 0;
    DWORD indexLo = 0;
    bool valid = false;

    bool Matches(const FileIdentity& o) const noexcept {
        return valid && o.valid && volSerial == o.volSerial &&
               indexHi == o.indexHi && indexLo == o.indexLo;
    }
};

inline FileIdentity CaptureFileIdentity(HANDLE h) noexcept {
    FileIdentity id{};
    if (h == INVALID_HANDLE_VALUE || h == nullptr) return id;
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(h, &info)) {
        id.volSerial = info.dwVolumeSerialNumber;
        id.indexHi = info.nFileIndexHigh;
        id.indexLo = info.nFileIndexLow;
        id.valid = true;
    }
    return id;
}

struct AppSharedState {
    std::mutex mutex;
    Settings settings{};
    uint64_t settingsVersion = 1;
    uint64_t presetBaselineRevision = 0; // under mutex; advances when a preset or bulk change replaces settings or their baseline
    uint64_t generation = 1;
    std::atomic<uint64_t> activeGeneration{1};
    std::atomic<bool> panicFlag{false};
    std::atomic<bool> stopFlag{false};
    std::atomic<bool> hostVisible{false};
    std::atomic<bool> resetAdaptation{false};
    std::atomic<bool> verifyTransportRequest{false};
    std::atomic<uint64_t> renderHeartbeatTicks{0};
    std::atomic<uint64_t> errorCount{0};
    // Test-only fault-injection hooks (always false/0 in production)
    std::atomic<bool> testInjectDeviceLossOnce{false};
    std::atomic<uint32_t> testInjectCreateFailCount{0};
    std::atomic<uint32_t> testInjectDeviceCreateFailCount{0};
    std::atomic<uint32_t> testInjectDeviceCreateDelayMs{0}; // applied on every device rebuild
    std::atomic<uint32_t> testInjectLoopStallMs{0};         // one-shot render loop stall
    std::atomic<uint32_t> testInjectPresentFailCount{0};
    std::atomic<HWND> testForegroundOverride{nullptr};      // replaces GetForegroundWindow()
    std::atomic<uint32_t> testInjectOverRangeFrameOnce{0};  // next rendered raw frame is native-range
    std::atomic<uint32_t> testInjectTearingInvalidCall{0};  // next Present reports tearing INVALID_CALL
    std::wstring testScreenshotDir;                         // under mutex; empty = <exe>\\screenshots
    std::wstring testPresetsDir;                            // under mutex; empty = <exe>\\presets, if allowed below
    bool presetAppFolderIo = false;                         // under mutex; only the normal GUI: may use <exe>\\presets
    std::atomic<float> testReportedPeakNits{0.0f};          // nonzero: every enumeration reports this (<0: unknown)

    // Custom UI mask. Everything here except the atomics is under mutex.
    MaskFrameState maskFrame{};
    MaskRenderResult maskRender{};
    bool enableMaskIo = false;      // no worker, no folder access unless set
    bool maskAppFolderIo = false;   // only the normal GUI: may use <exe>\\masks
    std::wstring testMasksDir;      // private absolute "...\\masks" folder for tests
    uint64_t learnRun = 0;          // nonzero: the render thread samples for this recording
    LearnRenderReport learnRender{};
    std::atomic<uint32_t> testInjectLearnAllocFail{0};
    std::atomic<uint32_t> testLearnCountdownMs{0};     // nonzero: instead of two seconds
    std::atomic<uint32_t> testLearnTimeoutMs{0};       // nonzero: instead of twenty seconds
    std::atomic<uint64_t> testLearnSamples{0};         // samples handed to the analysis
    std::atomic<bool> testLearnResources{false};       // the render thread holds sampling resources
    std::atomic<uint64_t> testHideCalls{0};           // HideOverlayImmediate() calls
    std::atomic<uint64_t> testMaskUploads{0};         // real mask textures created by the render loop
    std::atomic<bool> testMaskProbe{false};           // sample every frame just before Present
    std::atomic<uint32_t> testInjectMaskUploadFail{0};
    struct MaskProbeSample {
        uint64_t presents = 0;   // presented count including this frame
        uint64_t contentId = 0;  // resident content the frame was drawn with; 0 = no mask
        uint64_t revision = 0;
        uint64_t settingsVersion = 0;
        bool leafMatches = true; // resident file is the file selected in the frame's settings
        uint64_t draftId = 0;    // Learn HUD draft drawn instead; 0 = none
        float left[3]{};         // scRGB at 1/4 of the width, middle row
        float right[3]{};        // scRGB at 3/4 of the width, middle row
    };
    MaskProbeSample testMaskProbeSample{};
    uint64_t testMaskStaleCommits = 0; // presented frames whose mask did not belong to their settings

    std::atomic<uint32_t> testInjectSafetyReadFail{0};      // nonzero: safety readbacks fail
    std::atomic<bool> testSuppressTelemetry{false};         // telemetry worker publishes nothing
    std::atomic<bool> testFailOverlayPlacementOnce{false};  // next normal overlay placement fails
    std::atomic<bool> studioInitFailed{false};              // async Studio startup failed
    std::atomic<bool> testInjectStudioWaitFailOnce{false};  // one-shot Studio WAIT_FAILED test hook
    std::atomic<bool> testHiddenStudioOnDisplay2{false};    // keep test Studio hidden 64x32 on Display 2
    std::atomic<bool> testInjectShotAllocFailOnce{false};   // one-shot PollScreenshot alloc failure hook
    std::atomic<bool> testInjectDrainAllocFailOnce{false};  // one-shot DrainAnalysis alloc failure hook
    std::atomic<bool> testSeedBackoffDebt{false};           // one-shot scheduler backoff test seed
    std::atomic<bool> testBackoffSeeded{false};
    std::atomic<bool> testBackoffRebuildDone{false};
    std::atomic<uint32_t> testObservedRecoveryAttempt{0};
    std::atomic<uint64_t> testObservedPresents{0};
    std::atomic<uint64_t> testSeededPresents{0};
    std::atomic<uint64_t> testPresentedCount{0};            // synchronized Present counter for tests
    std::atomic<uint32_t> testLastPrePresentDebt{0};        // recoveryAttempt_ captured before Present
    std::atomic<bool> testFirstPostRebuildLatched{false};   // latches very first pre-Present after rebuild
    std::atomic<uint32_t> testFirstPostRebuildDebt{0};
    std::atomic<uint64_t> testFirstPostRebuildPresents{0};
    // Failures caused by the hooks above are counted here, never in errorCount.
    std::atomic<uint64_t> injectedErrorCount{0};

    std::atomic<uint64_t> panicEpoch{0};
    std::atomic<bool> resetSessionMax{false};
    std::atomic<uint64_t> shotRejectedCount{0};             // queue-full rejections (not errors)
    std::mutex shotCommitMutex;                             // see ShotCommitGuard
    std::atomic<uint64_t> activeAttachId{0};                // 0 while detached
    std::atomic<uint64_t> lastCommittedShotSeq{0};

    // Protected by mutex: unissued screenshot requests and the latched driver positive
    std::deque<ScreenshotRequest> shotRequests;
    uint64_t shotRequestSeq = 0;
    ConflictSnapshot pendingPositive{};
    bool hasPendingPositive = false;
    std::vector<std::wstring> savedShotPaths;    // most recent screenshot files written
    std::vector<FileIdentity> savedShotIdentities; // handle-captured identities parallel to savedShotPaths

    // Protected by mutex: transient screenshot status for the Studio
    std::wstring shotStatus;
    double shotStatusUntilMs = 0.0;
    bool shotStatusIsError = false;

    // Protected by mutex
    std::deque<HostCommand> cmdQueue;
    GeometryCommand latestGeom{};
    RenderTelemetry telemetry{};
    ConflictSnapshot conflict{};
    UiStatusSnapshot uiStatus{};
    std::vector<WindowListEntry> windowList;
    std::vector<std::wstring> presetNames;

    // Events (owned by OverlayHost)
    HANDLE stopEvent = nullptr;
    HANDLE renderCmdEvent = nullptr;
    HANDLE panicEvent = nullptr;
    HANDLE telemetryWakeEvent = nullptr;

    // Main/Host window handle for generation-stamped PostMessage
    std::atomic<HWND> hostHwnd{nullptr};
    std::atomic<HWND> studioHwnd{nullptr};
    std::atomic<HWND> overlayHwnd{nullptr};
    std::atomic<bool> alpha0PrimingMode{false};
    std::atomic<uint64_t> alpha0Gen{0};
};

inline void EnqueueHostCommand(const std::shared_ptr<AppSharedState>& shared, HostCommand cmd) {
    if (!shared) return;
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        cmd.panicEpoch = shared->panicEpoch.load(std::memory_order_acquire);
        shared->cmdQueue.push_back(std::move(cmd));
    }
    HWND host = shared->hostHwnd.load(std::memory_order_acquire);
    if (host && IsWindow(host)) {
        PostMessageW(host, kMsgHostCommand, 0, 0);
    }
}

inline void SetShotStatus(AppSharedState& shared, const wchar_t* text, double holdMs = 8000.0, bool isError = false) noexcept {
    try {
        {
            std::lock_guard<std::mutex> lock(shared.mutex);
            if (text) {
                const size_t len = std::wcslen(text);
                if (shared.shotStatus.capacity() >= len) {
                    shared.shotStatus.assign(text, len); // zero-allocation into pre-reserved buffer
                } else {
                    shared.shotStatus.assign(text);
                }
            } else {
                shared.shotStatus.clear();
            }
            shared.shotStatusUntilMs = QpcNowMs() + holdMs;
            shared.shotStatusIsError = isError;
        }
        HWND studio = shared.studioHwnd.load(std::memory_order_acquire);
        if (studio) PostMessageW(studio, kMsgStudioNotify, 0, 0);
    } catch (...) {
        // Best-effort status text; never throw from teardown or error paths.
        try {
            std::lock_guard<std::mutex> lock(shared.mutex);
            static constexpr const wchar_t kFallback[] = L"Saved screenshot (formatting error)";
            const size_t len = std::wcslen(kFallback);
            if (shared.shotStatus.capacity() >= len) {
                shared.shotStatus.assign(kFallback, len);
            } else {
                shared.shotStatus.clear();
            }
            shared.shotStatusUntilMs = QpcNowMs() + holdMs;
            shared.shotStatusIsError = isError;
        } catch (...) {
        }
    }
}

inline void SetShotStatus(AppSharedState& shared, const std::wstring& text, double holdMs = 8000.0, bool isError = false) noexcept {
    SetShotStatus(shared, text.c_str(), holdMs, isError);
}

} // namespace wgc_itm
