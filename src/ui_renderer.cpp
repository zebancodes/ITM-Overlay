#include "ui_renderer.h"
#include "ui_mask.h"
#include "hud_learner.h"
#include "overlay.h" // LearnFailureText, for the layout check

namespace wgc_itm {

namespace {

constexpr float kOuterPadDip = 10.0f;
constexpr float kHeaderHeightDip = 104.0f;
constexpr float kFooterHeightDip = 52.0f; // title + two wrapped help lines
constexpr float kFooterGapDip = 6.0f;
constexpr float kFooterReservedDip = kFooterHeightDip + kOuterPadDip + kFooterGapDip; // 68 DIPs
constexpr float kScrollbarGutterDip = 12.0f;
constexpr float kThumbPadDip = 2.0f;

const wchar_t* EotfLabel(SourceEotf e) {
    switch (e) {
    case SourceEotf::Gamma24: return L"Gamma 2.4";
    case SourceEotf::Srgb:    return L"sRGB";
    default:                  return L"Gamma 2.2";
    }
}

const wchar_t* CurveLabel(ToneCurve c) {
    switch (c) {
    case ToneCurve::Rational: return L"Classic";
    case ToneCurve::RenoFX:   return L"RenoFX ITM";
    default:                  return L"PQ Quartic";
    }
}

const wchar_t* GamutLabel(GamutTarget g) {
    switch (g) {
    case GamutTarget::Rec709: return L"Standard (sRGB)";
    case GamutTarget::Bt2020: return L"Wide (BT.2020)";
    default:                  return L"Display P3";
    }
}

const wchar_t* PreviewLabel(DebugMode d) {
    switch (d) {
    case DebugMode::Split:   return L"Split SDR/HDR";
    case DebugMode::Heatmap: return L"Nit Heatmap";
    case DebugMode::Gate:    return L"Smoothing Map";
    case DebugMode::Gamut:   return L"Gamut Map";
    case DebugMode::Clip:    return L"Highlight / Clip";
    default:                 return L"Off";
    }
}

const wchar_t* ShotModeLabel(ShotMode m) {
    switch (m) {
    case ShotMode::Pair:       return L"Before + After";
    case ShotMode::SideBySide: return L"Side-by-Side";
    default:                   return L"After HDR";
    }
}

const wchar_t* ShotSizeLabel(ShotSize z) {
    return (z == ShotSize::Lossless) ? L"Lossless (16-bit)" : L"Compact (<10 MB)";
}

const wchar_t* PresLabel(PresentationMode p) {
    return (p == PresentationMode::Synchronized) ? L"Synchronized" : L"Low Latency";
}

const wchar_t* MediaModeLabel(int m) {
    switch (m) {
    case DXGI_FRAME_PRESENTATION_MODE_COMPOSED: return L"DXGI Composed";
    case DXGI_FRAME_PRESENTATION_MODE_OVERLAY:  return L"DXGI Overlay";
    case DXGI_FRAME_PRESENTATION_MODE_NONE:     return L"None";
    default:                                    return L"Unknown";
    }
}

std::wstring FmtFloat(float v, int dec = 2) {
    wchar_t buf[64]{};
    std::swprintf(buf, 64, L"%.*f", dec, static_cast<double>(v));
    return buf;
}

// The reported peak as Basic and Diagnostics both show it. Nonsense reports are kept to five digits.
std::wstring FmtReportedNits(const DisplayPeakReport& report) {
    if (report.kind == PeakReportKind::Unknown) return L"unknown";
    return (report.rawNits > 99999.0f) ? std::wstring(L">99999") : FmtFloat(report.rawNits, 0);
}

// Display only: stored values stay fractions. Shows as many decimals (up to 3) as the value needs.
std::wstring FmtPercent(float fraction, int minDec = 0) {
    std::wstring s = FmtFloat(fraction * 100.0f, 3);
    const size_t keep = s.find(L'.') + 1 + static_cast<size_t>(minDec);
    while (s.size() > keep && s.back() == L'0') s.pop_back();
    if (s.back() == L'.') s.pop_back();
    return s + L"%";
}

bool RectsOverlap(const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
    return a.left < b.right - 0.5f && a.right > b.left + 0.5f &&
           a.top < b.bottom - 0.5f && a.bottom > b.top + 0.5f;
}

std::wstring FormatWindowChoice(const std::vector<WindowListEntry>& windows, size_t idx) {
    if (idx >= windows.size()) return L"Choose a window...";
    const auto& w = windows[idx];
    const wchar_t* badge = w.isHdr ? L"[HDR display] " : L"[SDR display] ";
    std::wstring name;
    if (!w.exeBaseName.empty() && !w.title.empty() && _wcsicmp(w.exeBaseName.c_str(), w.title.c_str()) != 0) {
        name = w.exeBaseName + L" — " + w.title;
    } else if (!w.exeBaseName.empty()) {
        name = w.exeBaseName;
    } else {
        name = w.title;
    }
    return std::wstring(badge) + name;
}

std::wstring FormatFocusLabel(const UiStatusSnapshot& status) {
    if (!status.countdownActive) return L"Focus in 5s";
    int secs = (status.countdownRemainingMs + 999) / 1000;
    secs = std::clamp(secs, 1, 5);
    wchar_t buf[32]{};
    std::swprintf(buf, std::size(buf), L"Cancel (%ds)", secs);
    return buf;
}

std::wstring EffectiveReasonLine(const UiStatusSnapshot& status) {
    if (!status.warningText.empty()) return status.warningText;
    if (status.state == OverlayState::ArmedHidden) return L"Paused — HDR overlay is hidden. Click Resume or press Ctrl+Alt+Shift+O.";
    if (status.state == OverlayState::Priming || status.state == OverlayState::PrimingAlpha0) return L"Starting HDR — validating first frames safely.";
    if (LearnHudBusy(status.learn.state) && status.shotStatus.empty() && status.presetError.empty()) {
        return status.learn.state == LearnHudState::Review ? std::wstring(L"Learn HUD is ready to review in Advanced -> UI & Edges.")
                                                           : L"Learn HUD: " + UiRenderer::LearnStatusLine(status.learn);
    }
    // Below every safety, target, screenshot and preset message.
    if (!status.settings.uiMaskFile.empty() && IsMaskError(status.maskStatus) && !status.maskRefreshing &&
        status.shotStatus.empty() && status.presetError.empty()) {
        return L"UI mask unavailable. Check UI & Edges.";
    }
    return L"SDR sources only. Turn off in-game HDR, Auto HDR, and RTX HDR.";
}

// What Refresh can do about the current problem. Null when there is none.
const wchar_t* MaskRefreshAdvice(MaskStatus s) {
    switch (s) {
    case MaskStatus::Missing:      return L"That PNG is not in the masks folder. Put it back or choose another, then click Refresh. HDR stays on without the mask.";
    case MaskStatus::Folder:       return L"The masks folder next to the app cannot be opened. Check it, then click Refresh. HDR stays on without the mask.";
    case MaskStatus::Unsafe:       return L"Links are not allowed. Copy the real PNG into a plain masks folder, then click Refresh. HDR stays on without the mask.";
    case MaskStatus::TooLarge:     return L"Use a PNG up to 32 MB and 8192 pixels per side, and keep fewer than 4000 files in masks. Then click Refresh.";
    case MaskStatus::NoMemory:     return L"Not enough memory for this PNG. Close other apps or use a smaller PNG, then click Refresh.";
    case MaskStatus::WorkerFailed: return L"The mask reader could not start. Click Refresh to try again. HDR stays on without the mask.";
    case MaskStatus::UploadFailed: return L"The graphics card could not load the mask. Click Refresh to try again. HDR stays on without the mask.";
    case MaskStatus::InvalidPng:
    case MaskStatus::ReadFailed:   return L"Fix or replace the PNG, then click Refresh. HDR stays on without the mask.";
    default:                       return nullptr;
    }
}

bool SameFloat(float a, float b) {
    return std::fabs(a - b) < 1e-4f;
}

} // namespace

int UiRenderer::ActiveStarterIndex(const Settings& s) {
    for (int i = 0; i < 3; ++i) {
        Settings ref = s;
        ref.ApplyDisplayStarter(static_cast<DisplayStarter>(i));
        if (s.toneCurve == ref.toneCurve &&
            s.gamutTarget == ref.gamutTarget &&
            SameFloat(s.saturation, ref.saturation) &&
            s.localHighlights == ref.localHighlights &&
            s.rcas == ref.rcas &&
            s.deband == ref.deband &&
            SameFloat(s.emissiveLift, ref.emissiveLift) &&
            SameFloat(s.highlightSat, ref.highlightSat) &&
            SameFloat(s.specularBlowout, ref.specularBlowout) &&
            s.adaptation == ref.adaptation &&
            (s.adaptation != AdaptationMode::SmoothAsymmetric || SameFloat(s.aplFloor, ref.aplFloor)) &&
            s.marginDimmer == ref.marginDimmer) {
            return i;
        }
    }
    return -1;
}

void UiRenderer::ControlHelpText(UiControlId id, bool enabled, const wchar_t*& outTitle, const wchar_t*& outBody) {
    auto set = [&](const wchar_t* title, const wchar_t* body) { outTitle = title; outBody = body; };
    switch (id) {
    case UiControlId::BtnWindowPrev:
    case UiControlId::BtnWindowNext:
        return set(L"Select Window", L"Step through open windows. [HDR display] means the window is on an HDR screen and can be started. The game itself must be in SDR.");
    case UiControlId::BtnRefresh:
        return set(L"Refresh Windows", L"Look for newly opened windows. Your current selection is kept.");
    case UiControlId::BtnStartHdr:
        return enabled
            ? set(L"Start HDR / Switch / Retry", L"Start HDR on the selected window. The game itself must be in SDR: turn off in-game HDR, Auto HDR, and RTX HDR first.")
            : set(L"Start HDR (Unavailable)", L"Select a window marked [HDR display], or use Focus in 5s.");
    case UiControlId::BtnFocus5s:
        return set(L"Focus in 5s", L"Click, then switch to your SDR game within 5 seconds. Click again while counting down to cancel.");
    case UiControlId::BtnPauseResume:
        return enabled
            ? set(L"Pause / Resume", L"Temporarily hide or show HDR while staying on this window. Shortcut: Ctrl+Alt+Shift+O.")
            : set(L"Pause / Resume (Inactive)", L"Available once HDR is started on a window.");
    case UiControlId::BtnStop:
        return enabled
            ? set(L"Stop", L"Turn HDR off now and release the window. Also cancels the timer and waiting screenshots. Shortcut: Ctrl+Alt+Shift+Backspace.")
            : set(L"Stop (Idle)", L"Nothing is currently running or counting down.");
    case UiControlId::BtnScreenshot:
        return enabled
            ? set(L"Capture Screenshot", L"Save an HDR PNG to the screenshots folder next to the app. Shortcut: Ctrl+Alt+Shift+S.")
            : set(L"Screenshot (Inactive)", L"Needs HDR Active. With one monitor, use Ctrl+Alt+Shift+S in the game. Options can be changed at any time.");
    case UiControlId::BtnShotOptions:
        return enabled
            ? set(L"Screenshot Options", L"Show or hide screenshot mode, size, and whether meters are included. Works even while HDR is stopped.")
            : set(L"Screenshot Options", L"Screenshot settings are shown on this page.");
    case UiControlId::BtnTabBasic:
        return set(L"Basic Controls", L"Everyday settings: display starter, brightness, dimming, sharpening, and quick compare.");
    case UiControlId::BtnTabAdvanced:
        return set(L"Advanced Controls", L"Detailed tone, color, filter, UI mask, and edge settings, plus meters, screenshots, and diagnostics.");
    case UiControlId::BtnSubToneColor:
        return set(L"Tone & Color", L"Gamma, highlight curve, scene dimming, color range, and highlight shaping.");
    case UiControlId::BtnSubFilters:
        return set(L"Filters", L"Sharpening and gradient smoothing.");
    case UiControlId::BtnSubEdgeDimming:
        return set(L"UI & Edges", L"Limit bright UI with a PNG, screen edges, or both.");
    case UiControlId::BtnSubAnalysis:
        return set(L"Analysis", L"Diagnostic views, split position, live HDR meters, and session max reset.");
    case UiControlId::BtnSubDelivery:
        return set(L"Output & Shots", L"Output dithering, frame pacing, and screenshot settings.");
    case UiControlId::BtnSubDiagnostics:
        return set(L"Diagnostics", L"HDR bypass switch, capture path check, shortcut retry, and live status details.");
    case UiControlId::BtnStarterMiniLed:
        return set(L"Mini-LED Starter", L"Dims bright scenes and edges. Resets color and filters. Keeps Peak, Normal White and your UI mask.");
    case UiControlId::BtnStarterOled:
        return set(L"OLED Starter", L"Turns scene and edge dimming off. Resets color and filters. Keeps Peak, Normal White and your UI mask.");
    case UiControlId::BtnStarterReference:
        return set(L"Reference Starter", L"Removes extra color and highlight shaping. Resets filters. Keeps Peak, Normal White and your UI mask.");
    case UiControlId::BtnUndoStarter:
        return enabled
            ? set(L"Undo Last Change", L"Go back to the settings and preset from before your last Starter, Defaults, Load, or Peak Match.")
            : set(L"Undo (Nothing to Undo)", L"Available after a Starter, Defaults, Load, or Peak Match. Saving clears it.");
    case UiControlId::BtnMatchEdgeWhite:
        return enabled
            ? set(L"Match Normal White", L"Copy Normal White into Limit once.")
            : set(L"Match Normal White (Disabled)", L"Turn on Dim Screen Edges or load a PNG in UI & Edges.");
    case UiControlId::BtnMatchDisplayPeak:
        return enabled
            ? set(L"Match Display Peak", L"Copy the peak your display reports to Windows, once. A lower peak also lowers Limit if needed. Check by eye: reports can be generic.")
            : set(L"Match Display Peak (Unavailable)", L"Select a window marked [HDR display] first.");
    case UiControlId::BtnCompareSplit:
        return set(L"Compare SDR / HDR", L"Show SDR on the left and HDR on the right. Shortcut: Ctrl+Alt+Shift+B.");
    case UiControlId::BtnVerifyTransport:
        return enabled
            ? set(L"Check Capture Path", L"Tests that this PC delivers colors to the app accurately. Only needed for troubleshooting.")
            : set(L"Check Capture Path (Stop First)", L"Click Stop before running this check.");
    case UiControlId::BtnRetryHotkeys:
        return set(L"Retry Shortcuts", L"Register the keyboard shortcuts again, including Emergency Stop (Ctrl+Alt+Shift+Backspace).");
    case UiControlId::ChkNativeBypass:
        return set(L"Bypass HDR Conversion", L"Turns this app's HDR conversion off. Use it when the game is already running in its own HDR mode.");
    case UiControlId::SldPaperWhite:
        return set(L"Normal White (nits)", L"Brightness of ordinary white, such as menus and text. 180-220 suits lit rooms; 100-160 suits dark rooms.");
    case UiControlId::SldDisplayPeak:
        return set(L"Peak Brightness (nits)", L"Brightest highlight to send. Capped at a usable reported peak, but never below 400 nits. Lower it if highlights look clipped. Match copies the reported peak.");
    case UiControlId::SldSaturation:
        return set(L"Color Vibrance", L"Overall color strength. 1.00 leaves colors as the game made them; higher is richer, 0 is black and white.");
    case UiControlId::SldEmissiveLift:
        return enabled
            ? set(L"Colored Light Pop", L"Makes strongly colored lights such as fire, neon, and spells brighter. 0 is off. Pale skies and bright skin may lift slightly.")
            : set(L"Colored Light Pop (Disabled)", L"RenoFX ITM already brightens colored lights by itself. Set HDR Highlight Curve to PQ Quartic or Classic to use this.");
    case UiControlId::CmbGamutTarget:
        return set(L"Color Range", L"Limits added color. Display P3 suits most HDR screens; Standard stays within sRGB; Wide is for QD-OLED-class. Most visible with RenoFX ITM, more Vibrance, or Highlight Color Boost.");
    case UiControlId::SldHighlightSat:
        return set(L"Highlight Color Boost", L"Adds color to highlights brighter than Normal White. 0 is off. Try 0.10 if bright effects look pale.");
    case UiControlId::SldSpecularBlowout:
        return set(L"Highlight Softening", L"Fades very bright colored highlights toward white, like film. 0 is off. White highlights are not dimmed.");
    case UiControlId::CmbAdaptation:
        return set(L"Dim Bright Scenes", L"Lowers peak brightness when most of the screen is bright, to ease glare. Usually ON for Mini-LED, OFF for OLED.");
    case UiControlId::SldAplFloor:
        return enabled
            ? set(L"Minimum Peak", L"The lowest peak allowed while Dim Bright Scenes is working. Higher keeps bright scenes brighter.")
            : set(L"Minimum Peak (Disabled)", L"Turn on Dim Bright Scenes to adjust this.");
    case UiControlId::SldReleaseSec:
        return enabled
            ? set(L"Dimming Recovery (s)", L"Seconds to return to full brightness after a bright scene. Raise it if brightness visibly pumps.")
            : set(L"Dimming Recovery (Disabled)", L"Turn on Dim Bright Scenes to adjust this.");
    case UiControlId::CmbSourceEotf:
        return set(L"Source Gamma", L"How the game's picture is decoded. Leave on Gamma 2.2; try sRGB if shadows look crushed. For more contrast, use Target Gamma instead.");
    case UiControlId::SldTargetGamma:
        return set(L"Target Gamma", L"Overall contrast. Leave at 2.20 for most PC games. Higher darkens shadows and midtones; lower lightens them.");
    case UiControlId::CmbToneCurve:
        return set(L"HDR Highlight Curve", L"PQ Quartic (recommended) keeps darker tones and lifts highlights. Classic also brightens upper midtones. RenoFX ITM is punchier: it starts sooner and boosts colored lights.");
    case UiControlId::SldExpansionStart:
        return enabled
            ? set(L"Boost Start", L"Signal level where the HDR boost begins. 0.70 keeps most midtones unchanged; lower brightens more of the picture.")
            : set(L"Boost Start (Disabled)", L"Set HDR Highlight Curve to PQ Quartic to use this.");
    case UiControlId::SldRationalShape:
        return enabled
            ? set(L"Classic Shape", L"Shape of the Classic curve. Lower brightens upper midtones more. Leave at 2.0 unless the picture looks too bright or flat.")
            : set(L"Classic Shape (Disabled)", L"Set HDR Highlight Curve to Classic to use this.");
    case UiControlId::SldRenofxStart:
        return enabled
            ? set(L"RenoFX Start", L"Where the RenoFX ITM boost begins. 0.15 lifts midtones and highlights; raise it to keep more of the picture as the game made it.")
            : set(L"RenoFX Start (Disabled)", L"Set HDR Highlight Curve to RenoFX ITM to use this.");
    case UiControlId::SldRenofxRamp:
        return enabled
            ? set(L"RenoFX Ramp", L"How soon highlights get bright. Higher lifts them earlier; lower saves the boost for the brightest areas. Leave at 1.00.")
            : set(L"RenoFX Ramp (Disabled)", L"Set HDR Highlight Curve to RenoFX ITM to use this.");
    case UiControlId::SldRenofxGamutExp:
        return enabled
            ? set(L"RenoFX Color Boost", L"Extra color RenoFX ITM adds to brightened areas, within Color Range. Brightness stays the same. 0% keeps the game's own color balance.")
            : set(L"RenoFX Color Boost (Disabled)", L"Set HDR Highlight Curve to RenoFX ITM to use this.");
    case UiControlId::ChkRcas:
        return set(L"Smart Sharpening", L"Sharpens fine detail but skips flat skies and very bright edges. Turn OFF if the game already looks oversharpened.");
    case UiControlId::SldRcasAmount:
        return enabled
            ? set(L"Sharpen Strength", L"0.00 is gentle sharpening, not off. To disable sharpening, turn Smart Sharpening OFF.")
            : set(L"Sharpen Strength (Disabled)", L"Turn on Smart Sharpening to adjust this.");
    case UiControlId::ChkDenoise:
        return enabled
            ? set(L"Sharpen Noise Less", L"Sharpens noisy or grainy areas less. Leave ON unless fine texture looks too soft.")
            : set(L"Sharpen Noise Less (Disabled)", L"Turn on Smart Sharpening to use this.");
    case UiControlId::ChkDeband:
        return set(L"Smooth Gradients", L"Removes visible color steps in skies, fog, and shadows. Leave ON unless fine texture looks blurred.");
    case UiControlId::ChkMultiScale:
        return enabled
            ? set(L"Two-Pass Smoothing", L"Runs a fine pass before the wide pass, so both narrow and broad steps are smoothed. Leave ON.")
            : set(L"Two-Pass Smoothing (Disabled)", L"Turn on Smooth Gradients to use this.");
    case UiControlId::SldFineRadius:
        return enabled
            ? set(L"Fine Pass Size (px)", L"Reach of the fine smoothing pass, in pixels. Leave at 10.")
            : set(L"Fine Pass Size (Disabled)", L"Turn on Smooth Gradients and Two-Pass Smoothing to adjust this.");
    case UiControlId::SldWideRadius:
        return enabled
            ? set(L"Wide Pass Size (px)", L"Reach of the wide smoothing pass, in pixels. Raise it if broad steps remain in large skies.")
            : set(L"Wide Pass Size (Disabled)", L"Turn on Smooth Gradients to adjust this.");
    case UiControlId::SldThreshold:
        return enabled
            ? set(L"Smoothing Strength", L"Largest color step to smooth, in 8-bit levels. Higher removes stronger banding but can blur faint detail. Leave at 1.75.")
            : set(L"Smoothing Strength (Disabled)", L"Turn on Smooth Gradients to adjust this.");
    case UiControlId::SldGrainProtect:
        return enabled
            ? set(L"Grain Tolerance", L"How much grain can be smoothed over. Lower protects more film grain and foliage; higher smooths through noisier areas.")
            : set(L"Grain Tolerance (Disabled)", L"Turn on Smooth Gradients to adjust this.");
    case UiControlId::ChkAnimateTaps:
        return enabled
            ? set(L"Animate Pattern", L"Changes the smoothing and dither pattern every frame. Leave OFF; try ON only if you notice a fixed pattern.")
            : set(L"Animate Pattern (Disabled)", L"Turn on Smooth Gradients or Output Dither (10-bit) to use this.");
    case UiControlId::ChkMarginDimmer:
        return set(L"Dim Screen Edges", L"Limit bright borders. A custom mask works with this switch off.");
    case UiControlId::SldMarginWhite:
        return enabled
            ? set(L"Limit (nits)", L"Shared brightness limit for the PNG and screen edges. Dark areas stay unchanged.")
            : set(L"Limit (Disabled)", L"Turn on Dim Screen Edges or load a PNG in UI & Edges.");
    case UiControlId::SldMarginFeather:
        return enabled
            ? set(L"Edge Softness", L"How gradually edge dimming fades out toward the center, as a share of the screen. The fade stays inside each margin.")
            : set(L"Edge Softness (Disabled)", L"Turn on Dim Screen Edges to adjust this.");
    case UiControlId::SldMarginTop:
    case UiControlId::SldMarginBottom:
        return enabled
            ? set(L"Edge Margin", L"How far dimming reaches in from this side, as a share of the picture height. 0% turns this side off.")
            : set(L"Edge Margin (Disabled)", L"Turn on Dim Screen Edges to adjust this.");
    case UiControlId::SldMarginLeft:
    case UiControlId::SldMarginRight:
        return enabled
            ? set(L"Edge Margin", L"How far dimming reaches in from this side, as a share of the picture width. 0% turns this side off.")
            : set(L"Edge Margin (Disabled)", L"Turn on Dim Screen Edges to adjust this.");
    case UiControlId::ChkLocalHighlights:
        return set(L"Smart Local Highlights", L"Holds back large bright areas such as skies and white menus, while small highlights stay bright. Leave OFF unless they feel too strong.");
    case UiControlId::SldLocalHighlightFloor:
        return enabled
            ? set(L"Bright Area Minimum", L"Least HDR boost that large bright areas keep. Lower holds them back more.")
            : set(L"Bright Area Minimum (Disabled)", L"Turn on Smart Local Highlights to adjust this.");
    case UiControlId::ChkOutputDither:
        return set(L"Output Dither (10-bit)", L"Hides faint bands the 10-bit output can add in dark fades. Pure black stays off for OLED. Leave OFF unless you see them.");
    case UiControlId::CmbPreview:
        return set(L"Diagnostic View", L"Colored overlays that explain what the app is doing. They cover the game, so set this to Off for normal play. Ctrl+Alt+Shift+B toggles Split.");
    case UiControlId::SldSplit:
        return enabled
            ? set(L"Split Position", L"Moves the dividing line between SDR (left) and HDR (right).")
            : set(L"Split Position (Disabled)", L"Set Diagnostic View to Split SDR/HDR to adjust this.");
    case UiControlId::CmbPresentation:
        return set(L"Frame Pacing", L"Low Latency shows frames immediately and may tear. Synchronized waits for the display. Leave on Low Latency unless you see tearing.");
    case UiControlId::ChkAnalysis:
        return set(L"Live HDR Meters", L"Shows live brightness and color readouts over the game. Shortcut: Ctrl+Alt+Shift+A.");
    case UiControlId::ChkHudMetrics:
        return enabled
            ? set(L"Brightness Numbers", L"Panel with peak, average, and session-high brightness in nits.")
            : set(L"Brightness Numbers (Disabled)", L"Turn on Live HDR Meters to use this.");
    case UiControlId::ChkHudWave:
        return enabled
            ? set(L"Show Waveform", L"Graph of brightness from the left to the right of the picture. Taller means brighter.")
            : set(L"Show Waveform (Disabled)", L"Turn on Live HDR Meters to use this.");
    case UiControlId::ChkHudCie:
        return enabled
            ? set(L"Color Chart (CIE)", L"Plots the picture's colors against the sRGB, P3, and BT.2020 ranges.")
            : set(L"Color Chart (Disabled)", L"Turn on Live HDR Meters to use this.");
    case UiControlId::BtnResetSessionMax:
        return set(L"Reset Session Max", L"Clears the recorded brightest highlight and brightest full scene for this session.");
    case UiControlId::CmbShotMode:
        return set(L"Shot Mode", L"After HDR saves one image. Before + After saves two files. Side-by-Side saves both in one wide image.");
    case UiControlId::CmbShotSize:
        return set(L"Shot Size", L"Compact stays under 10 MB for easy sharing and may shrink the image. Lossless keeps full resolution.");
    case UiControlId::ChkShotHud:
        return set(L"Include Preview & Meters", L"Off saves HDR dimming without the cyan overlay, diagnostic views or meters.");
    case UiControlId::BtnPresetPrev:
    case UiControlId::BtnPresetNext:
        return set(L"Browse Presets", L"Step through saved presets, then click Load. An asterisk (*) marks unsaved edits on the active preset.");
    case UiControlId::BtnPresetLoad:
        return set(L"Load Preset", L"Replace the current settings with the selected preset. Undo brings your previous settings and preset back.");
    case UiControlId::BtnPresetSave:
        return set(L"Save Active Preset", L"Overwrites the active preset with your current settings, even while browsing another preset.");
    case UiControlId::BtnPresetSaveAs:
        return set(L"Save Preset As", L"Save the current settings under a name you choose. Asks before replacing an existing preset.");
    case UiControlId::BtnRestoreDefaults:
        return set(L"Restore Defaults", L"Reset all settings and clear the UI mask. Saved presets and PNGs stay on disk. Undo restores your settings.");
    case UiControlId::BtnMaskPrev:
        return set(L"Previous Mask", L"Choose a PNG to apply it now. None turns it off.");
    case UiControlId::BtnMaskNext:
        return set(L"Next Mask", L"Choose a PNG to apply it now. None turns it off.");
    case UiControlId::BtnMaskRefresh:
        return set(L"Refresh Masks", L"Read the masks folder next to the app again and reload the selected PNG.");
    case UiControlId::ChkInvertMask:
        return enabled
            ? set(L"Invert Mask", L"Swap black and white. Use this when black marks the UI.")
            : set(L"Invert Mask (Disabled)", L"Choose a PNG first.");
    case UiControlId::ChkMaskOverlay:
        return enabled
            ? set(L"Mask Overlay", L"Cyan shows where the PNG applies. Turn it off to return to your previous view.")
            : set(L"Mask Overlay (Disabled)", L"Load a valid PNG to check alignment.");
    case UiControlId::BtnLearnHud:
        return enabled
            ? set(L"Learn HUD", L"Makes a mask from whatever stays put on screen. Click, go to your game, and look left, right, up and down for about 5 seconds. You check the result before it is saved.")
            : set(L"Learn HUD (Busy)", L"Finish or cancel the current one first.");
    case UiControlId::BtnLearnAdd:
        return enabled
            ? set(L"Add to Mask", L"Learn again and add the result to the current mask. First show what was missing, such as target, raid or bag frames. Areas already covered stay covered.")
            : set(L"Add to Mask (Disabled)", L"Choose or learn a working mask first.");
    case UiControlId::BtnLearnCancel:
        return enabled
            ? set(L"Cancel Learn HUD", L"Stop and go back to the mask you had. Nothing is saved.")
            : set(L"Cancel Learn HUD (Disabled)", L"Saving the mask now. Wait a moment for it to finish.");
    case UiControlId::LearnRegionMap:
        return set(L"Found Areas", L"Cyan areas will be dimmed. Click one to leave it out, such as your character or weapon; click again to bring it back. Keyboard: Left / Right, then Space.");
    case UiControlId::BtnLearnSave:
        return enabled
            ? set(L"Save Mask", L"Save the cyan areas as a new PNG in the masks folder and use it right away. Existing PNGs are never replaced.")
            : set(L"Save Mask (Disabled)", L"Keep at least one area first.");
    case UiControlId::BtnLearnRetry:
        return set(L"Retry", L"Drop this result and record again.");
    default:
        return set(L"Control Studio", L"Pick an SDR game on an [HDR display] and click Start HDR, or click Focus in 5s and switch to it. Ctrl+Alt+Shift plus: O pause, B split, S screenshot, A meters.");
    }
}

void UiRenderer::ResolveHelp(UiControlId id, bool enabled, const UiStatusSnapshot& status, const PeakReadout& peak,
                             std::wstring& outTitle, std::wstring& outBody) {
    const wchar_t* title = nullptr;
    const wchar_t* body = nullptr;
    ControlHelpText(id, enabled, title, body);
    outTitle = title;
    outBody = body;
    if (id == UiControlId::BtnPresetSave) {
        const std::wstring dest = status.presetName.empty() ? L"Default" : status.presetName;
        outTitle = (status.presetDirty ? L"Save Active Preset* (" : L"Save Active Preset (") + dest + L")";
        outBody = L"Overwrites \"" + dest + L"\" with current settings, even while browsing another preset.";
    } else if (id == UiControlId::BtnMatchDisplayPeak && !enabled && peak.hasTarget) {
        switch (peak.report.kind) {
        case PeakReportKind::Unknown:
            outBody = L"This display does not report its peak to Windows. Set Peak Brightness by eye or from the display's specifications.";
            break;
        case PeakReportKind::BelowRange:
            outBody = L"This display reports a peak below 400 nits, the lowest supported here. Set Peak Brightness by eye.";
            break;
        case PeakReportKind::AboveRange:
            outBody = L"This display reports more than 4000 nits, which is usually a placeholder. Set Peak Brightness by eye or from its specifications.";
            break;
        case PeakReportKind::Usable:
            break;
        }
    } else if (id == UiControlId::BtnMaskPrev || id == UiControlId::BtnMaskNext) {
        // The full name is here because the row itself may shorten it.
        if (!status.settings.uiMaskFile.empty()) {
            outBody = MaskLeafText(status.settings.uiMaskFile) + L"\nWhite dims. Choose None to turn off.";
        } else if (!status.maskCatalog || status.maskCatalog->leaves.empty()) {
            outBody = L"Put PNGs in the masks folder next to the app, then click Refresh.";
        }
    } else if (id == UiControlId::BtnMaskRefresh && !status.maskRefreshing) {
        if (const wchar_t* advice = MaskRefreshAdvice(status.maskStatus)) {
            outTitle = L"Refresh Masks (Mask Unavailable)";
            outBody = advice;
        }
    }
    if (!enabled && LearnHudBusy(status.learn.state) &&
        (id == UiControlId::BtnMaskPrev || id == UiControlId::BtnMaskNext || id == UiControlId::ChkInvertMask ||
         id == UiControlId::ChkMaskOverlay)) {
        outBody = L"Finish or cancel Learn HUD first.";
    }
}

bool UiRenderer::SettingControlEnabled(UiControlId id, const Settings& s) {
    switch (id) {
    case UiControlId::ChkDenoise:
    case UiControlId::SldRcasAmount:
        return s.rcas;
    case UiControlId::ChkMultiScale:
    case UiControlId::SldWideRadius:
    case UiControlId::SldThreshold:
    case UiControlId::SldGrainProtect:
        return s.deband;
    case UiControlId::SldFineRadius:
        return s.deband && s.multiScale;
    case UiControlId::ChkAnimateTaps: // one flag animates both the smoothing taps and the output dither
        return s.deband || s.outputDither;
    case UiControlId::BtnMatchEdgeWhite:
    case UiControlId::SldMarginWhite:
    case UiControlId::SldMarginFeather:
    case UiControlId::SldMarginTop:
    case UiControlId::SldMarginBottom:
    case UiControlId::SldMarginLeft:
    case UiControlId::SldMarginRight:
        return s.marginDimmer;
    case UiControlId::SldAplFloor:
    case UiControlId::SldReleaseSec:
        return s.adaptation == AdaptationMode::SmoothAsymmetric;
    case UiControlId::SldExpansionStart:
        return s.toneCurve == ToneCurve::SmoothPQ;
    case UiControlId::SldRationalShape:
        return s.toneCurve == ToneCurve::Rational;
    case UiControlId::SldRenofxStart:
    case UiControlId::SldRenofxRamp:
    case UiControlId::SldRenofxGamutExp:
        return s.toneCurve == ToneCurve::RenoFX;
    case UiControlId::SldEmissiveLift: // RenoFX ITM lifts colored lights by itself
        return s.toneCurve != ToneCurve::RenoFX;
    case UiControlId::SldLocalHighlightFloor:
        return s.localHighlights;
    case UiControlId::SldSplit:
        return s.preview == DebugMode::Split;
    case UiControlId::ChkHudMetrics:
    case UiControlId::ChkHudWave:
    case UiControlId::ChkHudCie:
        return s.analysisOverlay;
    case UiControlId::ChkInvertMask:
        return !s.uiMaskFile.empty();
    default:
        return true;
    }
}

bool UiRenderer::SettingControlEnabled(UiControlId id, const UiStatusSnapshot& status) {
    const Settings& s = status.settings;
    const LearnHudStatus& learn = status.learn;
    const bool learning = LearnHudBusy(learn.state);
    switch (id) {
    case UiControlId::BtnLearnHud:
        return !learning;
    case UiControlId::BtnLearnAdd:
        return !learning && status.maskUsable;
    case UiControlId::BtnLearnCancel:
        return learning && !(learn.state == LearnHudState::Processing && learn.saving);
    case UiControlId::LearnRegionMap:
    case UiControlId::BtnLearnRetry:
        return learn.state == LearnHudState::Review && learn.draft;
    case UiControlId::BtnLearnSave:
        return learn.state == LearnHudState::Review && learn.draft && learn.included != 0;
    case UiControlId::BtnMatchEdgeWhite: // one limit for the borders and the PNG
    case UiControlId::SldMarginWhite:
        return s.marginDimmer || status.maskUsable;
    case UiControlId::BtnMaskPrev:
    case UiControlId::BtnMaskNext:
        return !learning && (!s.uiMaskFile.empty() || (status.maskCatalog && !status.maskCatalog->leaves.empty()));
    case UiControlId::ChkInvertMask:
        return !learning && SettingControlEnabled(id, s);
    case UiControlId::ChkMaskOverlay:
        return !learning && (status.maskUsable || status.maskOverlay); // an active overlay can always be turned off
    case UiControlId::SldSplit:
        return SettingControlEnabled(id, s) && !status.maskOverlay;
    default:
        return SettingControlEnabled(id, s);
    }
}

std::wstring UiRenderer::LearnStatusLine(const LearnHudStatus& learn) {
    wchar_t buf[96]{};
    switch (learn.state) {
    case LearnHudState::Armed:
        return learn.hasTarget ? L"Waiting: click your game window" : L"Waiting: start HDR on your game";
    case LearnHudState::Countdown:
        std::swprintf(buf, std::size(buf), L"Get ready to look around: %u", learn.countdownSec);
        return buf;
    case LearnHudState::Recording:
        std::swprintf(buf, std::size(buf), L"%u%% - %ls", learn.progressPercent,
                      (learn.needX && learn.needY) ? L"look left, right, up, down" : learn.needX ? L"now look left and right"
                                                   : learn.needY ? L"now look up and down" : L"keep looking around");
        return buf;
    case LearnHudState::Processing:
        return learn.saving ? L"Saving the mask\u2026" : L"Finding your HUD\u2026";
    default:
        return {};
    }
}

std::wstring UiRenderer::LearnReviewSummary(const LearnHudStatus& learn) {
    if (!learn.draft) return {};
    uint32_t kept = 0;
    for (size_t i = 0; i < learn.draft->regions.size(); ++i) kept += static_cast<uint32_t>((learn.included >> i) & 1u);
    wchar_t buf[128]{};
    std::swprintf(buf, std::size(buf), L"%u of %zu regions kept \u00B7 %.1f%% screen covered\nClick an area to remove or restore it.", kept,
                  learn.draft->regions.size(), static_cast<double>(learn.coverage) * 100.0);
    return buf;
}

int UiRenderer::LearnRegionAt(const UiControlItem& map, const LearnHudStatus& learn, float xDip, float yDip) {
    const float w = map.rect.right - map.rect.left, h = map.rect.bottom - map.rect.top;
    if (!learn.draft || w <= 0.0f || h <= 0.0f) return -1;
    constexpr float kSlackDip = 5.0f;
    return learn.draft->RegionAt((xDip - map.rect.left) / w, (yDip - map.rect.top) / h,
                                 kSlackDip * static_cast<float>(learn.draft->cellsW) / w);
}

const wchar_t* UiRenderer::MaskStatusNote(const UiStatusSnapshot& status) {
    if (status.maskRefreshing) return L"Refreshing\u2026";
    switch (status.maskStatus) {
    case MaskStatus::Loading:      return L"Loading\u2026";
    case MaskStatus::Missing:      return L"Missing";
    case MaskStatus::Folder:       return L"Folder unavailable";
    case MaskStatus::Unsafe:       return L"Link refused";
    case MaskStatus::TooLarge:     return L"Too large";
    case MaskStatus::InvalidPng:   return L"Invalid PNG";
    case MaskStatus::ReadFailed:   return L"Read failed";
    case MaskStatus::NoMemory:     return L"Low memory";
    case MaskStatus::WorkerFailed: return L"Worker unavailable";
    case MaskStatus::UploadFailed: return L"Upload failed";
    case MaskStatus::None:
    case MaskStatus::Ready:        break;
    }
    if (status.maskCatalog && status.maskCatalog->truncated) return L"First 256 shown";
    if (status.maskStatus == MaskStatus::Ready) return L"Ready";
    return (status.maskCatalog && !status.maskCatalog->leaves.empty()) ? L"Off" : L"Add PNGs to masks";
}

bool UiRenderer::ColorRangeHasNoEffect(const Settings& s) {
    // With no added color, SDR colors stay inside sRGB and every range maps them alike. A Target Gamma
    // below the source exponent can lift bright colors past sRGB, so no claim is made there.
    // RenoFX ITM fits its boost to the chosen range, so there the range sets how bright pure colors get,
    // even with no color boost at all.
    if (s.toneCurve == ToneCurve::RenoFX) return false;
    const float sourceGamma = (s.sourceEotf == SourceEotf::Gamma24) ? 2.4f : 2.2f;
    return s.saturation <= 1.0f && s.highlightSat <= 0.0f && s.targetGamma >= sourceGamma - 1e-4f;
}

PeakReadout UiRenderer::ResolvePeakReadout(const UiStatusSnapshot& status,
                                           const std::vector<WindowListEntry>& windows,
                                           size_t selectedWindowIdx) {
    PeakReadout p{};
    p.effectiveNits = status.settings.displayPeakNits;
    if (status.hasAttachedTarget) {
        p.hasTarget = true;
        p.report = status.attachedPeak;
        const float cap = (status.effectivePeakCap > 0.0f) ? status.effectivePeakCap : p.report.capNits;
        p.effectiveNits = std::min(p.effectiveNits, cap);
    } else if (selectedWindowIdx < windows.size() && windows[selectedWindowIdx].isHdr) {
        const auto& w = windows[selectedWindowIdx];
        p.hasTarget = true;
        p.report = ResolveDisplayPeak(w.hasMaxLuminance, w.rawMaxLuminance);
        p.effectiveNits = std::min(p.effectiveNits, p.report.capNits);
    }
    return p;
}

std::wstring UiRenderer::FormatPeakReadout(const PeakReadout& peak) {
    if (!peak.hasTarget) return L"Display peak: select an [HDR display] window";
    const std::wstring raw = FmtReportedNits(peak.report);
    const std::wstring effective = L" | Effective " + FmtFloat(peak.effectiveNits, 0) + L" nits";
    switch (peak.report.kind) {
    case PeakReportKind::Usable:     return L"Reported " + raw + effective;
    case PeakReportKind::BelowRange: return L"Reported " + raw + L" (too low)" + effective;
    case PeakReportKind::AboveRange: return L"Reported " + raw + L" (not usable)" + effective;
    default:                         return L"Reported peak unknown" + effective;
    }
}

UiControlId UiRenderer::NextFocus(const std::vector<UiControlItem>& items, UiControlId current, int dir) {
    // Disabled controls stay in the order so keyboard users can read why they are unavailable.
    std::vector<UiControlId> focusable;
    for (const auto& it : items) {
        if (it.id != UiControlId::None) focusable.push_back(it.id);
    }
    if (focusable.empty()) return UiControlId::None;
    const auto at = std::find(focusable.begin(), focusable.end(), current);
    if (at == focusable.end()) return (dir < 0) ? focusable.back() : focusable.front();
    const ptrdiff_t n = static_cast<ptrdiff_t>(focusable.size());
    return focusable[static_cast<size_t>(((at - focusable.begin()) + dir + n) % n)];
}

bool UiRenderer::SliderTrackHit(const UiControlItem& it, float xDip) {
    float trL = 0.0f, trR = 0.0f;
    ComputeSliderTrackBounds(it.rect, trL, trR, it.valueSplit, it.id == UiControlId::SldAplFloor);
    constexpr float kThumbReachDip = 7.0f; // the thumb overhangs either end of the track
    return xDip >= trL - kThumbReachDip && xDip <= trR + kThumbReachDip;
}

UiRenderer::~UiRenderer() {
    Shutdown();
}

bool UiRenderer::Init(ID3D11Device* d3dDev, IDXGISwapChain1* swapChain, float dpi) {
    Shutdown();
    currentDpi_ = (dpi > 0.0f) ? dpi : 96.0f;

    D2D1_FACTORY_OPTIONS opts{};
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &opts,
                                 reinterpret_cast<void**>(d2dFactory_.GetAddressOf())))) {
        return false;
    }
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dwFactory_.GetAddressOf())))) {
        return false;
    }

    if (d3dDev && swapChain) {
        ComPtr<IDXGIDevice> dxgiDev;
        if (FAILED(d3dDev->QueryInterface(IID_PPV_ARGS(dxgiDev.GetAddressOf())))) return false;
        if (FAILED(d2dFactory_->CreateDevice(dxgiDev.Get(), d2dDevice_.GetAddressOf()))) return false;
        if (FAILED(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, d2dCtx_.GetAddressOf()))) return false;
        if (!EnsureBrushes()) return false;
        if (!RebuildTarget(swapChain, currentDpi_)) return false;
    }
    return true;
}

bool UiRenderer::EnsureBrushes() {
    if (!d2dCtx_) return false;
    auto mk = [&](uint32_t rgb, float a, ComPtr<ID2D1SolidColorBrush>& b) {
        D2D1_COLOR_F c = D2D1::ColorF(rgb, a);
        return SUCCEEDED(d2dCtx_->CreateSolidColorBrush(c, b.GetAddressOf()));
    };
    return mk(0x10141B, 1.0f, brBg_) &&
           mk(0x171D28, 1.0f, brPanel_) &&
           mk(0x212938, 1.0f, brControl_) &&
           mk(0x2C374C, 1.0f, brControlHover_) &&
           mk(0x36435A, 1.0f, brBorder_) &&
           mk(0x2259AC, 1.0f, brAccent_) && // >= 5.8:1 contrast with #E8EEF7 text
           mk(0xF6C453, 1.0f, brFocus_) &&  // high-contrast keyboard focus ring
           mk(0x382813, 1.0f, brWarnBg_) &&
           mk(0xF6C453, 1.0f, brWarnText_) &&
           mk(0xF28B82, 1.0f, brErrText_) &&
           mk(0xE8EEF7, 1.0f, brText_) &&
           mk(0x9BA8BC, 1.0f, brMuted_) &&
           mk(0x34D399, 1.0f, brOk_) &&
           mk(0x133027, 1.0f, brOkBg_) &&
           mk(0x0D1117, 1.0f, brTrack_) &&
           mk(0x4FD8EB, 1.0f, brLearn_);
}

bool UiRenderer::RebuildTarget(IDXGISwapChain1* swapChain, float dpi) {
    ReleaseTarget();
    if (!d2dCtx_ || !swapChain) return false;
    currentDpi_ = (dpi > 0.0f) ? dpi : 96.0f;

    ComPtr<IDXGISurface> surf;
    if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(surf.GetAddressOf())))) return false;

    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        currentDpi_, currentDpi_);

    if (FAILED(d2dCtx_->CreateBitmapFromDxgiSurface(surf.Get(), &bp, targetBitmap_.GetAddressOf()))) {
        return false;
    }
    d2dCtx_->SetDpi(currentDpi_, currentDpi_);
    d2dCtx_->SetTarget(targetBitmap_.Get());
    return true;
}

void UiRenderer::ReleaseTarget() noexcept {
    if (d2dCtx_) d2dCtx_->SetTarget(nullptr);
    targetBitmap_.Reset();
}

void UiRenderer::Shutdown() noexcept {
    ReleaseTarget();
    brBg_.Reset(); brPanel_.Reset(); brControl_.Reset(); brControlHover_.Reset();
    brBorder_.Reset(); brAccent_.Reset(); brFocus_.Reset();
    brWarnBg_.Reset(); brWarnText_.Reset(); brErrText_.Reset();
    brText_.Reset(); brMuted_.Reset(); brOk_.Reset(); brOkBg_.Reset(); brTrack_.Reset();
    brLearn_.Reset();
    learnDash_.Reset();
    ReleaseLearnBitmaps();
    d2dCtx_.Reset();
    d2dDevice_.Reset();
    dwFactory_.Reset();
    d2dFactory_.Reset();
}

bool UiRenderer::FitText(const std::wstring& text, const wchar_t* family, DWRITE_FONT_WEIGHT weight,
                         float startSz, float minSz, float maxW, float maxH,
                         ComPtr<IDWriteTextLayout>& outLayout, float& outUsedSz,
                         DWRITE_TEXT_METRICS& outMetrics, bool ellipsize) const {
    outLayout.Reset();
    outUsedSz = minSz;
    outMetrics = {};
    if (!dwFactory_ || text.empty() || maxW < 4.0f || maxH < 4.0f) return false;

    for (float sz = startSz; sz >= minSz - 0.01f; sz -= 0.5f) {
        ComPtr<IDWriteTextFormat> fmt;
        if (FAILED(dwFactory_->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                                DWRITE_FONT_STRETCH_NORMAL, sz, L"en-us", fmt.GetAddressOf()))) {
            continue;
        }
        if (ellipsize) {
            ComPtr<IDWriteInlineObject> sign;
            const DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            if (FAILED(fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP)) ||
                FAILED(dwFactory_->CreateEllipsisTrimmingSign(fmt.Get(), sign.GetAddressOf())) ||
                FAILED(fmt->SetTrimming(&trimming, sign.Get()))) {
                continue;
            }
        } else {
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        }
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(dwFactory_->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                                fmt.Get(), maxW, ellipsize ? maxH : std::max(maxH, 600.0f),
                                                layout.GetAddressOf()))) {
            continue;
        }
        DWRITE_TEXT_METRICS tm{};
        if (SUCCEEDED(layout->GetMetrics(&tm))) {
            outLayout = layout;
            outUsedSz = sz;
            outMetrics = tm;
            if (tm.width <= maxW + 1.0f && tm.height <= maxH + 1.0f) {
                return true;
            }
        }
    }
    return false;
}

void UiRenderer::DrawLabel(const std::wstring& text, const D2D1_RECT_F& rect, ID2D1Brush* brush,
                           float startSz, float minSz, DWRITE_FONT_WEIGHT weight,
                           DWRITE_TEXT_ALIGNMENT align, bool ellipsize) {
    if (!d2dCtx_ || !brush || text.empty()) return;
    float w = rect.right - rect.left;
    float h = rect.bottom - rect.top;
    ComPtr<IDWriteTextLayout> layout;
    float usedSz = minSz;
    DWRITE_TEXT_METRICS tm{};
    FitText(text, L"Segoe UI", weight, startSz, minSz, w, h, layout, usedSz, tm, ellipsize);
    if (!layout) return;
    layout->SetTextAlignment(align);
    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    layout->SetMaxHeight(h);
    d2dCtx_->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.Get(), brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

UiRenderer::PrimaryActionInfo UiRenderer::ResolvePrimaryAction(const UiStatusSnapshot& status,
                                                               const std::vector<WindowListEntry>& windows,
                                                               size_t selectedWindowIdx) {
    const bool hasSelection = (selectedWindowIdx < windows.size());
    const bool selectedIsHdr = hasSelection && windows[selectedWindowIdx].isHdr;
    if (status.hasAttachedTarget) {
        if (status.conflictLatched || status.nativeLatch || status.state == OverlayState::Fault ||
            (status.telemetryDropped && status.safetyReadUnresolved)) {
            return { PrimaryActionKind::Retry, L"Retry", true };
        }
        if (status.telemetryDropped) {
            return { PrimaryActionKind::ResumeSdr, L"Resume SDR", true };
        }
        const bool browsingDifferent = hasSelection && status.attachedHwnd != nullptr &&
                                       windows[selectedWindowIdx].hwnd != status.attachedHwnd;
        if (browsingDifferent) {
            return { PrimaryActionKind::Switch, L"Switch", selectedIsHdr };
        }
        return { PrimaryActionKind::RestartHdr, L"Restart HDR", true };
    }
    return { PrimaryActionKind::StartHdr, L"Start HDR", selectedIsHdr };
}

float UiRenderer::SliderLabelSplitFor(float width, float valueSplit) {
    const float w = std::max(1.0f, width);
    const float hi = std::min(0.55f, 175.0f / w);
    const float lo = std::min(0.34f, hi);
    return std::clamp(valueSplit, lo, hi);
}

void UiRenderer::ComputeSliderTrackBounds(const D2D1_RECT_F& rect, float& outTrackL, float& outTrackR,
                                          float valueSplit, bool isAplFloor) {
    const float w = std::max(1.0f, rect.right - rect.left);
    const float split = SliderLabelSplitFor(w, valueSplit);
    const float trL = rect.left + w * split + 6.0f;
    const float valW = isAplFloor ? 88.0f : 56.0f;
    const float maxR = rect.right - valW - 8.0f;
    if (maxR >= trL) {
        outTrackL = trL;
        outTrackR = maxR;
    } else {
        outTrackL = std::max(rect.left, maxR);
        outTrackR = outTrackL;
    }
}

float UiRenderer::SliderLabelSplit(const UiControlItem& it) const {
    return SliderLabelSplitFor(it.rect.right - it.rect.left, it.valueSplit);
}

float UiRenderer::SliderTrackLeft(const UiControlItem& it) const {
    float trL = 0.0f, trR = 0.0f;
    ComputeSliderTrackBounds(it.rect, trL, trR, it.valueSplit, it.id == UiControlId::SldAplFloor);
    return trL;
}

float UiRenderer::SliderTrackRight(const UiControlItem& it) const {
    float trL = 0.0f, trR = 0.0f;
    ComputeSliderTrackBounds(it.rect, trL, trR, it.valueSplit, it.id == UiControlId::SldAplFloor);
    return trR;
}

std::wstring UiRenderer::FormatStatusBody(const UiStatusSnapshot& status, const PeakReadout& peak) {
    const auto& r = status.render;
    const std::wstring reported = peak.hasTarget ? FmtReportedNits(peak.report) : L"none";
    const bool live = !r.outputName.empty();
    const std::wstring output = !live ? std::wstring(L"none active")
        : r.outputName + (r.outputIsHdr ? L" (HDR)" : L" (SDR)") + L"  SDR white " + FmtFloat(r.sdrWhiteNits, 1) + L" nits";
    const std::wstring working = (r.workingPeakNits > 0.0f) ? FmtFloat(r.workingPeakNits, 0) : L"none";
    const double liveAgeMs = (r.lastConsumedQpcMs > 0.0)
        ? std::max(0.0, QpcNowMs() - r.lastConsumedQpcMs)
        : r.lastFrameAgeMs;
    wchar_t sbuf[1408]{};
    std::swprintf(
        sbuf, std::size(sbuf),
        L"DRIVER CHECK: %ls\n"
        L"OUTPUT: %ls\n"
        L"PEAK (nits): requested %.0f  reported %ls  effective %.0f  working %ls\n"
        L"FRAMES: cb=%llu  cons=%llu  sup=%llu  pres=%llu  occl=%llu  p50/p95=%.1f/%.1f ms  age=%.1f ms\n"
        L"GPU: %.2f ms (unpack %.2f / filter %.2f / tone %.2f)  mode=%ls  tear=%d/%d\n"
        L"SAFETY: nativeLatch=%d (ev=%u/%u)  errors=%llu  recov=%u  border=%ls\n"
        L"SHORTCUTS (Ctrl+Alt+Shift): O Pause/Resume | B Split | S Screenshot | A Meters | Backspace Stop",
        status.driverCheckStatus.empty() ? L"Idle" : status.driverCheckStatus.c_str(),
        output.c_str(),
        status.settings.displayPeakNits, reported.c_str(), peak.effectiveNits, working.c_str(),
        r.capturedCallbacks, r.consumedFrames, r.supersededFrames, r.presentedFrames, r.occludedPresents,
        r.arrivalIntervalP50Ms, r.arrivalIntervalP95Ms, liveAgeMs,
        r.gpuTiming.totalMs, r.gpuTiming.unpackMs, r.gpuTiming.filterMs, r.gpuTiming.toneMs,
        MediaModeLabel(r.mediaMode), r.tearingRequested ? 1 : 0, r.tearingActive ? 1 : 0,
        r.nativeBypassLatched ? 1 : 0, r.lastEvidence, r.lastValidPixels, r.errorCount, r.recoveryAttempt,
        r.borderReadbackFalse ? L"Borderless requested" : L"System border possible");
    return sbuf;
}

void UiRenderer::BuildLayout(float widthDip, float heightDip, float scrollY,
                             const UiStatusSnapshot& status,
                             const std::vector<WindowListEntry>& windows,
                             size_t selectedWindowIdx,
                             const std::vector<std::wstring>& presets,
                             size_t selectedPresetIdx,
                             const UiViewState& view,
                             bool strictFitCheck) {
    items_.clear();
    sectionHeaders_.clear();
    rightNotes_.clear();
    starterDescRect_ = {};
    starterDescText_.clear();
    shotDrawerRect_ = {};
    shotPrivacyRect_ = {};
    shotPrivacyText_.clear();
    legendRect_ = {};
    legendText_.clear();
    transportRect_ = {};
    transportText_.clear();
    learnTextRect_ = {};
    learnText_.clear();
    shotStatusRect_ = {};
    shotStatusText_.clear();
    shotStatusIsError_ = status.shotStatusIsError;
    presetErrorRect_ = {};
    presetErrorText_.clear();
    statusRect_ = {};
    statusText_.clear();
    subTabBarRect_ = {};
    scrollTrackRect_ = {};
    scrollThumbRect_ = {};
    hasScrollbar_ = false;
    lastMetrics_ = {};
    lastMetrics_.viewportHeightDip = heightDip;
    layoutView_ = view;

    const float pad = kOuterPadDip;
    const float gap = 6.0f;
    const bool wide = (widthDip >= 760.0f);

    // 1. Fixed-height 3-row Sticky Header (ZERO body jump when warnings appear!)
    headerRect_ = D2D1::RectF(pad, pad, widthDip - pad, pad + kHeaderHeightDip);
    const float hx = headerRect_.left + 8.0f;
    const float hr = headerRect_.right - 8.0f;
    const float rowBtnH = 28.0f;
    const float hy1 = headerRect_.top + 6.0f;
    const float hy2 = hy1 + rowBtnH + 6.0f;
    const float hy3 = hy2 + rowBtnH + 5.0f;

    // Status pill wording & tone
    const bool attached = status.hasAttachedTarget ||
                          (status.state != OverlayState::Detached && !status.attachedLabel.empty());
    const bool canPause = attached;
    const bool canStop = attached || status.countdownActive;
    const bool canScreenshot = CanScreenshotFromStatus(status, attached);

    if (status.state == OverlayState::Visible) {
        statusPillText_ = L"HDR Active";
        statusPillTone_ = 1; // green
    } else if (status.state == OverlayState::Priming || status.state == OverlayState::PrimingAlpha0 || status.state == OverlayState::Recovering) {
        statusPillText_ = L"Starting";
        statusPillTone_ = 2; // blue
    } else if (status.state == OverlayState::ArmedHidden) {
        statusPillText_ = L"Paused";
        statusPillTone_ = 3; // amber
    } else if (status.state == OverlayState::Blocked || status.state == OverlayState::Suspended || status.state == OverlayState::Fault) {
        statusPillText_ = (status.state == OverlayState::Suspended) ? L"Waiting" : L"Blocked";
        statusPillTone_ = 3; // amber
    } else {
        statusPillText_ = L"Stopped";
        statusPillTone_ = 0; // muted
    }

    // Row 1: [Status pill] [Using: <active>] [Pause/Resume] [Stop] [Screenshot][Options v]
    const float shotOptW = 58.0f;
    const float shotW = wide ? 96.0f : 86.0f;
    const float stopW = wide ? 60.0f : 50.0f;
    const float pauseW = wide ? 76.0f : 66.0f;
    const float pillW = wide ? 92.0f : 82.0f;
    float r1Right = hr;
    D2D1_RECT_F rShotOpt{ r1Right - shotOptW, hy1, r1Right, hy1 + rowBtnH }; r1Right = rShotOpt.left - 3.0f;
    D2D1_RECT_F rShot{ r1Right - shotW, hy1, r1Right, hy1 + rowBtnH }; r1Right = rShot.left - gap;
    D2D1_RECT_F rStop{ r1Right - stopW, hy1, r1Right, hy1 + rowBtnH }; r1Right = rStop.left - gap;
    D2D1_RECT_F rPause{ r1Right - pauseW, hy1, r1Right, hy1 + rowBtnH }; r1Right = rPause.left - gap;
    statusPillRect_ = D2D1::RectF(hx, hy1 + 1.0f, hx + pillW, hy1 + rowBtnH - 1.0f);
    activeTargetRect_ = D2D1::RectF(statusPillRect_.right + 8.0f, hy1, std::max(statusPillRect_.right + 20.0f, r1Right), hy1 + rowBtnH);
    activeTargetText_ = attached
        ? (L"Using: " + (status.attachedLabel.empty() ? L"Active window" : status.attachedLabel))
        : L"No active window";

    items_.push_back({ UiControlId::BtnPauseResume, UiControlKind::Button, rPause,
                       status.overlayEnabled ? L"Pause" : L"Resume", L"", 0, 1, 0, 1, canPause, false, false, false, true });
    items_.push_back({ UiControlId::BtnStop, UiControlKind::Button, rStop,
                       L"Stop", L"", 0, 1, 0, 1, canStop, false, false, false, true });
    items_.push_back({ UiControlId::BtnScreenshot, UiControlKind::Button, rShot,
                       L"Screenshot", L"", 0, 1, 0, 1, canScreenshot, false, false, false, true });
    items_.push_back({ UiControlId::BtnShotOptions, UiControlKind::Button, rShotOpt,
                       ShotDrawerVisible(view) ? L"Options ^" : L"Options v", L"", 0, 1, 0, 1,
                       !OnOutputShotsTab(view), ShotDrawerVisible(view), false, false, true });

    // Row 2: [<] [Window | HDR/SDR] [>] [Refresh] [Start HDR / Switch / Retry / Resume SDR] [Focus in 5s]
    const float arrowW = 24.0f;
    const float refW = wide ? 70.0f : 60.0f;
    const float startW = wide ? 104.0f : 86.0f;
    const float focusW = wide ? 106.0f : 90.0f;
    float r2Right = hr;
    D2D1_RECT_F rFocus{ r2Right - focusW, hy2, r2Right, hy2 + rowBtnH }; r2Right = rFocus.left - gap;
    D2D1_RECT_F rStart{ r2Right - startW, hy2, r2Right, hy2 + rowBtnH }; r2Right = rStart.left - gap;
    D2D1_RECT_F rRefresh{ r2Right - refW, hy2, r2Right, hy2 + rowBtnH }; r2Right = rRefresh.left - gap;
    D2D1_RECT_F rWinNext{ r2Right - arrowW, hy2, r2Right, hy2 + rowBtnH }; r2Right = rWinNext.left - 2.0f;
    D2D1_RECT_F rWinPrev{ hx, hy2, hx + arrowW, hy2 + rowBtnH };
    D2D1_RECT_F rWinLbl{ rWinPrev.right + 2.0f, hy2, std::max(rWinPrev.right + 40.0f, r2Right), hy2 + rowBtnH };

    const PrimaryActionInfo primary = ResolvePrimaryAction(status, windows, selectedWindowIdx);
    const wchar_t* startLabel = primary.label;
    const bool startEnabled = primary.enabled;

    items_.push_back({ UiControlId::BtnWindowPrev, UiControlKind::Button, rWinPrev, L"<", L"", 0, 1, 0, 1, !windows.empty(), false, false, false, true });
    items_.push_back({ UiControlId::None, UiControlKind::Button, rWinLbl, FormatWindowChoice(windows, selectedWindowIdx), L"", 0, 1, 0, 1, false, false, false, false, true, 0.6f, true });
    items_.push_back({ UiControlId::BtnWindowNext, UiControlKind::Button, rWinNext, L">", L"", 0, 1, 0, 1, !windows.empty(), false, false, false, true });
    items_.push_back({ UiControlId::BtnRefresh, UiControlKind::Button, rRefresh, L"Refresh", L"", 0, 1, 0, 1, true, false, false, false, true });
    items_.push_back({ UiControlId::BtnStartHdr, UiControlKind::Button, rStart, startLabel, L"", 0, 1, 0, 1, startEnabled, false, startEnabled, false, true });
    items_.push_back({ UiControlId::BtnFocus5s, UiControlKind::Button, rFocus, FormatFocusLabel(status), L"", 0, 1, 0, 1, true, status.countdownActive, false, false, true });

    // Row 3: Fixed-height persistent SDR instruction or calm single-line block reason
    instructionRect_ = D2D1::RectF(hx, hy3, hr, headerRect_.bottom - 5.0f);
    instructionText_ = EffectiveReasonLine(status);
    instructionIsWarn_ = !status.warningText.empty();

    // 2. Page Tabs + Preset Bar (compact single row >= 760, wraps cleanly to 2 rows < 760)
    const float navTop = headerRect_.bottom + 6.0f;
    const float navRowH = 26.0f;
    const float navH = wide ? navRowH : (navRowH * 2.0f + 4.0f);
    navBarRect_ = D2D1::RectF(pad, navTop, widthDip - pad, navTop + navH);

    const float tabBasicW = 68.0f;
    const float tabAdvW = 82.0f;
    items_.push_back({ UiControlId::BtnTabBasic, UiControlKind::Button, D2D1::RectF(pad, navTop, pad + tabBasicW, navTop + navRowH),
                       L"Basic", L"", 0, 1, 0, 1, true, view.page == UiPage::Basic, view.page == UiPage::Basic, false, true });
    items_.push_back({ UiControlId::BtnTabAdvanced, UiControlKind::Button, D2D1::RectF(pad + tabBasicW + 4.0f, navTop, pad + tabBasicW + 4.0f + tabAdvW, navTop + navRowH),
                       L"Advanced", L"", 0, 1, 0, 1, true, view.page == UiPage::Advanced, view.page == UiPage::Advanced, false, true });

    {
        const float pY = wide ? navTop : (navTop + navRowH + 4.0f);
        const float pLeft = wide ? (pad + tabBasicW + 4.0f + tabAdvW + 14.0f) : pad;
        const float pRight = widthDip - pad;
        const float pAw = 22.0f;
        const float pLoadW = wide ? 46.0f : 44.0f;
        const float pSaveW = wide ? 56.0f : 52.0f;
        const float pSaveAsW = wide ? 64.0f : 60.0f;
        const float pDefW = wide ? 66.0f : 62.0f;
        const float pGap = 3.0f;
        float pxR = pRight;
        D2D1_RECT_F rDef{ pxR - pDefW, pY, pxR, pY + navRowH }; pxR = rDef.left - pGap;
        D2D1_RECT_F rSaveAs{ pxR - pSaveAsW, pY, pxR, pY + navRowH }; pxR = rSaveAs.left - pGap;
        D2D1_RECT_F rSave{ pxR - pSaveW, pY, pxR, pY + navRowH }; pxR = rSave.left - pGap;
        D2D1_RECT_F rLoad{ pxR - pLoadW, pY, pxR, pY + navRowH }; pxR = rLoad.left - 6.0f;
        D2D1_RECT_F rPNext{ pxR - pAw, pY, pxR, pY + navRowH }; pxR = rPNext.left - 2.0f;
        D2D1_RECT_F rPPrev{ pLeft, pY, pLeft + pAw, pY + navRowH };
        D2D1_RECT_F rPName{ rPPrev.right + 2.0f, pY, std::max(rPPrev.right + 36.0f, pxR), pY + navRowH };

        std::wstring browsed = (selectedPresetIdx < presets.size()) ? presets[selectedPresetIdx] : status.presetName;
        const bool isActiveBrowsed = (_wcsicmp(browsed.c_str(), status.presetName.c_str()) == 0);
        if (isActiveBrowsed && status.presetDirty) browsed += L" *";

        items_.push_back({ UiControlId::BtnPresetPrev, UiControlKind::Button, rPPrev, L"<", L"", 0, 1, 0, 1, !presets.empty(), false, false, false, true });
        items_.push_back({ UiControlId::None, UiControlKind::Button, rPName, browsed, L"", 0, 1, 0, 1, false, false, false, false, true, 0.6f, true });
        items_.back().ellipsize = true;
        items_.push_back({ UiControlId::BtnPresetNext, UiControlKind::Button, rPNext, L">", L"", 0, 1, 0, 1, !presets.empty(), false, false, false, true });
        items_.push_back({ UiControlId::BtnPresetLoad, UiControlKind::Button, rLoad, L"Load", L"", 0, 1, 0, 1, !presets.empty(), false, false, false, true });
        items_.push_back({ UiControlId::BtnPresetSave, UiControlKind::Button, rSave, status.presetDirty ? L"Save*" : L"Save", L"", 0, 1, 0, 1, true, false, false, false, true });
        items_.push_back({ UiControlId::BtnPresetSaveAs, UiControlKind::Button, rSaveAs, L"Save As", L"", 0, 1, 0, 1, true, false, false, false, true });
        items_.push_back({ UiControlId::BtnRestoreDefaults, UiControlKind::Button, rDef, L"Defaults", L"", 0, 1, 0, 1, true, false, false, false, true });
    }

    bodyClipTop_ = navBarRect_.bottom + 6.0f;
    if (!status.presetError.empty()) {
        presetErrorText_ = L"Preset error: " + status.presetError;
        presetErrorRect_ = D2D1::RectF(pad, bodyClipTop_, widthDip - pad, bodyClipTop_ + 18.0f);
        bodyClipTop_ = presetErrorRect_.bottom + 4.0f;
    }
    footerRect_ = D2D1::RectF(pad, heightDip - pad - kFooterHeightDip, widthDip - pad, heightDip - pad);
    bodyClipBottom_ = footerRect_.top - kFooterGapDip;

    // Build scrollable body (first pass assumes no scrollbar; if overflowing, re-run with gutter reserved)
    auto buildBody = [&](float contentRight, float& outContentEnd) {
        const float bodyX = pad;
        const float fullW = std::max(120.0f, contentRight - bodyX);
        const bool twoCol = (widthDip >= 760.0f);
        const float colGap = 10.0f;
        const float colW = twoCol ? ((fullW - colGap) * 0.5f) : fullW;
        const float rowH = 26.0f;
        const float rowStep = 31.0f;
        const float bodyTop = bodyClipTop_ + 4.0f;
        const Settings& s = status.settings;
        const PeakReadout peak = ResolvePeakReadout(status, windows, selectedWindowIdx);

        auto pushSection = [&](float x, float& y, float w, const wchar_t* title, const wchar_t* rightNote = nullptr) {
            sectionHeaders_.push_back({ title, D2D1::RectF(x, y - scrollY, x + w, y + 18.0f - scrollY) });
            if (rightNote && *rightNote) {
                rightNotes_.push_back({ rightNote, D2D1::RectF(x, y - scrollY, x + w, y + 18.0f - scrollY) });
            }
            y += 20.0f;
        };
        auto pushToggle = [&](float x, float& y, float w, UiControlId id, const wchar_t* label, bool val) {
            const bool en = SettingControlEnabled(id, status);
            items_.push_back({ id, UiControlKind::Toggle, D2D1::RectF(x, y - scrollY, x + w, y + rowH - scrollY), label, val ? L"ON" : L"OFF", 0, 1, val ? 1.0f : 0.0f, 1, en, val, false, false, false, 0.72f });
            y += rowStep;
        };
        auto pushCombo = [&](float x, float& y, float w, UiControlId id, const wchar_t* label, const wchar_t* val, float splitFrac = 0.48f) {
            items_.push_back({ id, UiControlKind::Combo, D2D1::RectF(x, y - scrollY, x + w, y + rowH - scrollY), label, std::wstring(val) + L" v", 0, 1, 0, 1, true, false, false, false, false, splitFrac });
            y += rowStep;
        };
        auto pushSlider = [&](float x, float& y, float w, UiControlId id, const wchar_t* label, float lo, float hi, float cur, float step, const std::wstring& vtxt, float splitFrac = 0.40f) {
            const bool en = SettingControlEnabled(id, status);
            items_.push_back({ id, UiControlKind::Slider, D2D1::RectF(x, y - scrollY, x + w, y + rowH - scrollY), label, vtxt, lo, hi, cur, step, en, false, false, false, false, splitFrac });
            y += rowStep;
        };
        auto pushButton = [&](float x, float& y, float w, UiControlId id, const wchar_t* label, bool en = true, bool accent = false) {
            items_.push_back({ id, UiControlKind::Button, D2D1::RectF(x, y - scrollY, x + w, y + rowH - scrollY), label, L"", 0, 1, 0, 1, en, false, accent, false, false });
            y += rowStep;
        };

        // Sliders with a 54 DIP Match button beside them.
        auto pushMatchSlider = [&](float x, float& y, float w, UiControlId id, const wchar_t* label, float lo, float hi,
                                   float cur, float splitFrac, UiControlId matchId, bool matchEnabled) {
            const float matchW = 54.0f;
            const float sldW = w - matchW - 4.0f;
            const float rowTop = y - scrollY;
            pushSlider(x, y, sldW, id, label, lo, hi, cur, 1.0f, FmtFloat(cur, 0), splitFrac);
            items_.push_back({ matchId, UiControlKind::Button, D2D1::RectF(x + sldW + 4.0f, rowTop, x + w, rowTop + rowH),
                               L"Match", L"", 0, 1, 0, 1, matchEnabled, false, false, false, false });
        };
        // Learn HUD: two buttons, then progress with Cancel, then the picture to review.
        auto learnRows = [&](float x, float& y, float w) {
            const LearnHudStatus& learn = status.learn;
            constexpr float kGap = 4.0f;
            auto place = [&](float left, float width, UiControlId id, const wchar_t* label, bool accent) {
                items_.push_back({ id, UiControlKind::Button, D2D1::RectF(left, y - scrollY, left + width, y + rowH - scrollY), label, L"",
                                   0, 1, 0, 1, SettingControlEnabled(id, status), false, accent, false, false });
            };
            auto text = [&](const std::wstring& t, bool error) {
                float th = 18.0f;
                if (dwFactory_) {
                    ComPtr<IDWriteTextLayout> ly; float used = 11.0f; DWRITE_TEXT_METRICS tm{};
                    FitText(t, L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 11.0f, 10.5f, w, 120.0f, ly, used, tm);
                    th = std::max(th, std::ceil(tm.height) + 2.0f);
                }
                learnText_ = t;
                learnTextIsError_ = error;
                learnTextRect_ = D2D1::RectF(x, y - scrollY, x + w, y + th - scrollY);
                y += th + 5.0f;
            };
            if (learn.state == LearnHudState::Review && learn.draft) {
                const LearnHudDraft& d = *learn.draft;
                text(learn.message.empty() ? LearnReviewSummary(learn) : learn.message, !learn.message.empty());
                // As large as the column allows, but never taller than what can be seen at once.
                const float aspect = static_cast<float>(std::max(1u, d.srcW)) / static_cast<float>(std::max(1u, d.srcH));
                const float maxH = std::clamp(bodyClipBottom_ - bodyClipTop_ - 12.0f, 80.0f, 320.0f);
                const float mapW = std::max(24.0f, std::min(w, maxH * aspect));
                const float mapH = std::max(24.0f, mapW / aspect);
                items_.push_back({ UiControlId::LearnRegionMap, UiControlKind::RegionMap, D2D1::RectF(x, y - scrollY, x + mapW, y + mapH - scrollY),
                                   L"", L"", 0, 1, 0, 1, SettingControlEnabled(UiControlId::LearnRegionMap, status), false, false, false, false });
                y += mapH + 5.0f;
                const float third = (w - 2.0f * kGap) / 3.0f;
                const bool canSave = SettingControlEnabled(UiControlId::BtnLearnSave, status);
                place(x, third, UiControlId::BtnLearnSave, L"Save Mask", canSave);
                place(x + third + kGap, third, UiControlId::BtnLearnRetry, L"Retry", false);
                place(x + 2.0f * (third + kGap), third, UiControlId::BtnLearnCancel, L"Cancel", false);
                y += rowStep;
            } else if (LearnHudBusy(learn.state)) {
                constexpr float kCancelW = 92.0f;
                items_.push_back({ UiControlId::None, UiControlKind::Button, D2D1::RectF(x, y - scrollY, x + w - kCancelW - kGap, y + rowH - scrollY),
                                   LearnStatusLine(learn), L"", 0, 1, 0, 1, false, false, false, false, false });
                place(x + w - kCancelW, kCancelW, UiControlId::BtnLearnCancel, L"Cancel Learn", false);
                y += rowStep;
            } else {
                const float half = (w - kGap) * 0.5f;
                place(x, half, UiControlId::BtnLearnHud, L"Learn HUD", false);
                place(x + half + kGap, half, UiControlId::BtnLearnAdd, L"Add to Mask", false);
                y += rowStep;
                if (!learn.message.empty()) text(learn.message, true);
            }
        };
        // Rows shown on both Basic and an Advanced sub-tab (never on the same page).
        auto rowDimEdges = [&](float x, float& y, float w) {
            pushToggle(x, y, w, UiControlId::ChkMarginDimmer, L"Dim Screen Edges", s.marginDimmer);
        };
        auto rowEdgeLimit = [&](float x, float& y, float w) {
            pushMatchSlider(x, y, w, UiControlId::SldMarginWhite, L"Limit (nits)", 80.0f,
                            std::max(s.displayPeakNits, s.paperWhiteNits), s.marginWhiteNits, 0.38f,
                            UiControlId::BtnMatchEdgeWhite, SettingControlEnabled(UiControlId::BtnMatchEdgeWhite, status));
        };
        auto rowDimScenes = [&](float x, float& y, float w) {
            pushToggle(x, y, w, UiControlId::CmbAdaptation, L"Dim Bright Scenes", s.adaptation == AdaptationMode::SmoothAsymmetric);
        };
        auto rowMinPeak = [&](float x, float& y, float w) {
            wchar_t buf[48]{};
            std::swprintf(buf, std::size(buf), L"%.0f%% (%.0f nits)", s.aplFloor * 100.0f,
                          std::max(s.paperWhiteNits, s.aplFloor * peak.effectiveNits));
            pushSlider(x, y, w, UiControlId::SldAplFloor, L"Minimum Peak", 0.20f, 0.85f, s.aplFloor, 0.01f, buf, 0.36f);
        };
        auto rowSharpening = [&](float x, float& y, float w) {
            pushToggle(x, y, w, UiControlId::ChkRcas, L"Smart Sharpening", s.rcas);
        };
        auto rowSharpenStrength = [&](float x, float& y, float w) {
            pushSlider(x, y, w, UiControlId::SldRcasAmount, L"Sharpen Strength", 0.0f, 1.0f, s.rcasAmount, 0.05f, FmtFloat(s.rcasAmount, 2));
        };
        auto rowSmoothGradients = [&](float x, float& y, float w) {
            pushToggle(x, y, w, UiControlId::ChkDeband, L"Smooth Gradients", s.deband);
        };
        auto shotRows = [&](float x, float& y, float w) {
            pushCombo(x, y, w, UiControlId::CmbShotMode, L"Shot Mode", ShotModeLabel(s.shotMode), 0.34f);
            pushCombo(x, y, w, UiControlId::CmbShotSize, L"Shot Size", ShotSizeLabel(s.shotSize), 0.34f);
            pushToggle(x, y, w, UiControlId::ChkShotHud, L"Include Preview & Meters", s.shotIncludeHud);
        };
        auto shotPrivacyNote = [&](float x, float& y, float w) {
            shotPrivacyText_ = L"Saves locally to screenshots\\. Check captures before sharing.";
            float h = 16.0f;
            if (dwFactory_) {
                ComPtr<IDWriteTextLayout> ly; float used = 10.5f; DWRITE_TEXT_METRICS tm{};
                FitText(shotPrivacyText_, L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 10.5f, 9.5f, w, 60.0f, ly, used, tm);
                h = std::max(h, std::ceil(tm.height) + 2.0f);
            }
            shotPrivacyRect_ = D2D1::RectF(x, y - scrollY, x + w, y + h - scrollY);
            y += h + 4.0f;
        };

        float y = bodyTop;

        // Optional collapsible Screenshot Options drawer (toggled from Header [Options])
        if (ShotDrawerVisible(view)) {
            const float dPad = 8.0f;
            const float dTop = y;
            float dy = y + dPad;
            const float dw = fullW - 2.0f * dPad;
            const float dx = bodyX + dPad;
            if (twoCol) {
                const float triW = (dw - 2.0f * 8.0f) / 3.0f;
                items_.push_back({ UiControlId::CmbShotMode, UiControlKind::Combo, D2D1::RectF(dx, dy - scrollY, dx + triW, dy + rowH - scrollY),
                                   L"Shot Mode", std::wstring(ShotModeLabel(s.shotMode)) + L" v", 0, 1, 0, 1, true, false, false, false, false, 0.38f });
                items_.push_back({ UiControlId::CmbShotSize, UiControlKind::Combo, D2D1::RectF(dx + triW + 8.0f, dy - scrollY, dx + 2.0f * triW + 8.0f, dy + rowH - scrollY),
                                   L"Shot Size", std::wstring(ShotSizeLabel(s.shotSize)) + L" v", 0, 1, 0, 1, true, false, false, false, false, 0.36f });
                items_.push_back({ UiControlId::ChkShotHud, UiControlKind::Toggle, D2D1::RectF(dx + 2.0f * (triW + 8.0f), dy - scrollY, dx + dw, dy + rowH - scrollY),
                                   L"Include Preview & Meters", s.shotIncludeHud ? L"ON" : L"OFF", 0, 1, s.shotIncludeHud ? 1.0f : 0.0f, 1, true, s.shotIncludeHud, false, false, false, 0.74f });
                dy += rowStep;
            } else {
                shotRows(dx, dy, dw);
            }
            if (!status.shotStatus.empty()) {
                shotStatusText_ = status.shotStatus;
                shotStatusRect_ = D2D1::RectF(dx, dy - scrollY, dx + dw, dy + 18.0f - scrollY);
                dy += 20.0f;
            }
            shotPrivacyNote(dx, dy, dw);
            shotDrawerRect_ = D2D1::RectF(bodyX, dTop - scrollY, bodyX + fullW, dy + 2.0f - scrollY);
            y = dy + 8.0f;
        } else if (!status.shotStatus.empty()) {
            // Compact color-coded shot status visible on every page that is not showing the drawer.
            shotStatusText_ = status.shotStatus;
            shotStatusRect_ = D2D1::RectF(bodyX, y - scrollY, bodyX + fullW, y + 18.0f - scrollY);
            y += 22.0f;
        }

        if (view.page == UiPage::Basic) {
            // Display Starter bar + 1-line summary
            const int activeStarter = ActiveStarterIndex(s);
            const float undoW = 64.0f;
            const float sbGap = 6.0f;
            const float sLabelW = twoCol ? 106.0f : 0.0f;
            const float sRowW = fullW - undoW - sbGap - (twoCol ? (sLabelW + sbGap) : 0.0f);
            const float sbw = (sRowW - 2.0f * sbGap) / 3.0f;
            float sx = bodyX;
            if (twoCol) {
                sectionHeaders_.push_back({ L"DISPLAY STARTER", D2D1::RectF(sx, y - scrollY, sx + sLabelW, y + rowH - scrollY) });
                sx += sLabelW + sbGap;
            }
            items_.push_back({ UiControlId::BtnStarterMiniLed, UiControlKind::Button, D2D1::RectF(sx, y - scrollY, sx + sbw, y + rowH - scrollY),
                               L"Mini-LED", L"", 0, 1, 0, 1, true, activeStarter == 0, activeStarter == 0, false, false });
            items_.push_back({ UiControlId::BtnStarterOled, UiControlKind::Button, D2D1::RectF(sx + sbw + sbGap, y - scrollY, sx + 2.0f * sbw + sbGap, y + rowH - scrollY),
                               L"OLED", L"", 0, 1, 0, 1, true, activeStarter == 1, activeStarter == 1, false, false });
            items_.push_back({ UiControlId::BtnStarterReference, UiControlKind::Button, D2D1::RectF(sx + 2.0f * (sbw + sbGap), y - scrollY, sx + sRowW, y + rowH - scrollY),
                               L"Reference", L"", 0, 1, 0, 1, true, activeStarter == 2, activeStarter == 2, false, false });
            items_.push_back({ UiControlId::BtnUndoStarter, UiControlKind::Button, D2D1::RectF(bodyX + fullW - undoW, y - scrollY, bodyX + fullW, y + rowH - scrollY),
                               L"Undo", L"", 0, 1, 0, 1, view.hasUndo, false, false, false, false });
            y += rowStep;

            starterDescText_ =
                (activeStarter == 0) ? L"Mini-LED dims bright scenes and edges. Keeps Peak, Normal White and UI mask." :
                (activeStarter == 1) ? L"OLED turns scene and edge dimming off. Keeps Peak, Normal White and UI mask." :
                (activeStarter == 2) ? L"Reference removes extra color and highlight shaping. Keeps Peak, Normal White and UI mask." :
                                       L"No starter selected. Pick one matching your display.";
            starterDescRect_ = D2D1::RectF(bodyX, y - scrollY, bodyX + fullW, y + 18.0f - scrollY);
            y += 26.0f;

            // Two balanced columns >= 760
            const float xL = bodyX;
            float yL = y;
            const float xR = twoCol ? (bodyX + colW + colGap) : bodyX;
            float yR = y;

            pushSection(xL, yL, colW, L"BRIGHTNESS", FormatPeakReadout(peak).c_str());
            pushSlider(xL, yL, colW, UiControlId::SldPaperWhite, L"Normal White (nits)", 80.0f, 350.0f, s.paperWhiteNits, 1.0f, FmtFloat(s.paperWhiteNits, 0));
            pushMatchSlider(xL, yL, colW, UiControlId::SldDisplayPeak, L"Peak Brightness (nits)", 400.0f, 4000.0f,
                            s.displayPeakNits, 0.42f, UiControlId::BtnMatchDisplayPeak, peak.CanMatch());
            rowDimScenes(xL, yL, colW);
            rowMinPeak(xL, yL, colW);
            rowDimEdges(xL, yL, colW);
            rowEdgeLimit(xL, yL, colW);

            if (!twoCol) yR = yL + 8.0f;
            pushSection(xR, yR, colW, L"PICTURE & COMPARE");
            pushSlider(xR, yR, colW, UiControlId::SldSaturation, L"Color Vibrance", 0.0f, 1.5f, s.saturation, 0.01f, FmtFloat(s.saturation, 2));
            rowSharpening(xR, yR, colW);
            rowSharpenStrength(xR, yR, colW);
            rowSmoothGradients(xR, yR, colW);
            pushToggle(xR, yR, colW, UiControlId::BtnCompareSplit, L"Compare SDR / HDR",
                       s.preview == DebugMode::Split && !status.maskOverlay);

            y = std::max(yL, yR) + 6.0f;
            outContentEnd = y + 6.0f;
        } else {
            // Advanced Tab: 6 clean sub-tabs (1 row >= 760, 2x3 compact grid < 760)
            static constexpr const wchar_t* kSubLabels[kAdvancedSubTabCount] = {
                L"Tone & Color", L"Filters", L"UI & Edges", L"Analysis", L"Output & Shots", L"Diagnostics"
            };
            static constexpr UiControlId kSubIds[kAdvancedSubTabCount] = {
                UiControlId::BtnSubToneColor, UiControlId::BtnSubFilters, UiControlId::BtnSubEdgeDimming,
                UiControlId::BtnSubAnalysis, UiControlId::BtnSubDelivery, UiControlId::BtnSubDiagnostics
            };
            const float stH = 26.0f;
            const float stGap = 4.0f;
            if (twoCol) {
                const float stW = (fullW - 5.0f * stGap) / 6.0f;
                for (uint32_t i = 0; i < kAdvancedSubTabCount; ++i) {
                    const bool active = (static_cast<uint32_t>(view.advTab) == i);
                    const float x = bodyX + i * (stW + stGap);
                    items_.push_back({ kSubIds[i], UiControlKind::Button, D2D1::RectF(x, y - scrollY, x + stW, y + stH - scrollY),
                                       kSubLabels[i], L"", 0, 1, 0, 1, true, active, active, false, false });
                }
                subTabBarRect_ = D2D1::RectF(bodyX, y - scrollY, bodyX + fullW, y + stH - scrollY);
                y += stH + 10.0f;
            } else {
                const float stW = (fullW - 2.0f * stGap) / 3.0f;
                for (uint32_t i = 0; i < kAdvancedSubTabCount; ++i) {
                    const uint32_t row = i / 3u;
                    const uint32_t col = i % 3u;
                    const bool active = (static_cast<uint32_t>(view.advTab) == i);
                    const float x = bodyX + col * (stW + stGap);
                    const float ry = y + row * (stH + 4.0f);
                    items_.push_back({ kSubIds[i], UiControlKind::Button, D2D1::RectF(x, ry - scrollY, x + stW, ry + stH - scrollY),
                                       kSubLabels[i], L"", 0, 1, 0, 1, true, active, active, false, false });
                }
                subTabBarRect_ = D2D1::RectF(bodyX, y - scrollY, bodyX + fullW, y + stH * 2.0f + 4.0f - scrollY);
                y += stH * 2.0f + 14.0f;
            }

            const float xL = bodyX;
            float yL = y;
            const float xR = twoCol ? (bodyX + colW + colGap) : bodyX;
            float yR = y;

            switch (view.advTab) {
            case AdvancedSubTab::ToneColor:
                pushSection(xL, yL, colW, L"CURVE & GAMMA");
                pushCombo(xL, yL, colW, UiControlId::CmbSourceEotf, L"Source Gamma", EotfLabel(s.sourceEotf), 0.50f);
                pushSlider(xL, yL, colW, UiControlId::SldTargetGamma, L"Target Gamma", 2.0f, 2.6f, s.targetGamma, 0.05f, FmtFloat(s.targetGamma, 2));
                pushCombo(xL, yL, colW, UiControlId::CmbToneCurve, L"HDR Highlight Curve", CurveLabel(s.toneCurve), 0.50f);
                pushSlider(xL, yL, colW, UiControlId::SldExpansionStart, L"Boost Start", 0.20f, 0.90f, s.expansionStart, 0.01f, FmtFloat(s.expansionStart, 2));
                pushSlider(xL, yL, colW, UiControlId::SldRationalShape, L"Classic Shape", 1.3f, 4.0f, s.rationalShape, 0.1f, FmtFloat(s.rationalShape, 1));
                pushSlider(xL, yL, colW, UiControlId::SldRenofxStart, L"RenoFX Start", 0.05f, 0.60f, s.renofxStart, 0.01f, FmtFloat(s.renofxStart, 2));
                pushSlider(xL, yL, colW, UiControlId::SldRenofxRamp, L"RenoFX Ramp", 0.25f, 4.0f, s.renofxRamp, 0.05f, FmtFloat(s.renofxRamp, 2));
                rowDimScenes(xL, yL, colW);
                rowMinPeak(xL, yL, colW);
                pushSlider(xL, yL, colW, UiControlId::SldReleaseSec, L"Dimming Recovery (s)", 0.05f, 5.0f, s.releaseSeconds, 0.05f, FmtFloat(s.releaseSeconds, 2));

                if (!twoCol) yR = yL + 8.0f;
                pushSection(xR, yR, colW, L"COLOR & HIGHLIGHTS",
                            ColorRangeHasNoEffect(s) ? L"Color Range: No effect at current settings" : nullptr);
                pushCombo(xR, yR, colW, UiControlId::CmbGamutTarget, L"Color Range", GamutLabel(s.gamutTarget), 0.44f);
                pushSlider(xR, yR, colW, UiControlId::SldEmissiveLift, L"Colored Light Pop", 0.0f, 0.35f, s.emissiveLift, 0.01f, FmtFloat(s.emissiveLift, 2));
                pushSlider(xR, yR, colW, UiControlId::SldRenofxGamutExp, L"RenoFX Color Boost", 0.0f, 1.0f, s.renofxGamutExp, 0.05f, FmtPercent(s.renofxGamutExp));
                pushSlider(xR, yR, colW, UiControlId::SldHighlightSat, L"Highlight Color Boost", 0.0f, 0.40f, s.highlightSat, 0.01f, FmtFloat(s.highlightSat, 2));
                pushSlider(xR, yR, colW, UiControlId::SldSpecularBlowout, L"Highlight Softening", 0.0f, 1.0f, s.specularBlowout, 0.01f, FmtFloat(s.specularBlowout, 2));
                pushToggle(xR, yR, colW, UiControlId::ChkLocalHighlights, L"Smart Local Highlights", s.localHighlights);
                pushSlider(xR, yR, colW, UiControlId::SldLocalHighlightFloor, L"Bright Area Minimum", 0.15f, 0.85f, s.localHighlightFloor, 0.01f, FmtPercent(s.localHighlightFloor));
                y = std::max(yL, yR) + 6.0f;
                break;

            // Each on/off switch comes before the controls it enables, so Tab always reaches it first.
            case AdvancedSubTab::Filters:
                pushSection(xL, yL, colW, L"SHARPENING");
                rowSharpening(xL, yL, colW);
                rowSharpenStrength(xL, yL, colW);
                pushToggle(xL, yL, colW, UiControlId::ChkDenoise, L"Sharpen Noise Less", s.denoise);
                if (!twoCol) yR = yL + 8.0f;
                pushSection(xR, yR, colW, L"SMOOTH GRADIENTS");
                rowSmoothGradients(xR, yR, colW);
                pushSlider(xR, yR, colW, UiControlId::SldThreshold, L"Smoothing Strength", 0.5f, 6.0f, s.threshold, 0.25f, FmtFloat(s.threshold, 2));
                pushSlider(xR, yR, colW, UiControlId::SldGrainProtect, L"Grain Tolerance", 0.25f, 6.0f, s.grainProtect, 0.25f, FmtFloat(s.grainProtect, 2));
                pushToggle(xR, yR, colW, UiControlId::ChkMultiScale, L"Two-Pass Smoothing", s.multiScale);
                pushSlider(xR, yR, colW, UiControlId::SldFineRadius, L"Fine Pass Size (px)", 2.0f, 64.0f, s.fineRadius, 1.0f, FmtFloat(s.fineRadius, 0));
                pushSlider(xR, yR, colW, UiControlId::SldWideRadius, L"Wide Pass Size (px)", 4.0f, 128.0f, s.wideRadius, 1.0f, FmtFloat(s.wideRadius, 0));
                pushToggle(xR, yR, colW, UiControlId::ChkAnimateTaps, L"Animate Pattern", s.animateTaps);
                y = std::max(yL, yR) + 6.0f;
                break;

            case AdvancedSubTab::EdgeDimming:
                pushSection(xL, yL, colW, L"CUSTOM UI MASK", MaskStatusNote(status));
                {
                    // [<] [file or None] [>] [Refresh]
                    const float mTop = yL - scrollY;
                    const float mGap = 4.0f, mArrowW = 28.0f, mRefreshW = 72.0f;
                    const float nameL = xL + mArrowW + mGap;
                    const float nameR = nameL + colW - 140.0f;
                    const bool canCycle = SettingControlEnabled(UiControlId::BtnMaskPrev, status);
                    items_.push_back({ UiControlId::BtnMaskPrev, UiControlKind::Button, D2D1::RectF(xL, mTop, xL + mArrowW, mTop + rowH),
                                       L"<", L"", 0, 1, 0, 1, canCycle, false, false, false, false });
                    items_.push_back({ UiControlId::None, UiControlKind::Button, D2D1::RectF(nameL, mTop, nameR, mTop + rowH),
                                       s.uiMaskFile.empty() ? std::wstring(L"None") : MaskLeafText(s.uiMaskFile), L"", 0, 1, 0, 1,
                                       false, false, false, false, false, 0.6f, true });
                    items_.push_back({ UiControlId::BtnMaskNext, UiControlKind::Button, D2D1::RectF(nameR + mGap, mTop, nameR + mGap + mArrowW, mTop + rowH),
                                       L">", L"", 0, 1, 0, 1, canCycle, false, false, false, false });
                    items_.push_back({ UiControlId::BtnMaskRefresh, UiControlKind::Button, D2D1::RectF(xL + colW - mRefreshW, mTop, xL + colW, mTop + rowH),
                                       L"Refresh", L"", 0, 1, 0, 1, true, false, false, false, false });
                    yL += rowStep;
                }
                learnRows(xL, yL, colW);
                pushToggle(xL, yL, colW, UiControlId::ChkInvertMask, L"Invert Mask", s.invertMask);
                pushToggle(xL, yL, colW, UiControlId::ChkMaskOverlay, L"Mask Overlay", status.maskOverlay);
                rowDimEdges(xL, yL, colW);
                rowEdgeLimit(xL, yL, colW);
                if (!twoCol) yR = yL + 8.0f;
                pushSection(xR, yR, colW, L"EDGE SIZES");
                pushSlider(xR, yR, colW, UiControlId::SldMarginFeather, L"Edge Softness", 0.005f, 0.20f, s.marginFeather, 0.005f, FmtPercent(s.marginFeather, 1));
                pushSlider(xR, yR, colW, UiControlId::SldMarginTop, L"Top Margin", 0.0f, 0.5f, s.top, 0.01f, FmtPercent(s.top));
                pushSlider(xR, yR, colW, UiControlId::SldMarginBottom, L"Bottom Margin", 0.0f, 0.5f, s.bottom, 0.01f, FmtPercent(s.bottom));
                pushSlider(xR, yR, colW, UiControlId::SldMarginLeft, L"Left Margin", 0.0f, 0.5f, s.left, 0.01f, FmtPercent(s.left));
                pushSlider(xR, yR, colW, UiControlId::SldMarginRight, L"Right Margin", 0.0f, 0.5f, s.right, 0.01f, FmtPercent(s.right));
                y = std::max(yL, yR) + 6.0f;
                break;

            case AdvancedSubTab::Analysis:
                pushSection(xL, yL, colW, L"DIAGNOSTIC VIEW");
                pushCombo(xL, yL, colW, UiControlId::CmbPreview, L"Diagnostic View",
                          status.maskOverlay ? L"Mask Overlay" : PreviewLabel(s.preview), 0.44f);
                pushSlider(xL, yL, colW, UiControlId::SldSplit, L"Split Position", 0.0f, 1.0f, s.split, 0.01f, FmtPercent(s.split));
                if (status.maskOverlay) {
                    legendText_ = L"Cyan marks the selected PNG. Change view to leave Mask Overlay.";
                } else switch (s.preview) {
                case DebugMode::Heatmap: legendText_ = L"Heatmap (nits): <1 dark | 1-10 blue | 10-100 cyan | 100-Normal White green | Normal White-400 yellow | 400-1000 orange | >1000 red | peak magenta"; break;
                case DebugMode::Gate:    legendText_ = L"Smoothing Map: black = detail protected | white = smoothing allowed"; break;
                case DebugMode::Split:   legendText_ = L"Split: left = SDR at Normal White | right = HDR output"; break;
                case DebugMode::Gamut:   legendText_ = L"Gamut: gray = Rec.709 | green = P3 | orange = BT.2020 | magenta = beyond BT.2020"; break;
                case DebugMode::Clip:    legendText_ = L"Clip: gray up to Normal White | yellow to 1000 nits | red above 1000 | magenta at 99% of peak or more"; break;
                default: break;
                }
                if (!legendText_.empty()) {
                    float lh = 30.0f;
                    if (dwFactory_) {
                        ComPtr<IDWriteTextLayout> ly; float used = 11.0f; DWRITE_TEXT_METRICS tm{};
                        FitText(legendText_, L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 11.0f, 10.5f, colW, 120.0f, ly, used, tm);
                        lh = std::max(lh, std::ceil(tm.height) + 4.0f);
                    }
                    legendRect_ = D2D1::RectF(xL, yL - scrollY, xL + colW, yL + lh - scrollY);
                    yL += lh + 4.0f;
                }
                if (!twoCol) yR = yL + 8.0f;
                pushSection(xR, yR, colW, L"LIVE HDR METERS");
                pushToggle(xR, yR, colW, UiControlId::ChkAnalysis, L"Live HDR Meters", s.analysisOverlay);
                pushToggle(xR, yR, colW, UiControlId::ChkHudMetrics, L"Brightness Numbers", s.showMetricsHud);
                pushToggle(xR, yR, colW, UiControlId::ChkHudWave, L"Show Waveform", s.showWaveform);
                pushToggle(xR, yR, colW, UiControlId::ChkHudCie, L"Color Chart (CIE)", s.showCie);
                pushButton(xR, yR, colW, UiControlId::BtnResetSessionMax, L"Reset Session Max", true, false);
                y = std::max(yL, yR) + 6.0f;
                break;

            case AdvancedSubTab::Delivery:
                pushSection(xL, yL, colW, L"OUTPUT");
                pushToggle(xL, yL, colW, UiControlId::ChkOutputDither, L"Output Dither (10-bit)", s.outputDither);
                pushCombo(xL, yL, colW, UiControlId::CmbPresentation, L"Frame Pacing", PresLabel(s.presentation), 0.50f);
                if (!twoCol) yR = yL + 8.0f;
                pushSection(xR, yR, colW, L"SCREENSHOTS");
                shotRows(xR, yR, colW);
                shotPrivacyNote(xR, yR, colW);
                y = std::max(yL, yR) + 6.0f;
                break;

            case AdvancedSubTab::Diagnostics: {
                pushSection(xL, yL, colW, L"SAFETY & CHECKS");
                pushToggle(xL, yL, colW, UiControlId::ChkNativeBypass, L"Bypass HDR Conversion", status.explicitNativeBypass);
                pushButton(xL, yL, colW, UiControlId::BtnVerifyTransport, L"Check Capture Path", !attached, false);
                transportText_ = status.render.transportStatus.empty()
                    ? (attached ? L"Click Stop before running Check Capture Path." : L"Not checked yet.")
                    : status.render.transportStatus;
                float th = 22.0f;
                if (dwFactory_) {
                    ComPtr<IDWriteTextLayout> ly; float used = 11.0f; DWRITE_TEXT_METRICS tm{};
                    FitText(transportText_, L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 11.0f, 10.5f, colW, 100.0f, ly, used, tm);
                    th = std::max(th, std::ceil(tm.height) + 4.0f);
                }
                transportRect_ = D2D1::RectF(xL, yL - scrollY, xL + colW, yL + th - scrollY);
                yL += th + 4.0f;
                if (!twoCol) yR = yL + 8.0f;
                pushSection(xR, yR, colW, L"SHORTCUTS");
                pushButton(xR, yR, colW, UiControlId::BtnRetryHotkeys, L"Retry Shortcuts", true, false);
                y = std::max(yL, yR) + 6.0f;

                float statusInnerW = std::max(40.0f, fullW - 20.0f);
                float statusH = 112.0f;
                statusText_ = FormatStatusBody(status, peak);
                if (dwFactory_) {
                    ComPtr<IDWriteTextLayout> ly; float used = 11.0f; DWRITE_TEXT_METRICS tm{};
                    FitText(statusText_, L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 11.0f, 10.0f, statusInnerW, 400.0f, ly, used, tm);
                    if (tm.height > 0.0f) statusH = std::max(98.0f, std::ceil(tm.height) + 16.0f);
                }
                statusRect_ = D2D1::RectF(bodyX, y - scrollY, bodyX + fullW, y + statusH - scrollY);
                y += statusH + 6.0f;
                break;
            }
            }
            outContentEnd = y + 6.0f;
        }
    };

    float contentEnd = bodyClipTop_;
    const size_t headerItemsCount = items_.size();
    buildBody(widthDip - pad, contentEnd);
    contentHeightDip_ = contentEnd;

    const float viewH = std::max(0.0f, bodyClipBottom_ - bodyClipTop_);
    const bool needsScroll = (contentHeightDip_ > bodyClipBottom_ + 0.5f);
    if (needsScroll) {
        items_.resize(headerItemsCount);
        sectionHeaders_.clear();
        rightNotes_.clear();
        starterDescRect_ = {}; starterDescText_.clear();
        shotDrawerRect_ = {}; shotPrivacyRect_ = {}; shotPrivacyText_.clear();
        legendRect_ = {}; legendText_.clear();
        transportRect_ = {}; transportText_.clear();
        learnTextRect_ = {}; learnText_.clear();
        shotStatusRect_ = {}; shotStatusText_.clear();
        statusRect_ = {}; statusText_.clear(); subTabBarRect_ = {};
        buildBody(widthDip - pad - kScrollbarGutterDip, contentEnd);
        contentHeightDip_ = contentEnd;
    }

    const float maxScr = MaxScroll(heightDip);
    hasScrollbar_ = (maxScr > 0.5f && viewH > 20.0f);
    if (hasScrollbar_) {
        const float trLeft = widthDip - pad - kScrollbarGutterDip + 3.0f;
        const float trRight = widthDip - pad;
        scrollTrackRect_ = D2D1::RectF(trLeft, bodyClipTop_ + 2.0f, trRight, bodyClipBottom_ - 2.0f);
        const float trackH = std::max(10.0f, scrollTrackRect_.bottom - scrollTrackRect_.top - 2.0f * kThumbPadDip);
        const float totalSpan = std::max(1.0f, contentHeightDip_ - bodyClipTop_);
        const float thumbH = std::clamp(trackH * (viewH / totalSpan), 22.0f, trackH);
        const float frac = std::clamp(scrollY / std::max(1.0f, maxScr), 0.0f, 1.0f);
        const float ty = scrollTrackRect_.top + kThumbPadDip + frac * (trackH - thumbH);
        scrollThumbRect_ = D2D1::RectF(scrollTrackRect_.left + 1.0f, ty, scrollTrackRect_.right - 1.0f, ty + thumbH);
    }

    lastMetrics_.contentHeightDip = contentHeightDip_;

    // Overlaps strictly within header and within body separately
    for (size_t i = 0; i < items_.size(); ++i) {
        for (size_t j = i + 1; j < items_.size(); ++j) {
            if (items_[i].isHeader != items_[j].isHeader) continue;
            if (RectsOverlap(items_[i].rect, items_[j].rect)) {
                lastMetrics_.hasOverlap = true;
                lastMetrics_.allFit = false;
                if (lastMetrics_.firstIssue.empty()) lastMetrics_.firstIssue = L"Control rect overlap detected";
            }
        }
    }

    for (const auto& it : items_) {
        const bool inView = (it.rect.left >= 0.0f && it.rect.right <= widthDip + 0.5f &&
                             it.rect.top >= 0.0f && it.rect.bottom <= heightDip + 0.5f &&
                             (it.rect.right - it.rect.left) >= 20.0f && (it.rect.bottom - it.rect.top) >= 20.0f);
        if (it.id == UiControlId::BtnStop) {
            lastMetrics_.stopVisible = inView;
            if (!inView) { lastMetrics_.allFit = false; if (lastMetrics_.firstIssue.empty()) lastMetrics_.firstIssue = L"Stop button clipped"; }
        } else if (it.id == UiControlId::BtnStartHdr) {
            lastMetrics_.startVisible = inView;
            if (!inView) { lastMetrics_.allFit = false; if (lastMetrics_.firstIssue.empty()) lastMetrics_.firstIssue = L"Start HDR button clipped"; }
        } else if (it.id == UiControlId::BtnPauseResume) {
            lastMetrics_.pauseVisible = inView;
            if (!inView) { lastMetrics_.allFit = false; if (lastMetrics_.firstIssue.empty()) lastMetrics_.firstIssue = L"Pause/Resume button clipped"; }
        } else if (it.id == UiControlId::BtnScreenshot) {
            lastMetrics_.screenshotVisible = inView;
            if (!inView) { lastMetrics_.allFit = false; if (lastMetrics_.firstIssue.empty()) lastMetrics_.firstIssue = L"Screenshot button clipped"; }
        }

        if (strictFitCheck && !it.label.empty() && dwFactory_) {
            ComPtr<IDWriteTextLayout> ly;
            float usedSz = 14.0f;
            DWRITE_TEXT_METRICS tm{};
            float boxW = 0.0f;
            float boxH = std::max(10.0f, it.rect.bottom - it.rect.top);
            DWRITE_FONT_WEIGHT labelWeight = DWRITE_FONT_WEIGHT_NORMAL;
            float startSz = 11.5f;
            float minSz = 10.0f;
            if (it.kind == UiControlKind::Button) {
                boxW = std::max(10.0f, it.rect.right - it.rect.left - 8.0f);
                labelWeight = it.accent ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
            } else if (it.kind == UiControlKind::Slider) {
                const float mid = it.rect.left + (it.rect.right - it.rect.left) * SliderLabelSplit(it);
                boxW = std::max(10.0f, mid - it.rect.left - 8.0f);
            } else {
                const float mid = it.rect.left + (it.rect.right - it.rect.left) * it.valueSplit;
                boxW = std::max(10.0f, mid - it.rect.left - 10.0f);
            }
            bool fit = FitText(it.label, L"Segoe UI", labelWeight, startSz, minSz, boxW, boxH, ly, usedSz, tm, it.ellipsize);
            if ((it.kind == UiControlKind::Toggle || it.kind == UiControlKind::Combo) && !it.valueText.empty()) {
                const float mid = it.rect.left + (it.rect.right - it.rect.left) * it.valueSplit;
                const float valW = std::max(10.0f, it.rect.right - mid - 12.0f);
                fit = FitText(it.valueText, L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 11.0f, 10.0f, valW, boxH, ly, usedSz, tm, false) && fit;
            } else if (it.kind == UiControlKind::Slider && !it.valueText.empty()) {
                const float valW = (it.id == UiControlId::SldAplFloor) ? 88.0f : 56.0f;
                fit = FitText(it.valueText, L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 11.0f, 10.0f, valW - 4.0f, boxH, ly, usedSz, tm, false) && fit;
            }
            lastMetrics_.minFontUsed = std::min(lastMetrics_.minFontUsed, usedSz);
            if (!fit) {
                lastMetrics_.allFit = false;
                if (lastMetrics_.firstIssue.empty()) lastMetrics_.firstIssue = L"Text overflow: " + it.label;
            }
        }
    }

    if (strictFitCheck && dwFactory_) {
        ComPtr<IDWriteTextLayout> ly;
        float usedSz = 10.0f;
        DWRITE_TEXT_METRICS tm{};
        // A right-aligned note shares its row with the section title and must not run into it.
        for (const auto& note : rightNotes_) {
            for (const auto& title : sectionHeaders_) {
                if (title.second.top != note.second.top || title.second.left != note.second.left) continue;
                FitText(title.first, L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 11.0f, 10.0f, 400.0f, 18.0f, ly, usedSz, tm);
                const float room = (note.second.right - note.second.left) - tm.width - 10.0f;
                if (!FitText(note.first, L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 10.5f, 9.5f, room, 18.0f, ly, usedSz, tm)) {
                    lastMetrics_.allFit = false;
                    if (lastMetrics_.firstIssue.empty()) lastMetrics_.firstIssue = L"Section note overflow: " + note.first;
                }
            }
        }
        if (!starterDescText_.empty() &&
            !FitText(starterDescText_, L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 11.0f, 10.0f,
                     starterDescRect_.right - starterDescRect_.left, 18.0f, ly, usedSz, tm)) {
            lastMetrics_.allFit = false;
            if (lastMetrics_.firstIssue.empty()) lastMetrics_.firstIssue = L"Starter summary overflow";
        }
        if (!learnText_.empty()) {
            bool fits = FitText(learnText_, L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 11.0f, 10.5f, learnTextRect_.right - learnTextRect_.left,
                                learnTextRect_.bottom - learnTextRect_.top, ly, usedSz, tm);
            for (const auto& it : items_) fits = fits && (it.isHeader || !RectsOverlap(it.rect, learnTextRect_));
            if (!fits) {
                lastMetrics_.allFit = false;
                if (lastMetrics_.firstIssue.empty()) lastMetrics_.firstIssue = L"Learn HUD text overflow";
            }
        }
        if (!FitText(instructionText_, L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 11.0f, 10.0f,
                     instructionRect_.right - instructionRect_.left - 8.0f,
                     instructionRect_.bottom - instructionRect_.top, ly, usedSz, tm, true)) {
            lastMetrics_.allFit = false;
            if (lastMetrics_.firstIssue.empty()) lastMetrics_.firstIssue = L"Instruction row overflow";
        }
        if (!statusPillText_.empty() &&
            !FitText(statusPillText_, L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 11.0f, 10.0f,
                     statusPillRect_.right - statusPillRect_.left - 6.0f,
                     statusPillRect_.bottom - statusPillRect_.top, ly, usedSz, tm, false)) {
            lastMetrics_.allFit = false;
            if (lastMetrics_.firstIssue.empty()) lastMetrics_.firstIssue = L"Status pill overflow";
        }
    }
}

float UiRenderer::MaxScroll(float viewportHeightDip) const {
    const float visibleBottom = std::max(0.0f, viewportHeightDip - kFooterReservedDip);
    return std::max(0.0f, contentHeightDip_ - visibleBottom);
}

UiControlId UiRenderer::HitTest(float xDip, float yDip, UiControlItem* outItem) const {
    for (const auto& it : items_) {
        if (!it.isHeader || it.id == UiControlId::None || !it.enabled) continue;
        if (xDip >= it.rect.left && xDip <= it.rect.right && yDip >= it.rect.top && yDip <= it.rect.bottom) {
            if (outItem) *outItem = it;
            return it.id;
        }
    }
    if (yDip < bodyClipTop_ || yDip >= bodyClipBottom_) return UiControlId::None;
    for (const auto& it : items_) {
        if (it.isHeader || it.id == UiControlId::None || !it.enabled) continue;
        if (xDip >= it.rect.left && xDip <= it.rect.right && yDip >= it.rect.top && yDip <= it.rect.bottom) {
            if (outItem) *outItem = it;
            return it.id;
        }
    }
    return UiControlId::None;
}

UiControlId UiRenderer::HoverHitTest(float xDip, float yDip, UiControlItem* outItem) const {
    for (const auto& it : items_) {
        if (!it.isHeader || it.id == UiControlId::None) continue;
        if (xDip >= it.rect.left && xDip <= it.rect.right && yDip >= it.rect.top && yDip <= it.rect.bottom) {
            if (outItem) *outItem = it;
            return it.id;
        }
    }
    if (yDip < bodyClipTop_ || yDip >= bodyClipBottom_) return UiControlId::None;
    for (const auto& it : items_) {
        if (it.isHeader || it.id == UiControlId::None) continue;
        if (xDip >= it.rect.left && xDip <= it.rect.right && yDip >= it.rect.top && yDip <= it.rect.bottom) {
            if (outItem) *outItem = it;
            return it.id;
        }
    }
    return UiControlId::None;
}

void UiRenderer::ReleaseLearnBitmaps() noexcept {
    learnDrawn_.reset();
    learnThumb_.Reset();
    learnAreas_.Reset();
}

void UiRenderer::DrawRegionMap(const UiControlItem& it, const LearnHudStatus& learn, bool focused, uint32_t chosen) {
    if (!learn.draft) return;
    const LearnHudDraft& d = *learn.draft;
    const size_t cells = static_cast<size_t>(d.cellsW) * d.cellsH;
    if (learnDrawn_ != learn.draft || !learnThumb_ || !learnAreas_ || learnDrawnIncluded_ != learn.included) {
        const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        const D2D1_SIZE_U size{ d.cellsW, d.cellsH };
        std::vector<uint32_t> px(cells);
        if (learnDrawn_ != learn.draft || !learnThumb_) {
            learnThumb_.Reset();
            for (size_t i = 0; i < cells; ++i) px[i] = 0xFF000000u | (d.thumb[i] * 0x010101u);
            d2dCtx_->CreateBitmap(size, px.data(), d.cellsW * 4u, &props, learnThumb_.GetAddressOf());
        }
        // Kept: cyan glass. Left out: darkened, so the picture itself shows what was removed.
        for (size_t i = 0; i < cells; ++i) {
            const uint8_t label = d.labels[i];
            px[i] = label == 0 ? 0u : ((learn.included >> (label - 1)) & 1u) ? 0x80286C76u : 0x60202020u;
        }
        learnAreas_.Reset();
        d2dCtx_->CreateBitmap(size, px.data(), d.cellsW * 4u, &props, learnAreas_.GetAddressOf());
        learnDrawn_ = learn.draft;
        learnDrawnIncluded_ = learn.included;
    }
    if (!learnDash_) {
        const D2D1_STROKE_STYLE_PROPERTIES1 dash = D2D1::StrokeStyleProperties1(
            D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, 10.0f, D2D1_DASH_STYLE_DASH);
        d2dFactory_->CreateStrokeStyle(&dash, nullptr, 0, learnDash_.GetAddressOf());
    }
    // The last cell can reach a little past the picture.
    const D2D1_RECT_F src{ 0.0f, 0.0f, static_cast<float>(d.srcW) / 4.0f, static_cast<float>(d.srcH) / 4.0f };
    for (ID2D1Bitmap1* bmp : { learnThumb_.Get(), learnAreas_.Get() }) {
        if (bmp) d2dCtx_->DrawBitmap(bmp, &it.rect, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, &src);
    }
    const float sx = (it.rect.right - it.rect.left) / src.right, sy = (it.rect.bottom - it.rect.top) / src.bottom;
    for (size_t i = 0; i < d.regions.size(); ++i) {
        const LearnRegion& r = d.regions[i];
        const D2D1_RECT_F box{ it.rect.left + static_cast<float>(r.x0) * sx, it.rect.top + static_cast<float>(r.y0) * sy,
                               std::min(it.rect.right, it.rect.left + static_cast<float>(r.x1) * sx),
                               std::min(it.rect.bottom, it.rect.top + static_cast<float>(r.y1) * sy) };
        const bool kept = ((learn.included >> i) & 1u) != 0;
        if (focused && i == std::min<size_t>(chosen, d.regions.size() - 1)) {
            d2dCtx_->DrawRectangle(box, brFocus_.Get(), 2.0f, kept ? nullptr : learnDash_.Get());
        } else {
            d2dCtx_->DrawRectangle(box, kept ? brLearn_.Get() : brMuted_.Get(), 1.0f, kept ? nullptr : learnDash_.Get());
        }
    }
    d2dCtx_->DrawRectangle(it.rect, focused ? brFocus_.Get() : brBorder_.Get(), focused ? 2.0f : 1.0f);
}

bool UiRenderer::Render(const UiStatusSnapshot& status,
                        const std::vector<WindowListEntry>& windows,
                        size_t selectedWindowIdx,
                        const std::vector<std::wstring>& presets,
                        size_t selectedPresetIdx,
                        float widthDip, float heightDip, float scrollY,
                        UiControlId focusedId, UiControlId hoveredId,
                        const UiViewState& view,
                        bool lastInputWasKeyboard) {
    if (!d2dCtx_ || !targetBitmap_) return false;

    BuildLayout(widthDip, heightDip, scrollY, status, windows, selectedWindowIdx, presets, selectedPresetIdx, view, false);
    const float maxScr = MaxScroll(heightDip);
    if (scrollY > maxScr || scrollY < 0.0f) {
        scrollY = std::clamp(scrollY, 0.0f, maxScr);
        BuildLayout(widthDip, heightDip, scrollY, status, windows, selectedWindowIdx, presets, selectedPresetIdx, view, false);
    }

    if (!status.learn.draft) ReleaseLearnBitmaps();

    d2dCtx_->BeginDraw();
    d2dCtx_->Clear(D2D1::ColorF(0x10141B, 1.0f));

    auto drawControl = [&](const UiControlItem& it) {
        const bool isFocused = (it.id != UiControlId::None && it.id == focusedId);
        const bool isHovered = (it.id != UiControlId::None && it.id == hoveredId && it.enabled);
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(it.rect, 4.0f, 4.0f);

        if (it.kind == UiControlKind::Button) {
            ID2D1Brush* fill = brControl_.Get();
            if (!it.enabled) fill = brPanel_.Get();
            else if (it.accent) fill = brAccent_.Get();
            else if (it.toggled) fill = brControlHover_.Get();
            else if (isHovered) fill = brControlHover_.Get();

            d2dCtx_->FillRoundedRectangle(rr, fill);
            d2dCtx_->DrawRoundedRectangle(rr, isFocused ? brFocus_.Get() : (it.accent && it.enabled ? brAccent_.Get() : brBorder_.Get()), isFocused ? 2.0f : 1.0f);
            ID2D1Brush* textBr = it.enabled ? brText_.Get() : brMuted_.Get();
            DrawLabel(it.label, D2D1::RectF(it.rect.left + 4.0f, it.rect.top, it.rect.right - 4.0f, it.rect.bottom),
                      textBr, 11.5f, 10.0f, it.accent ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                      DWRITE_TEXT_ALIGNMENT_CENTER, it.ellipsize);
        } else if (it.kind == UiControlKind::Toggle) {
            d2dCtx_->FillRoundedRectangle(rr, isHovered ? brControlHover_.Get() : brPanel_.Get());
            d2dCtx_->DrawRoundedRectangle(rr, isFocused ? brFocus_.Get() : brBorder_.Get(), isFocused ? 2.0f : 1.0f);
            float mid = it.rect.left + (it.rect.right - it.rect.left) * it.valueSplit;
            DrawLabel(it.label, D2D1::RectF(it.rect.left + 8.0f, it.rect.top, mid - 2.0f, it.rect.bottom),
                      it.enabled ? brText_.Get() : brMuted_.Get(), 11.5f, 10.0f);
            D2D1_RECT_F pill{ it.rect.right - 52.0f, it.rect.top + 4.0f, it.rect.right - 6.0f, it.rect.bottom - 4.0f };
            D2D1_ROUNDED_RECT pr = D2D1::RoundedRect(pill, 9.0f, 9.0f);
            d2dCtx_->FillRoundedRectangle(pr, (it.toggled && it.enabled) ? brAccent_.Get() : brTrack_.Get());
            d2dCtx_->DrawRoundedRectangle(pr, (it.toggled && it.enabled) ? brAccent_.Get() : brBorder_.Get(), 1.0f);
            DrawLabel(it.toggled ? L"ON" : L"OFF", pill, it.enabled ? (it.toggled ? brText_.Get() : brMuted_.Get()) : brMuted_.Get(),
                      10.5f, 9.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else if (it.kind == UiControlKind::Combo) {
            d2dCtx_->FillRoundedRectangle(rr, isHovered ? brControlHover_.Get() : brPanel_.Get());
            d2dCtx_->DrawRoundedRectangle(rr, isFocused ? brFocus_.Get() : brBorder_.Get(), isFocused ? 2.0f : 1.0f);
            float mid = it.rect.left + (it.rect.right - it.rect.left) * it.valueSplit;
            DrawLabel(it.label, D2D1::RectF(it.rect.left + 8.0f, it.rect.top, mid - 2.0f, it.rect.bottom),
                      it.enabled ? brText_.Get() : brMuted_.Get(), 11.5f, 10.0f);
            D2D1_RECT_F vRect{ mid, it.rect.top + 2.0f, it.rect.right - 4.0f, it.rect.bottom - 2.0f };
            d2dCtx_->FillRoundedRectangle(D2D1::RoundedRect(vRect, 3.0f, 3.0f), brControl_.Get());
            DrawLabel(it.valueText, D2D1::RectF(vRect.left + 6.0f, vRect.top, vRect.right - 6.0f, vRect.bottom),
                      it.enabled ? brText_.Get() : brMuted_.Get(), 11.0f, 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING);
        } else if (it.kind == UiControlKind::Slider) {
            d2dCtx_->FillRoundedRectangle(rr, isHovered ? brControlHover_.Get() : brPanel_.Get());
            d2dCtx_->DrawRoundedRectangle(rr, isFocused ? brFocus_.Get() : brBorder_.Get(), isFocused ? 2.0f : 1.0f);
            const float mid = it.rect.left + (it.rect.right - it.rect.left) * SliderLabelSplit(it);
            DrawLabel(it.label, D2D1::RectF(it.rect.left + 8.0f, it.rect.top, mid - 2.0f, it.rect.bottom),
                      it.enabled ? brText_.Get() : brMuted_.Get(), 11.5f, 10.0f);
            const float trL = SliderTrackLeft(it);
            const float trR = SliderTrackRight(it);
            const float trY = (it.rect.top + it.rect.bottom) * 0.5f;
            D2D1_RECT_F track{ trL, trY - 3.0f, trR, trY + 3.0f };
            d2dCtx_->FillRoundedRectangle(D2D1::RoundedRect(track, 3.0f, 3.0f), brTrack_.Get());
            const float frac = (it.maxVal > it.minVal) ? std::clamp((it.curVal - it.minVal) / (it.maxVal - it.minVal), 0.0f, 1.0f) : 0.0f;
            const float thumbX = trL + frac * std::max(0.0f, trR - trL);
            if (thumbX > trL + 1.0f) {
                D2D1_RECT_F fill{ trL, trY - 3.0f, thumbX, trY + 3.0f };
                d2dCtx_->FillRoundedRectangle(D2D1::RoundedRect(fill, 3.0f, 3.0f), it.enabled ? brAccent_.Get() : brBorder_.Get());
            }
            D2D1_ELLIPSE thumb = D2D1::Ellipse(D2D1::Point2F(thumbX, trY), 5.5f, 5.5f);
            d2dCtx_->FillEllipse(thumb, it.enabled ? brText_.Get() : brMuted_.Get());
            d2dCtx_->DrawEllipse(thumb, it.enabled ? brTrack_.Get() : brBorder_.Get(), 1.5f);
            DrawLabel(it.valueText, D2D1::RectF(trR + 6.0f, it.rect.top, it.rect.right - 6.0f, it.rect.bottom),
                      it.enabled ? brText_.Get() : brMuted_.Get(), 11.0f, 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING);
        } else if (it.kind == UiControlKind::RegionMap) {
            DrawRegionMap(it, status.learn, isFocused && lastInputWasKeyboard, view.learnRegion);
        }
    };

    // Scrollable body pass strictly clipped to [bodyClipTop_, bodyClipBottom_]
    d2dCtx_->PushAxisAlignedClip(D2D1::RectF(0, bodyClipTop_, widthDip, std::max(bodyClipTop_, bodyClipBottom_)),
                                 D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (shotDrawerRect_.bottom > shotDrawerRect_.top) {
        d2dCtx_->FillRoundedRectangle(D2D1::RoundedRect(shotDrawerRect_, 5.0f, 5.0f), brPanel_.Get());
        d2dCtx_->DrawRoundedRectangle(D2D1::RoundedRect(shotDrawerRect_, 5.0f, 5.0f), brBorder_.Get(), 1.0f);
    }

    for (const auto& sh : sectionHeaders_) {
        DrawLabel(sh.first, sh.second, brMuted_.Get(), 11.0f, 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    }
    for (const auto& rn : rightNotes_) {
        DrawLabel(rn.first, rn.second, brMuted_.Get(), 10.5f, 9.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);
    }

    for (const auto& it : items_) {
        if (it.isHeader) continue;
        drawControl(it);
    }

    if (!starterDescText_.empty()) {
        DrawLabel(starterDescText_, starterDescRect_, brMuted_.Get(), 11.0f, 10.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    }
    if (!shotPrivacyText_.empty()) {
        DrawLabel(shotPrivacyText_, shotPrivacyRect_, brMuted_.Get(), 10.5f, 9.5f);
    }
    if (!legendText_.empty()) {
        DrawLabel(legendText_, legendRect_, brMuted_.Get(), 11.0f, 10.0f);
    }
    if (!transportText_.empty()) {
        DrawLabel(transportText_, transportRect_, brMuted_.Get(), 11.0f, 10.0f);
    }
    if (!learnText_.empty()) {
        DrawLabel(learnText_, learnTextRect_, learnTextIsError_ ? brWarnText_.Get() : brMuted_.Get(), 11.0f, 10.5f);
    }
    if (!shotStatusText_.empty()) {
        DrawLabel(shotStatusText_, shotStatusRect_, shotStatusIsError_ ? brErrText_.Get() : brOk_.Get(),
                  11.0f, 10.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    }

    if (statusRect_.bottom > statusRect_.top) {
        d2dCtx_->FillRoundedRectangle(D2D1::RoundedRect(statusRect_, 5.0f, 5.0f), brPanel_.Get());
        d2dCtx_->DrawRoundedRectangle(D2D1::RoundedRect(statusRect_, 5.0f, 5.0f), brBorder_.Get(), 1.0f);
        DrawLabel(statusText_,
                  D2D1::RectF(statusRect_.left + 10.0f, statusRect_.top + 6.0f, statusRect_.right - 10.0f, statusRect_.bottom - 6.0f),
                  brText_.Get(), 11.0f, 10.0f);
    }

    d2dCtx_->PopAxisAlignedClip();

    // Visible vertical scrollbar (outside body clip, inside right gutter)
    if (hasScrollbar_) {
        d2dCtx_->FillRoundedRectangle(D2D1::RoundedRect(scrollTrackRect_, 3.0f, 3.0f), brPanel_.Get());
        d2dCtx_->FillRoundedRectangle(D2D1::RoundedRect(scrollThumbRect_, 3.0f, 3.0f), brText_.Get());
        d2dCtx_->DrawRoundedRectangle(D2D1::RoundedRect(scrollThumbRect_, 3.0f, 3.0f), brTrack_.Get(), 1.0f);
    }

    // Sticky Header + Tabs/Preset bar pass
    d2dCtx_->FillRectangle(D2D1::RectF(0, 0, widthDip, bodyClipTop_), brBg_.Get());
    d2dCtx_->FillRoundedRectangle(D2D1::RoundedRect(headerRect_, 5.0f, 5.0f), brPanel_.Get());
    d2dCtx_->DrawRoundedRectangle(D2D1::RoundedRect(headerRect_, 5.0f, 5.0f), brBorder_.Get(), 1.0f);

    // Status pill
    ID2D1Brush* pillBg = brControl_.Get();
    ID2D1Brush* pillFg = brMuted_.Get();
    if (statusPillTone_ == 1) { pillBg = brOkBg_.Get(); pillFg = brOk_.Get(); }
    else if (statusPillTone_ == 2) { pillBg = brAccent_.Get(); pillFg = brText_.Get(); }
    else if (statusPillTone_ == 3) { pillBg = brWarnBg_.Get(); pillFg = brWarnText_.Get(); }
    d2dCtx_->FillRoundedRectangle(D2D1::RoundedRect(statusPillRect_, 4.0f, 4.0f), pillBg);
    d2dCtx_->DrawRoundedRectangle(D2D1::RoundedRect(statusPillRect_, 4.0f, 4.0f), pillFg, 1.0f);
    DrawLabel(statusPillText_, statusPillRect_, pillFg, 11.0f, 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);

    DrawLabel(activeTargetText_, activeTargetRect_, brText_.Get(), 11.5f, 10.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    DrawLabel(instructionText_, instructionRect_, instructionIsWarn_ ? brWarnText_.Get() : brMuted_.Get(), 11.0f, 10.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);

    for (const auto& it : items_) {
        if (!it.isHeader) continue;
        drawControl(it);
    }

    if (!presetErrorText_.empty()) {
        DrawLabel(presetErrorText_, presetErrorRect_, brErrText_.Get(),
                  11.0f, 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    }

    // Pinned compact help footer
    d2dCtx_->FillRectangle(D2D1::RectF(0, bodyClipBottom_, widthDip, heightDip), brBg_.Get());
    d2dCtx_->FillRoundedRectangle(D2D1::RoundedRect(footerRect_, 5.0f, 5.0f), brPanel_.Get());
    d2dCtx_->DrawRoundedRectangle(D2D1::RoundedRect(footerRect_, 5.0f, 5.0f), brBorder_.Get(), 1.0f);

    UiControlId helpId = lastInputWasKeyboard
        ? focusedId
        : (hoveredId != UiControlId::None ? hoveredId : focusedId);
    bool helpEnabled = true;
    for (const auto& it : items_) {
        if (it.id == helpId && it.id != UiControlId::None) {
            helpEnabled = it.enabled;
            break;
        }
    }
    std::wstring helpTitle;
    std::wstring helpBody;
    ResolveHelp(helpId, helpEnabled, status, ResolvePeakReadout(status, windows, selectedWindowIdx), helpTitle, helpBody);
    DrawLabel(helpTitle, HelpTitleRect(), brText_.Get(), 11.0f, 10.0f,
              DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    DrawLabel(helpBody, HelpBodyRect(), brMuted_.Get(), 10.5f, 9.5f); // wraps to two lines

    HRESULT hr = d2dCtx_->EndDraw();
    return SUCCEEDED(hr);
}

D2D1_RECT_F UiRenderer::HelpTitleRect() const {
    return D2D1::RectF(footerRect_.left + 10.0f, footerRect_.top + 2.0f, footerRect_.right - 10.0f, footerRect_.top + 18.0f);
}

D2D1_RECT_F UiRenderer::HelpBodyRect() const {
    return D2D1::RectF(footerRect_.left + 10.0f, footerRect_.top + 18.0f, footerRect_.right - 10.0f, footerRect_.bottom - 3.0f);
}

// Every help text, enabled and disabled, in the exact fonts and rectangles Render() uses.
bool UiRenderer::VerifyHelpFits(const UiStatusSnapshot& status, std::wstring& outDetail) {
    std::vector<PeakReadout> peaks(1);
    for (float raw : { 0.0f, 250.0f, 10000.0f }) {
        PeakReadout p{};
        p.hasTarget = true;
        p.report = ResolveDisplayPeak(raw > 0.0f, raw);
        peaks.push_back(p);
    }
    const D2D1_RECT_F tr = HelpTitleRect();
    const D2D1_RECT_F br = HelpBodyRect();
    auto lines = [&](const std::wstring& text, DWRITE_FONT_WEIGHT weight, float startSz, float minSz, const D2D1_RECT_F& r) {
        ComPtr<IDWriteTextLayout> ly;
        float used = 0.0f;
        DWRITE_TEXT_METRICS tm{};
        const float h = r.bottom - r.top;
        const bool fit = FitText(text, L"Segoe UI", weight, startSz, minSz, r.right - r.left, h, ly, used, tm);
        return (fit && tm.height <= h && tm.width <= r.right - r.left) ? tm.lineCount : 99u;
    };
    const wchar_t* fallbackTitle = nullptr;
    const wchar_t* fallbackBody = nullptr;
    ControlHelpText(UiControlId::None, true, fallbackTitle, fallbackBody);
    for (uint32_t raw = 0; raw < static_cast<uint32_t>(UiControlId::MaxControlId); ++raw) {
        const UiControlId id = static_cast<UiControlId>(raw);
        for (int en = 0; en < 2; ++en) {
            for (const auto& peak : peaks) {
                std::wstring title, body;
                ResolveHelp(id, en != 0, status, peak, title, body);
                const bool named = id == UiControlId::None || title != fallbackTitle;
                // Only the Save title carries a user-chosen name, and that line is ellipsized by design.
                const bool titleOk = id == UiControlId::BtnPresetSave ||
                                     lines(title, DWRITE_FONT_WEIGHT_SEMI_BOLD, 11.0f, 10.0f, tr) == 1u;
                if (!named || !titleOk || lines(body, DWRITE_FONT_WEIGHT_NORMAL, 10.5f, 9.5f, br) > 2u) {
                    outDetail = L"Help text missing or over two lines: " + title + L" / " + body;
                    return false;
                }
            }
        }
    }
    return true;
}

bool UiRenderer::VerifyItemOrder(std::wstring& outDetail) const {
    std::vector<UiControlId> ids;
    for (const auto& it : items_) {
        if (it.id == UiControlId::None) continue;
        if (std::find(ids.begin(), ids.end(), it.id) != ids.end()) {
            outDetail = L"Duplicate control on one page: " + it.label;
            return false;
        }
        ids.push_back(it.id);
    }
    // Tab and Shift+Tab each visit every control exactly once before coming back round.
    for (int dir : { 1, -1 }) {
        std::vector<UiControlId> seen;
        UiControlId cur = UiControlId::None;
        for (size_t i = 0; i < ids.size(); ++i) {
            cur = NextFocus(items_, cur, dir);
            if (cur == UiControlId::None || std::find(seen.begin(), seen.end(), cur) != seen.end()) {
                outDetail = L"Keyboard focus loops before reaching every control";
                return false;
            }
            seen.push_back(cur);
        }
        if (seen.empty() || NextFocus(items_, cur, dir) != seen.front()) {
            outDetail = L"Keyboard focus does not wrap around";
            return false;
        }
    }
    static constexpr std::pair<UiControlId, UiControlId> kMasterFirst[] = {
        { UiControlId::ChkMarginDimmer, UiControlId::SldMarginWhite }, { UiControlId::ChkMarginDimmer, UiControlId::SldMarginTop },
        { UiControlId::ChkRcas, UiControlId::SldRcasAmount }, { UiControlId::ChkRcas, UiControlId::ChkDenoise },
        { UiControlId::ChkDeband, UiControlId::SldThreshold }, { UiControlId::ChkMultiScale, UiControlId::SldFineRadius },
        { UiControlId::CmbAdaptation, UiControlId::SldAplFloor }, { UiControlId::CmbAdaptation, UiControlId::SldReleaseSec },
        { UiControlId::CmbToneCurve, UiControlId::SldExpansionStart }, { UiControlId::CmbToneCurve, UiControlId::SldRationalShape },
        { UiControlId::CmbToneCurve, UiControlId::SldRenofxStart }, { UiControlId::CmbToneCurve, UiControlId::SldRenofxRamp },
        { UiControlId::CmbToneCurve, UiControlId::SldRenofxGamutExp }, { UiControlId::CmbToneCurve, UiControlId::SldEmissiveLift },
        { UiControlId::ChkLocalHighlights, UiControlId::SldLocalHighlightFloor }, { UiControlId::ChkAnalysis, UiControlId::ChkHudMetrics },
    };
    for (const auto& [master, dependent] : kMasterFirst) {
        const auto d = std::find(ids.begin(), ids.end(), dependent);
        if (d != ids.end() && std::find(ids.begin(), d, master) == d) {
            outDetail = L"A dependent control comes before the switch that enables it";
            return false;
        }
    }
    // The page with the mask selector: mask, then what it shares with the borders, then the borders.
    std::vector<UiControlId> maskPage = { UiControlId::BtnMaskPrev, UiControlId::BtnMaskNext, UiControlId::BtnMaskRefresh };
    for (const UiControlId id : { UiControlId::BtnLearnHud, UiControlId::BtnLearnAdd, UiControlId::LearnRegionMap,
                                  UiControlId::BtnLearnSave, UiControlId::BtnLearnRetry, UiControlId::BtnLearnCancel }) {
        if (std::find(ids.begin(), ids.end(), id) != ids.end()) maskPage.push_back(id); // which ones: VerifyLearnLayouts
    }
    for (const UiControlId id : {
        UiControlId::ChkInvertMask,
        UiControlId::ChkMaskOverlay, UiControlId::ChkMarginDimmer, UiControlId::SldMarginWhite, UiControlId::BtnMatchEdgeWhite,
        UiControlId::SldMarginFeather, UiControlId::SldMarginTop, UiControlId::SldMarginBottom, UiControlId::SldMarginLeft,
        UiControlId::SldMarginRight }) maskPage.push_back(id);
    const auto at = std::find(ids.begin(), ids.end(), UiControlId::BtnMaskPrev);
    if (at != ids.end() && !std::equal(maskPage.begin(), maskPage.end(), at, ids.end())) {
        outDetail = L"UI & Edges controls are out of order";
        return false;
    }
    // Tone & Color: each curve's own sliders follow the curve selector, and each color boost its neighbor.
    static constexpr UiControlId kTonePage[] = {
        UiControlId::CmbSourceEotf, UiControlId::SldTargetGamma, UiControlId::CmbToneCurve, UiControlId::SldExpansionStart,
        UiControlId::SldRationalShape, UiControlId::SldRenofxStart, UiControlId::SldRenofxRamp, UiControlId::CmbAdaptation,
        UiControlId::SldAplFloor, UiControlId::SldReleaseSec, UiControlId::CmbGamutTarget, UiControlId::SldEmissiveLift,
        UiControlId::SldRenofxGamutExp, UiControlId::SldHighlightSat, UiControlId::SldSpecularBlowout,
        UiControlId::ChkLocalHighlights, UiControlId::SldLocalHighlightFloor
    };
    const auto tone = std::find(ids.begin(), ids.end(), UiControlId::CmbSourceEotf);
    if (tone != ids.end() && (static_cast<size_t>(ids.end() - tone) != std::size(kTonePage) ||
                              !std::equal(std::begin(kTonePage), std::end(kTonePage), tone))) {
        outDetail = L"Tone & Color controls are out of order";
        return false;
    }
    return true;
}

// Every mask state on the pages that show one, at this size: strict fit, order, reveal and help.
bool UiRenderer::VerifyMaskLayouts(const std::vector<WindowListEntry>& windows, const std::vector<std::wstring>& presets,
                                   float widthDip, float heightDip, int& checkedCases, std::wstring& outDetail) {
    MaskLeaf shortLeaf{}, longLeaf{};
    if (!TryMaskLeaf(L"mask a.png", shortLeaf) || !TryMaskLeaf(std::wstring(48, L'W') + L".png", longLeaf)) {
        outDetail = L"Mask file name fixture rejected";
        return false;
    }
    auto list = std::make_shared<MaskCatalog>();
    list->serial = 1;
    list->leaves = { shortLeaf, longLeaf };
    auto cut = std::make_shared<MaskCatalog>(*list);
    cut->truncated = true;

    struct MaskCase {
        MaskStatus status;
        bool selected, longName, refreshing, usable, invert, overlay, split;
        std::shared_ptr<const MaskCatalog> catalog;
        bool notices;
    };
    std::vector<MaskCase> cases = {
        { MaskStatus::None, false, false, false, false, false, false, false, list, false },
        { MaskStatus::None, false, false, false, false, false, false, false, std::make_shared<MaskCatalog>(), false },
        { MaskStatus::None, false, false, true, false, false, false, false, list, true },
        { MaskStatus::Loading, true, true, false, false, false, false, false, list, false },
        { MaskStatus::Ready, true, false, false, true, false, false, false, list, false },
        { MaskStatus::Ready, true, true, false, true, false, false, false, cut, true },
        { MaskStatus::Ready, true, true, true, true, true, false, false, list, true },
        { MaskStatus::Ready, true, true, false, true, true, true, true, list, true },
        { MaskStatus::Loading, true, true, false, false, false, true, true, list, true },
    };
    for (uint32_t s = static_cast<uint32_t>(MaskStatus::Missing); s < kMaskStatusCount; ++s) {
        cases.push_back({ static_cast<MaskStatus>(s), true, true, false, false, (s % 2u) != 0, false, false, list, (s % 2u) != 0 });
    }
    static constexpr std::pair<UiPage, AdvancedSubTab> kPages[] = {
        { UiPage::Advanced, AdvancedSubTab::EdgeDimming }, { UiPage::Basic, AdvancedSubTab::ToneColor },
        { UiPage::Advanced, AdvancedSubTab::Analysis }
    };
    for (const MaskCase& c : cases) {
        UiStatusSnapshot st{};
        st.presetName = presets.empty() ? L"Default" : presets[0];
        st.presetDirty = true;
        st.settings.displayPeakNits = 4000.0f;
        st.settings.marginWhiteNits = 3999.0f;
        if (c.selected) st.settings.uiMaskFile = c.longName ? longLeaf : shortLeaf;
        st.settings.invertMask = c.invert && c.selected;
        st.settings.preview = c.split ? DebugMode::Split : DebugMode::Off;
        st.maskStatus = c.status;
        st.maskCatalog = c.catalog;
        st.maskUsable = c.usable;
        st.maskRefreshing = c.refreshing;
        st.maskOverlay = c.overlay;
        if (c.notices) {
            st.shotStatus = L"Saved WGC_HDR_20260101_000000-01_after.png (2.4 MB)";
            st.presetError = L"Not saved: a different preset was loaded first. Click Save again.";
        }
        for (const auto& [page, tab] : kPages) {
            UiViewState vs{};
            vs.page = page;
            vs.advTab = tab;
            BuildLayout(widthDip, heightDip, 0.0f, st, windows, 0, presets, 0, vs, true);
            if (!lastMetrics_.allFit || lastMetrics_.hasOverlap) {
                outDetail = L"UI mask layout: " + lastMetrics_.firstIssue;
                return false;
            }
            if (!VerifyItemOrder(outDetail)) return false;
            if (!c.notices && page == UiPage::Basic && widthDip >= 960.0f && heightDip >= 760.0f && MaxScroll(heightDip) > 0.5f) {
                outDetail = L"Basic page scrolls with a UI mask";
                return false;
            }
            const float maxScroll = MaxScroll(heightDip);
            std::vector<std::pair<UiControlId, float>> rows;
            for (const auto& it : items_) {
                if (it.kind == UiControlKind::Slider) {
                    float trL = 0.0f, trR = 0.0f;
                    ComputeSliderTrackBounds(it.rect, trL, trR, it.valueSplit, it.id == UiControlId::SldAplFloor);
                    if (trR - trL < 60.0f) {
                        outDetail = L"Slider track too short: " + it.label;
                        return false;
                    }
                }
                if (!it.isHeader && it.id != UiControlId::None) rows.push_back({ it.id, it.rect.top });
            }
            // Moving focus to any row brings the whole row into view, clear of the header and footer.
            if (tab == AdvancedSubTab::EdgeDimming && maxScroll > 0.5f) {
                for (const auto& [id, top] : rows) {
                    float want = 0.0f;
                    if (top + 26.0f > bodyClipBottom_ - 4.0f) want = top + 26.0f - (bodyClipBottom_ - 4.0f);
                    BuildLayout(widthDip, heightDip, std::clamp(want, 0.0f, maxScroll), st, windows, 0, presets, 0, vs, false);
                    const auto it = std::find_if(items_.begin(), items_.end(), [id = id](const UiControlItem& i) { return i.id == id; });
                    UiControlItem hit{};
                    if (it == items_.end() || it->rect.top < bodyClipTop_ || it->rect.bottom > bodyClipBottom_ ||
                        HoverHitTest((it->rect.left + it->rect.right) * 0.5f, (it->rect.top + it->rect.bottom) * 0.5f, &hit) != id) {
                        outDetail = L"A UI & Edges row cannot be brought fully into view";
                        return false;
                    }
                }
            }
        }
        if (!VerifyHelpFits(st, outDetail)) return false;
        ++checkedCases;
    }
    return true;
}

// Every Learn HUD state at this size: the right controls, strict fit, reveal by keyboard, and clicks that
// land on the area they point at.
bool UiRenderer::VerifyLearnLayouts(const std::vector<WindowListEntry>& windows, const std::vector<std::wstring>& presets,
                                    float widthDip, float heightDip, int& checkedCases, std::wstring& outDetail) {
    auto fail = [&outDetail](const wchar_t* what) { outDetail = std::wstring(L"Learn HUD layout: ") + what; return false; };
    // A grid of separate areas over a picture of the given shape.
    auto makeDraft = [](uint32_t srcW, uint32_t srcH, uint32_t columns, uint32_t rows) {
        auto d = std::make_shared<LearnHudDraft>();
        d->srcW = srcW; d->srcH = srcH;
        d->cellsW = (srcW + 3) / 4; d->cellsH = (srcH + 3) / 4;
        d->labels.assign(static_cast<size_t>(d->cellsW) * d->cellsH, 0);
        d->thumb = d->labels;
        for (uint32_t i = 0; i < columns * rows; ++i) {
            const uint32_t cw = d->cellsW / columns, ch = d->cellsH / rows;
            LearnRegion r{};
            r.x0 = (i % columns) * cw + cw / 4; r.x1 = r.x0 + cw / 2;
            r.y0 = (i / columns) * ch + ch / 4; r.y1 = r.y0 + ch / 2;
            r.cells = (r.x1 - r.x0) * (r.y1 - r.y0);
            for (uint32_t y = r.y0; y < r.y1; ++y) {
                for (uint32_t x = r.x0; x < r.x1; ++x) d->labels[static_cast<size_t>(y) * d->cellsW + x] = static_cast<uint8_t>(i + 1);
            }
            d->regions.push_back(r);
        }
        return std::shared_ptr<const LearnHudDraft>(std::move(d));
    };
    using S = LearnHudState;
    struct LearnCase {
        LearnHudStatus learn;
        bool usable = true;
        std::vector<UiControlId> controls;
    };
    const std::vector<UiControlId> start = { UiControlId::BtnLearnHud, UiControlId::BtnLearnAdd };
    const std::vector<UiControlId> busy = { UiControlId::BtnLearnCancel };
    const std::vector<UiControlId> review = { UiControlId::LearnRegionMap, UiControlId::BtnLearnSave, UiControlId::BtnLearnRetry, UiControlId::BtnLearnCancel };
    std::vector<LearnCase> cases;
    auto add = [&cases](S state, bool usable, const std::vector<UiControlId>& controls, auto&& change) {
        LearnCase c;
        c.learn.state = state;
        c.learn.session = 1;
        c.usable = usable;
        c.controls = controls;
        change(c.learn);
        cases.push_back(std::move(c));
    };
    const std::wstring longText = L"Learn HUD stopped because the game window changed size. Try again at the size you play in, and look left, right, up and down.";
    add(S::Idle, false, start, [](LearnHudStatus&) {});
    add(S::Idle, true, start, [](LearnHudStatus&) {});
    add(S::Armed, true, busy, [](LearnHudStatus&) {});
    add(S::Armed, true, busy, [](LearnHudStatus& l) { l.hasTarget = true; });
    add(S::Countdown, true, busy, [](LearnHudStatus& l) { l.countdownSec = 2; });
    for (int need = 0; need < 4; ++need) {
        add(S::Recording, true, busy, [need](LearnHudStatus& l) { l.progressPercent = 100; l.needX = (need & 1) != 0; l.needY = (need & 2) != 0; });
    }
    add(S::Processing, true, busy, [](LearnHudStatus&) {});
    add(S::Processing, true, busy, [](LearnHudStatus& l) { l.saving = true; });
    add(S::Review, false, review, [&](LearnHudStatus& l) { l.draft = makeDraft(3840, 2160, 8, 8); l.included = kLearnAllRegions; l.coverage = 0.5999f; });
    add(S::Review, true, review, [&](LearnHudStatus& l) { l.draft = makeDraft(3839, 1079, 6, 2); l.included = 0x5; l.adding = true; });
    add(S::Review, true, review, [&](LearnHudStatus& l) { l.draft = makeDraft(1080, 1920, 2, 3); l.included = 0; });
    add(S::Review, true, review, [&](LearnHudStatus& l) { l.draft = makeDraft(1920, 1080, 1, 1); l.included = 1; l.message = longText; });
    add(S::Failed, true, start, [&](LearnHudStatus& l) { l.message = longText; });
    // Every text a failed recording can end with.
    std::vector<std::wstring> endings;
    auto ending = [&](LearnFailure f, const LearnProgress& p, double timedOutSec) {
        const std::wstring text = LearnFailureText(f, p, timedOutSec);
        if (std::find(endings.begin(), endings.end(), text) != endings.end()) return;
        endings.push_back(text);
        add(S::Failed, true, start, [&](LearnHudStatus& l) { l.message = text; });
    };
    LearnProgress dark, similar, lost;
    dark.noDetail = similar.tooSimilar = lost.notCamera = 1;
    ending(LearnFailure::NoMotion, {}, 20.0);
    for (const LearnProgress& p : { LearnProgress{}, dark, similar, lost }) ending(LearnFailure::NoMotion, p, 0.0);
    for (const LearnFailure f : { LearnFailure::SidewaysOnly, LearnFailure::VerticalOnly, LearnFailure::NothingFound, LearnFailure::TooMuch,
                                  LearnFailure::NoMemory, LearnFailure::Cancelled }) ending(f, {}, 0.0);
    if (endings.size() != 11) return fail(L"two different failures read the same");

    for (const LearnCase& c : cases) {
        UiStatusSnapshot st{};
        st.presetName = presets.empty() ? L"Default" : presets[0];
        st.learn = c.learn;
        TryMaskLeaf(L"mask a.png", st.settings.uiMaskFile);
        st.maskUsable = c.usable;
        st.maskStatus = c.usable ? MaskStatus::Ready : MaskStatus::Missing;
        UiViewState vs{};
        vs.page = UiPage::Advanced;
        vs.advTab = AdvancedSubTab::EdgeDimming;
        for (const bool notices : { false, true }) { // the narrowest view also has a preset error in it
            if (notices) {
                st.shotStatus = L"Saved WGC_HDR_20260101_000000-01_after.png (2.4 MB)";
                st.presetError = L"Not saved: a different preset was loaded first. Click Save again.";
            }
            BuildLayout(widthDip, heightDip, 0.0f, st, windows, 0, presets, 0, vs, true);
            if (!lastMetrics_.allFit || lastMetrics_.hasOverlap) return fail(lastMetrics_.firstIssue.c_str());
            if (!VerifyItemOrder(outDetail)) return false;
            std::vector<UiControlId> shown;
            std::vector<std::pair<UiControlId, D2D1_RECT_F>> rows;
            for (const auto& it : items_) {
                if (it.isHeader || it.id == UiControlId::None) continue;
                rows.push_back({ it.id, it.rect });
                if (it.id >= UiControlId::BtnLearnHud && it.id <= UiControlId::BtnLearnRetry) shown.push_back(it.id);
                if (it.enabled != SettingControlEnabled(it.id, st)) return fail(L"drawn and real state differ");
            }
            if (shown != c.controls) return fail(L"wrong controls for this state");
            if (learnText_.empty() != (c.learn.message.empty() && c.learn.state != S::Review)) return fail(L"message missing");
            // Tab brings each row, including the whole picture, into view, exactly as MoveFocus() scrolls.
            const float maxScroll = MaxScroll(heightDip);
            for (const auto& [id, rect] : rows) {
                const float want = rect.bottom > bodyClipBottom_ - 4.0f ? rect.bottom - (bodyClipBottom_ - 4.0f) : 0.0f;
                BuildLayout(widthDip, heightDip, std::clamp(want, 0.0f, maxScroll), st, windows, 0, presets, 0, vs, false);
                const auto it = std::find_if(items_.begin(), items_.end(), [id = id](const UiControlItem& i) { return i.id == id; });
                if (it == items_.end() || it->rect.top < bodyClipTop_ || it->rect.bottom > bodyClipBottom_ ||
                    HoverHitTest((it->rect.left + it->rect.right) * 0.5f, (it->rect.top + it->rect.bottom) * 0.5f) != id) {
                    return fail(L"a row cannot be brought fully into view");
                }
                if (id != UiControlId::LearnRegionMap) continue;
                const LearnHudDraft& d = *c.learn.draft;
                const float aspect = (it->rect.right - it->rect.left) / (it->rect.bottom - it->rect.top);
                if (std::fabs(aspect * static_cast<float>(d.srcH) / static_cast<float>(d.srcW) - 1.0f) > 0.01f) return fail(L"picture is stretched");
                for (size_t i = 0; i < d.regions.size(); ++i) {
                    const LearnRegion& r = d.regions[i];
                    const float x = it->rect.left + (it->rect.right - it->rect.left) * static_cast<float>(r.x0 + r.x1) * 0.5f / static_cast<float>(d.cellsW);
                    const float y = it->rect.top + (it->rect.bottom - it->rect.top) * static_cast<float>(r.y0 + r.y1) * 0.5f / static_cast<float>(d.cellsH);
                    if (HitTest(x, y) != UiControlId::LearnRegionMap || LearnRegionAt(*it, c.learn, x, y) != static_cast<int>(i)) {
                        return fail(L"a click misses its area");
                    }
                }
            }
        }
        if (!VerifyHelpFits(st, outDetail)) return false;
        ++checkedCases;
    }
    return true;
}

bool UiRenderer::VerifyDpiLayouts(std::wstring& outDetail) {
    UiRenderer r;
    if (!r.Init(nullptr, nullptr, 96.0f)) {
        outDetail = L"Failed initializing DirectWrite factory";
        return false;
    }

    WindowListEntry longWindow{};
    longWindow.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001));
    longWindow.title = std::wstring(64, L'W');
    longWindow.exeBaseName = L"sample.exe";
    longWindow.isHdr = true;
    longWindow.hasMaxLuminance = true;
    longWindow.rawMaxLuminance = 3999.6f;
    std::vector<WindowListEntry> wins = { longWindow };
    std::vector<std::wstring> presets = { std::wstring(48, L'W') };

    const float dpis[4] = { 96.0f, 120.0f, 144.0f, 192.0f };
    const std::pair<float, float> sizes[5] = {
        { 540.0f, 420.0f }, { 759.0f, 420.0f }, { 760.0f, 420.0f }, { 760.0f, 520.0f }, { 960.0f, 760.0f }
    };

    int checkedDisabledCount = 0;
    int checkedMaskCases = 0;
    int checkedLearnCases = 0;
    for (float dpi : dpis) {
        r.currentDpi_ = dpi;
        for (const auto& nominal : sizes) {
            // Studio lays out whole device pixels converted back to DIPs.
            const std::pair<float, float> sz{ std::floor(nominal.first * dpi / 96.0f) * 96.0f / dpi,
                                              std::floor(nominal.second * dpi / 96.0f) * 96.0f / dpi };
            for (int stateKind = 0; stateKind < 5; ++stateKind) {
                UiStatusSnapshot st{};
                st.presetName = presets[0];
                st.presetDirty = true;
                st.shotStatus = L"Saved WGC_HDR_20260101_000000-01_after.png (2.4 MB)";
                if (stateKind == 0) {
                    st.state = OverlayState::Detached;
                    st.hasAttachedTarget = false;
                } else if (stateKind == 1) {
                    st.state = OverlayState::Visible;
                    st.hasAttachedTarget = true;
                    st.attachId = 1;
                    st.attachedHwnd = longWindow.hwnd;
                    st.attachedLabel = L"sample.exe";
                    st.overlayEnabled = true;
                    st.sourceAcknowledgedSdr = true;
                    st.attachedPeak = ResolveDisplayPeak(true, 100000.0f); // longest readout
                    st.effectivePeakCap = st.attachedPeak.capNits;
                    // Everything on, with the widest values a fine Shift-step can produce.
                    Settings& s = st.settings;
                    s.displayPeakNits = 4000.0f;
                    s.ApplyDisplayStarter(DisplayStarter::MiniLed);
                    s.marginWhiteNits = 4000.0f;
                    s.marginFeather = 0.19875f;
                    s.top = s.bottom = s.left = s.right = 0.4975f;
                    s.localHighlights = s.outputDither = s.analysisOverlay = true;
                    s.localHighlightFloor = 0.8475f;
                    s.preview = DebugMode::Split;
                    s.split = 0.9975f;
                    s.toneCurve = ToneCurve::Rational;
                    s.renofxStart = 0.5975f;
                    s.renofxRamp = 3.9875f;
                    s.renofxGamutExp = 0.9875f;
                    s.gamutTarget = GamutTarget::Bt2020;
                    s.shotMode = ShotMode::Pair;
                    s.shotSize = ShotSize::Lossless;
                    s.presentation = PresentationMode::Synchronized;
                } else if (stateKind >= 3) { // RenoFX ITM with its color boost on, then at zero
                    Settings& s = st.settings;
                    s.toneCurve = ToneCurve::RenoFX;
                    s.renofxStart = 0.5975f;
                    s.renofxRamp = 3.9875f;
                    s.renofxGamutExp = (stateKind == 3) ? 0.9875f : 0.0f;
                } else {
                    st.state = OverlayState::Blocked;
                    st.hasAttachedTarget = true;
                    st.attachedHwnd = longWindow.hwnd;
                    st.attachedLabel = L"sample.exe";
                    st.conflictLatched = true;
                    st.warningText = L"Driver HDR is active. Turn off RTX HDR for this window.";
                    Settings& s = st.settings;
                    s.rcas = s.deband = false;
                    s.preview = DebugMode::Heatmap;
                }

                // Basic tab + all 6 Advanced sub-tabs, each with the screenshot drawer closed and open
                for (int variant = 0; variant < 2 * (1 + static_cast<int>(kAdvancedSubTabCount)); ++variant) {
                    const int pageIdx = variant / 2;
                    UiViewState vs{};
                    vs.hasUndo = true;
                    vs.shotOptionsOpen = (variant % 2) != 0;
                    if (pageIdx == 0) {
                        vs.page = UiPage::Basic;
                    } else {
                        vs.page = UiPage::Advanced;
                        vs.advTab = static_cast<AdvancedSubTab>(pageIdx - 1);
                    }
                    r.BuildLayout(sz.first, sz.second, 0.0f, st, wins, 0, presets, 0, vs, true);
                    const auto& m = r.LastMetrics();
                    if (!m.allFit || m.hasOverlap || !m.stopVisible || !m.startVisible || !m.pauseVisible || !m.screenshotVisible) {
                        wchar_t buf[256]{};
                        std::swprintf(buf, std::size(buf),
                                      L"DPI %.0f @ %.0fx%.0f st=%d pg=%d failed: stop=%d start=%d pause=%d shot=%d %ls",
                                      dpi, sz.first, sz.second, stateKind, pageIdx,
                                      m.stopVisible ? 1 : 0, m.startVisible ? 1 : 0,
                                      m.pauseVisible ? 1 : 0, m.screenshotVisible ? 1 : 0,
                                      m.firstIssue.c_str());
                        outDetail = buf;
                        return false;
                    }
                    if (!r.VerifyItemOrder(outDetail)) return false;
                    if (vs.page == UiPage::Advanced && vs.advTab == AdvancedSubTab::ToneColor) {
                        // Only the chosen curve's sliders are live, and the values read as intended.
                        const ToneCurve curve = st.settings.toneCurve;
                        const std::wstring boost = FmtPercent(st.settings.renofxGamutExp);
                        size_t seen = 0;
                        for (const auto& it : r.Items()) {
                            bool want = false;
                            switch (it.id) {
                            case UiControlId::CmbToneCurve:      want = it.valueText == std::wstring(CurveLabel(curve)) + L" v"; break;
                            case UiControlId::SldExpansionStart: want = it.enabled == (curve == ToneCurve::SmoothPQ); break;
                            case UiControlId::SldRationalShape:  want = it.enabled == (curve == ToneCurve::Rational); break;
                            case UiControlId::SldRenofxStart:
                            case UiControlId::SldRenofxRamp:     want = it.enabled == (curve == ToneCurve::RenoFX); break;
                            case UiControlId::SldRenofxGamutExp: want = it.enabled == (curve == ToneCurve::RenoFX) && it.valueText == boost; break;
                            case UiControlId::SldEmissiveLift:   want = it.enabled == (curve != ToneCurve::RenoFX); break;
                            default: continue;
                            }
                            if (!want) {
                                outDetail = L"Tone & Color row does not match the chosen curve: " + it.label;
                                return false;
                            }
                            ++seen;
                        }
                        const bool note = std::any_of(r.rightNotes_.begin(), r.rightNotes_.end(), [](const auto& n) {
                            return n.first.find(L"No effect") != std::wstring::npos;
                        });
                        if (seen != 7 || note != ColorRangeHasNoEffect(st.settings) || (note && curve == ToneCurve::RenoFX)) {
                            outDetail = L"Tone & Color rows or the Color Range note are wrong for this curve";
                            return false;
                        }
                    }
                    // Screenshot settings: the drawer or the Output & Shots page, never both.
                    const bool shotRowsShown = std::any_of(r.Items().begin(), r.Items().end(), [](const UiControlItem& it) {
                        return it.id == UiControlId::CmbShotMode;
                    });
                    if (shotRowsShown != (vs.shotOptionsOpen || OnOutputShotsTab(vs)) || shotRowsShown == r.shotPrivacyText_.empty()) {
                        outDetail = L"Screenshot settings shown on the wrong page";
                        return false;
                    }
                    // Slider track bounds must stay ordered (trL <= trR) for every rendered slider.
                    for (const auto& it : r.Items()) {
                        if (it.kind != UiControlKind::Slider) continue;
                        float trL = 0.0f, trR = 0.0f;
                        ComputeSliderTrackBounds(it.rect, trL, trR, it.valueSplit, it.id == UiControlId::SldAplFloor);
                        if (!(trL <= trR)) {
                            outDetail = L"Slider track bounds inverted: " + it.label;
                            return false;
                        }
                    }
                    // The last screenshot result stays visible on every page, with or without the drawer.
                    if (!st.shotStatus.empty() && r.shotStatusText_.empty()) {
                        outDetail = L"Shot status hidden";
                        return false;
                    }
                    // Basic tab at 960x760 must fit with zero scrolling!
                    if (pageIdx == 0 && !vs.shotOptionsOpen && sz.first == 960.0f && sz.second == 760.0f && r.MaxScroll(sz.second) > 0.5f) {
                        outDetail = L"Basic tab at 960x760 requires scrolling";
                        return false;
                    }
                    // Scroll hit-test clipping check
                    const float maxScr = r.MaxScroll(sz.second);
                    if (maxScr > 0.5f) {
                        r.BuildLayout(sz.first, sz.second, maxScr, st, wins, 0, presets, 0, vs, false);
                        UiControlItem hit{};
                        if (r.HitTest(sz.first * 0.5f, r.footerRect_.top + 10.0f, &hit) != UiControlId::None ||
                            r.HoverHitTest(sz.first * 0.5f, r.footerRect_.top + 10.0f, &hit) != UiControlId::None) {
                            outDetail = L"Scrolled body control leaked into footer help bar";
                            return false;
                        }
                    }
                }
            }

            UiStatusSnapshot helpStatus{};
            helpStatus.presetName = presets[0];
            helpStatus.presetDirty = true;
            r.BuildLayout(sz.first, sz.second, 0.0f, helpStatus, wins, 0, presets, 0, UiViewState{}, false);
            if (!r.VerifyHelpFits(helpStatus, outDetail)) return false;

            // Disabled hover checks: SldAplFloor in Basic, SldLocalHighlightFloor in Advanced -> Tone & Color
            UiStatusSnapshot st{};
            st.settings.adaptation = AdaptationMode::Off;
            st.settings.localHighlights = false;
            auto checkDisabledHover = [&](UiControlId targetId, UiViewState vs, const wchar_t* label) -> bool {
                r.BuildLayout(sz.first, sz.second, 0.0f, st, wins, 0, presets, 0, vs, false);
                float targetMid = -1.0f;
                for (const auto& it : r.Items()) {
                    if (it.id == targetId) { targetMid = (it.rect.top + it.rect.bottom) * 0.5f; break; }
                }
                if (targetMid < 0.0f) {
                    outDetail = std::wstring(L"Disabled hover target missing: ") + label;
                    return false;
                }
                const float viewMid = (r.bodyClipTop_ + r.bodyClipBottom_) * 0.5f;
                const float desiredScroll = std::clamp(targetMid - viewMid, 0.0f, r.MaxScroll(sz.second));
                r.BuildLayout(sz.first, sz.second, desiredScroll, st, wins, 0, presets, 0, vs, false);
                for (const auto& it : r.Items()) {
                    if (it.id != targetId) continue;
                    if (it.enabled) { outDetail = std::wstring(L"Expected disabled: ") + label; return false; }
                    UiControlItem hit{};
                    const UiControlId hid = r.HoverHitTest((it.rect.left + it.rect.right) * 0.5f,
                                                           (it.rect.top + it.rect.bottom) * 0.5f, &hit);
                    if (hid != targetId || hit.enabled) {
                        outDetail = std::wstring(L"HoverHitTest failed for disabled ") + label;
                        return false;
                    }
                    ++checkedDisabledCount;
                    return true;
                }
                outDetail = std::wstring(L"Disabled target vanished after scroll: ") + label;
                return false;
            };
            UiViewState basicView{}; basicView.page = UiPage::Basic;
            UiViewState advToneView{}; advToneView.page = UiPage::Advanced; advToneView.advTab = AdvancedSubTab::ToneColor;
            UiViewState advEdgeView{}; advEdgeView.page = UiPage::Advanced; advEdgeView.advTab = AdvancedSubTab::EdgeDimming;
            if (!checkDisabledHover(UiControlId::SldAplFloor, basicView, L"SldAplFloor") ||
                !checkDisabledHover(UiControlId::SldLocalHighlightFloor, advToneView, L"SldLocalHighlightFloor") ||
                !checkDisabledHover(UiControlId::SldRenofxStart, advToneView, L"SldRenofxStart") ||
                !checkDisabledHover(UiControlId::SldRenofxRamp, advToneView, L"SldRenofxRamp") ||
                !checkDisabledHover(UiControlId::SldRenofxGamutExp, advToneView, L"SldRenofxGamutExp") ||
                !checkDisabledHover(UiControlId::BtnMaskNext, advEdgeView, L"BtnMaskNext") ||
                !checkDisabledHover(UiControlId::BtnLearnAdd, advEdgeView, L"BtnLearnAdd") ||
                !checkDisabledHover(UiControlId::ChkInvertMask, advEdgeView, L"ChkInvertMask") ||
                !checkDisabledHover(UiControlId::ChkMaskOverlay, advEdgeView, L"ChkMaskOverlay") ||
                !checkDisabledHover(UiControlId::SldMarginWhite, advEdgeView, L"SldMarginWhite") ||
                !checkDisabledHover(UiControlId::BtnMatchEdgeWhite, advEdgeView, L"BtnMatchEdgeWhite")) {
                return false;
            }
            st.settings.toneCurve = ToneCurve::RenoFX;
            if (!checkDisabledHover(UiControlId::SldEmissiveLift, advToneView, L"SldEmissiveLift") ||
                !checkDisabledHover(UiControlId::SldExpansionStart, advToneView, L"SldExpansionStart") ||
                !checkDisabledHover(UiControlId::SldRationalShape, advToneView, L"SldRationalShape")) {
                return false;
            }
            if (!r.VerifyMaskLayouts(wins, presets, sz.first, sz.second, checkedMaskCases, outDetail)) return false;
            if (!r.VerifyLearnLayouts(wins, presets, sz.first, sz.second, checkedLearnCases, outDetail)) return false;
        }
    }

    // Stopped: Basic and Diagnostics describe the same selected display, and nothing is rendered yet.
    UiStatusSnapshot stopped{};
    stopped.settings.displayPeakNits = 1800.0f;
    struct StoppedPeak { float raw; const wchar_t* basic; const wchar_t* diagnostics; };
    const StoppedPeak stoppedPeaks[2] = {
        { 800.0f, L"Reported 800 | Effective 800 nits", L"requested 1800  reported 800  effective 800  working none" },
        { 100000.0f, L"Reported >99999 (not usable) | Effective 1800 nits",
          L"requested 1800  reported >99999  effective 1800  working none" }
    };
    for (size_t i = 0; i < std::size(stoppedPeaks) * std::size(sizes); ++i) {
        const auto& sz = sizes[i % std::size(sizes)];
        const StoppedPeak& want = stoppedPeaks[i / std::size(sizes)];
        wins[0].rawMaxLuminance = want.raw;
        r.BuildLayout(sz.first, sz.second, 0.0f, stopped, wins, 0, presets, 0, UiViewState{}, false);
        const bool basicOk = std::any_of(r.rightNotes_.begin(), r.rightNotes_.end(), [&want](const auto& note) {
            return note.first == want.basic;
        });
        UiViewState diag{};
        diag.page = UiPage::Advanced;
        diag.advTab = AdvancedSubTab::Diagnostics;
        r.BuildLayout(sz.first, sz.second, 0.0f, stopped, wins, 0, presets, 0, diag, false);
        if (!basicOk || r.statusText_.find(want.diagnostics) == std::wstring::npos) {
            outDetail = L"Basic and Diagnostics disagree about the selected display's peak";
            return false;
        }
    }

    wchar_t summary[320]{};
    std::swprintf(summary, std::size(summary),
                  L"4 DPIs x 5 sizes x 5 states x Basic+6 Adv tabs x drawer closed/open; unique IDs, focus order, 2-line help, 960x760 zero-scroll, %d disabled hover checks, %d UI mask and %d Learn HUD states clean",
                  checkedDisabledCount, checkedMaskCases, checkedLearnCases);
    outDetail = summary;
    return true;
}

} // namespace wgc_itm
