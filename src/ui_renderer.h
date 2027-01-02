#pragma once

#include "common.h"

#include <d2d1_1.h>
#include <dwrite.h>

namespace wgc_itm {

enum class UiPage : uint32_t {
    Basic = 0,
    Advanced = 1
};

enum class AdvancedSubTab : uint32_t {
    ToneColor = 0,
    Filters = 1,
    EdgeDimming = 2,
    Analysis = 3,
    Delivery = 4,
    Diagnostics = 5
};
constexpr uint32_t kAdvancedSubTabCount = 6;

enum class UiControlId : uint32_t {
    None = 0,
    BtnRefresh,
    BtnWindowPrev,
    BtnWindowNext,
    BtnStartHdr,
    BtnFocus5s,
    BtnStop,
    BtnPauseResume,
    BtnShotOptions,
    BtnTabBasic,
    BtnTabAdvanced,
    BtnSubToneColor,
    BtnSubFilters,
    BtnSubEdgeDimming,
    BtnSubAnalysis,
    BtnSubDelivery,
    BtnSubDiagnostics,
    BtnVerifyTransport,
    BtnRetryHotkeys,
    BtnStarterMiniLed,
    BtnStarterOled,
    BtnStarterReference,
    BtnUndoStarter,
    BtnMatchEdgeWhite,
    BtnMatchDisplayPeak,
    BtnCompareSplit,
    ChkNativeBypass,
    CmbSourceEotf,
    SldTargetGamma,
    SldPaperWhite,
    SldDisplayPeak,
    SldSaturation,
    SldEmissiveLift,
    CmbGamutTarget,
    SldHighlightSat,
    SldSpecularBlowout,
    CmbToneCurve,
    SldExpansionStart,
    SldRationalShape,
    CmbAdaptation,
    SldAplFloor,
    SldReleaseSec,
    ChkLocalHighlights,
    SldLocalHighlightFloor,
    ChkOutputDither,
    ChkRcas,
    SldRcasAmount,
    ChkDenoise,
    ChkDeband,
    ChkMultiScale,
    SldFineRadius,
    SldWideRadius,
    SldThreshold,
    SldGrainProtect,
    ChkAnimateTaps,
    ChkMarginDimmer,
    SldMarginWhite,
    SldMarginFeather,
    SldMarginTop,
    SldMarginBottom,
    SldMarginLeft,
    SldMarginRight,
    CmbPreview,
    SldSplit,
    CmbPresentation,
    BtnPresetPrev,
    BtnPresetNext,
    BtnPresetLoad,
    BtnPresetSave,
    BtnPresetSaveAs,
    BtnRestoreDefaults,
    ChkAnalysis,
    ChkHudMetrics,
    ChkHudWave,
    ChkHudCie,
    BtnResetSessionMax,
    CmbShotMode,
    CmbShotSize,
    ChkShotHud,
    BtnScreenshot,
    BtnMaskPrev,
    BtnMaskNext,
    BtnMaskRefresh,
    ChkInvertMask,
    ChkMaskOverlay,
    SldRenofxStart,
    SldRenofxRamp,
    SldRenofxGamutExp,
    BtnLearnHud,
    BtnLearnAdd,
    BtnLearnCancel,
    LearnRegionMap,
    BtnLearnSave,
    BtnLearnRetry,
    MaxControlId
};

enum class UiControlKind : uint32_t {
    Button,
    Toggle,
    Combo,
    Slider,
    RegionMap // the Learn HUD picture: a click counts for the area under the pointer
};

struct UiControlItem {
    UiControlId id = UiControlId::None;
    UiControlKind kind = UiControlKind::Button;
    D2D1_RECT_F rect{};
    std::wstring label;
    std::wstring valueText;
    float minVal = 0.0f;
    float maxVal = 1.0f;
    float curVal = 0.0f;
    float step = 0.01f;
    bool enabled = true;
    bool toggled = false;
    bool accent = false;
    bool danger = false;
    bool isHeader = false;
    float valueSplit = 0.60f; // toggle / combo: fraction of the row given to the label
    bool ellipsize = false;   // bounded single-line label with character ellipsis
};

struct UiViewState {
    UiPage page = UiPage::Basic;
    AdvancedSubTab advTab = AdvancedSubTab::ToneColor;
    bool shotOptionsOpen = false;
    bool hasUndo = false;
    uint32_t learnRegion = 0; // area chosen with the keyboard in the Learn HUD picture
};

// Output & Shots shows the screenshot settings inline, so the drawer never repeats them there.
inline bool OnOutputShotsTab(const UiViewState& v) {
    return v.page == UiPage::Advanced && v.advTab == AdvancedSubTab::Delivery;
}
inline bool ShotDrawerVisible(const UiViewState& v) {
    return v.shotOptionsOpen && !OnOutputShotsTab(v);
}

// The display the peak controls describe: the attached one, else the selected [HDR display] window's.
struct PeakReadout {
    bool hasTarget = false;
    DisplayPeakReport report{};
    float effectiveNits = 0.0f; // min(requested, limit); the plain request when there is no target
    bool CanMatch() const { return hasTarget && report.Usable(); }
};

struct LayoutMetricsReport {
    bool allFit = true;
    bool hasOverlap = false;
    bool stopVisible = false;
    bool startVisible = false;
    bool pauseVisible = false;
    bool screenshotVisible = false;
    float minFontUsed = 14.0f;
    float contentHeightDip = 0.0f;
    float viewportHeightDip = 0.0f;
    std::wstring firstIssue;
};

class UiRenderer {
public:
    UiRenderer() = default;
    ~UiRenderer();
    UiRenderer(const UiRenderer&) = delete;
    UiRenderer& operator=(const UiRenderer&) = delete;

    bool Init(ID3D11Device* d3dDev, IDXGISwapChain1* swapChain, float dpi);
    bool RebuildTarget(IDXGISwapChain1* swapChain, float dpi);
    void ReleaseTarget() noexcept;
    void Shutdown() noexcept;

    void BuildLayout(float widthDip, float heightDip, float scrollY,
                     const UiStatusSnapshot& status,
                     const std::vector<WindowListEntry>& windows,
                     size_t selectedWindowIdx,
                     const std::vector<std::wstring>& presets,
                     size_t selectedPresetIdx,
                     const UiViewState& view,
                     bool strictFitCheck = false);

    bool Render(const UiStatusSnapshot& status,
                const std::vector<WindowListEntry>& windows,
                size_t selectedWindowIdx,
                const std::vector<std::wstring>& presets,
                size_t selectedPresetIdx,
                float widthDip, float heightDip, float scrollY,
                UiControlId focusedId, UiControlId hoveredId,
                const UiViewState& view,
                bool lastInputWasKeyboard = false);

    UiControlId HitTest(float xDip, float yDip, UiControlItem* outItem = nullptr) const;
    UiControlId HoverHitTest(float xDip, float yDip, UiControlItem* outItem = nullptr) const;
    const std::vector<UiControlItem>& Items() const { return items_; }
    float MaxScroll(float viewportHeightDip) const;
    float BodyTop() const { return bodyClipTop_; }
    float BodyBottom() const { return bodyClipBottom_; }
    bool HasScrollbar() const { return hasScrollbar_; }
    const D2D1_RECT_F& ScrollTrackRect() const { return scrollTrackRect_; }
    const D2D1_RECT_F& ScrollThumbRect() const { return scrollThumbRect_; }
    const LayoutMetricsReport& LastMetrics() const { return lastMetrics_; }

    struct PrimaryActionInfo {
        PrimaryActionKind kind = PrimaryActionKind::StartHdr;
        const wchar_t* label = L"Start HDR";
        bool enabled = false;
    };

    static PrimaryActionInfo ResolvePrimaryAction(const UiStatusSnapshot& status,
                                                  const std::vector<WindowListEntry>& windows,
                                                  size_t selectedWindowIdx);
    static PeakReadout ResolvePeakReadout(const UiStatusSnapshot& status,
                                          const std::vector<WindowListEntry>& windows,
                                          size_t selectedWindowIdx);
    static std::wstring FormatPeakReadout(const PeakReadout& peak);
    static std::wstring FormatStatusBody(const UiStatusSnapshot& status, const PeakReadout& peak);
    // The one rule for controls that depend on another setting, used for drawing and for clicks.
    static bool SettingControlEnabled(UiControlId id, const Settings& s);
    // The same rule with live state: adds the UI mask controls and what they share with edge dimming.
    static bool SettingControlEnabled(UiControlId id, const UiStatusSnapshot& status);
    static const wchar_t* MaskStatusNote(const UiStatusSnapshot& status);
    static std::wstring LearnStatusLine(const LearnHudStatus& learn); // while it is busy
    static std::wstring LearnReviewSummary(const LearnHudStatus& learn);
    // The area of the draft at a point of the drawn picture, with some slack for small ones; -1: none.
    static int LearnRegionAt(const UiControlItem& map, const LearnHudStatus& learn, float xDip, float yDip);
    static bool ColorRangeHasNoEffect(const Settings& s);
    static UiControlId NextFocus(const std::vector<UiControlItem>& items, UiControlId current, int dir);
    static bool SliderTrackHit(const UiControlItem& it, float xDip); // where a drag may start
    static bool CanScreenshotFromStatus(const UiStatusSnapshot& status, bool attached) {
        return attached &&
               status.attachId != 0 &&
               status.state == OverlayState::Visible &&
               status.overlayEnabled &&
               status.sourceAcknowledgedSdr &&
               !status.explicitNativeBypass &&
               !status.conflictLatched &&
               !status.nativeLatch &&
               !status.telemetryDropped;
    }
    static float SliderLabelSplitFor(float width, float valueSplit);
    static void ComputeSliderTrackBounds(const D2D1_RECT_F& rect, float& outTrackL, float& outTrackR,
                                         float valueSplit = 0.40f, bool isAplFloor = false);
    static void ControlHelpText(UiControlId id, bool enabled, const wchar_t*& outTitle, const wchar_t*& outBody);
    // Adds what depends on current state: the Save destination and why Match is unavailable.
    static void ResolveHelp(UiControlId id, bool enabled, const UiStatusSnapshot& status, const PeakReadout& peak,
                            std::wstring& outTitle, std::wstring& outBody);
    static int ActiveStarterIndex(const Settings& s); // 0 Mini-LED, 1 OLED, 2 Reference, -1 Custom

    // Offline DPI, strict text-fit, and scroll hit-test verification for --selftest
    static bool VerifyDpiLayouts(std::wstring& outDetail);

private:
    bool EnsureBrushes();
    bool FitText(const std::wstring& text, const wchar_t* family, DWRITE_FONT_WEIGHT weight,
                 float startSz, float minSz, float maxW, float maxH,
                 ComPtr<IDWriteTextLayout>& outLayout, float& outUsedSz,
                 DWRITE_TEXT_METRICS& outMetrics, bool ellipsize = false) const;
    D2D1_RECT_F HelpTitleRect() const;
    D2D1_RECT_F HelpBodyRect() const;
    bool VerifyHelpFits(const UiStatusSnapshot& status, std::wstring& outDetail);
    bool VerifyItemOrder(std::wstring& outDetail) const;
    bool VerifyMaskLayouts(const std::vector<WindowListEntry>& windows, const std::vector<std::wstring>& presets,
                           float widthDip, float heightDip, int& checkedCases, std::wstring& outDetail);
    bool VerifyLearnLayouts(const std::vector<WindowListEntry>& windows, const std::vector<std::wstring>& presets,
                            float widthDip, float heightDip, int& checkedCases, std::wstring& outDetail);
    void DrawRegionMap(const UiControlItem& it, const LearnHudStatus& learn, bool focused, uint32_t chosen);
    void ReleaseLearnBitmaps() noexcept;
    void DrawLabel(const std::wstring& text, const D2D1_RECT_F& rect, ID2D1Brush* brush,
                   float startSz, float minSz, DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL,
                   DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING, bool ellipsize = false);
    float SliderLabelSplit(const UiControlItem& it) const;
    float SliderTrackLeft(const UiControlItem& it) const;
    float SliderTrackRight(const UiControlItem& it) const;

    ComPtr<ID2D1Factory1> d2dFactory_;
    ComPtr<ID2D1Device> d2dDevice_;
    ComPtr<ID2D1DeviceContext> d2dCtx_;
    ComPtr<ID2D1Bitmap1> targetBitmap_;
    ComPtr<IDWriteFactory> dwFactory_;

    ComPtr<ID2D1SolidColorBrush> brBg_;
    ComPtr<ID2D1SolidColorBrush> brPanel_;
    ComPtr<ID2D1SolidColorBrush> brControl_;
    ComPtr<ID2D1SolidColorBrush> brControlHover_;
    ComPtr<ID2D1SolidColorBrush> brBorder_;
    ComPtr<ID2D1SolidColorBrush> brAccent_;
    ComPtr<ID2D1SolidColorBrush> brFocus_;
    ComPtr<ID2D1SolidColorBrush> brWarnBg_;
    ComPtr<ID2D1SolidColorBrush> brWarnText_;
    ComPtr<ID2D1SolidColorBrush> brErrText_;
    ComPtr<ID2D1SolidColorBrush> brText_;
    ComPtr<ID2D1SolidColorBrush> brMuted_;
    ComPtr<ID2D1SolidColorBrush> brOk_;
    ComPtr<ID2D1SolidColorBrush> brOkBg_;
    ComPtr<ID2D1SolidColorBrush> brTrack_;
    ComPtr<ID2D1SolidColorBrush> brLearn_;

    // Learn HUD review, made when a draft is first drawn and dropped with it.
    std::shared_ptr<const LearnHudDraft> learnDrawn_;
    uint64_t learnDrawnIncluded_ = 0;
    ComPtr<ID2D1Bitmap1> learnThumb_;
    ComPtr<ID2D1Bitmap1> learnAreas_;
    ComPtr<ID2D1StrokeStyle1> learnDash_;

    std::vector<UiControlItem> items_;
    D2D1_RECT_F headerRect_{};
    D2D1_RECT_F statusPillRect_{};
    std::wstring statusPillText_;
    int statusPillTone_ = 0; // 0 muted, 1 ok green, 2 info blue, 3 warn amber
    D2D1_RECT_F activeTargetRect_{};
    std::wstring activeTargetText_;
    D2D1_RECT_F instructionRect_{};
    std::wstring instructionText_;
    bool instructionIsWarn_ = false;
    D2D1_RECT_F navBarRect_{};
    D2D1_RECT_F presetErrorRect_{};
    std::wstring presetErrorText_;
    D2D1_RECT_F subTabBarRect_{};
    D2D1_RECT_F starterDescRect_{};
    std::wstring starterDescText_;
    D2D1_RECT_F shotDrawerRect_{};
    D2D1_RECT_F shotPrivacyRect_{};
    std::wstring shotPrivacyText_;
    D2D1_RECT_F legendRect_{};
    std::wstring legendText_;
    D2D1_RECT_F learnTextRect_{};
    std::wstring learnText_;
    bool learnTextIsError_ = false;
    D2D1_RECT_F transportRect_{};
    std::wstring transportText_;
    D2D1_RECT_F statusRect_{};
    std::wstring statusText_;
    D2D1_RECT_F footerRect_{};
    D2D1_RECT_F shotStatusRect_{};
    std::wstring shotStatusText_;
    bool shotStatusIsError_ = false;
    D2D1_RECT_F scrollTrackRect_{};
    D2D1_RECT_F scrollThumbRect_{};
    bool hasScrollbar_ = false;
    std::vector<std::pair<std::wstring, D2D1_RECT_F>> sectionHeaders_;
    std::vector<std::pair<std::wstring, D2D1_RECT_F>> rightNotes_;
    float bodyClipTop_ = 0.0f;
    float bodyClipBottom_ = 0.0f;
    float contentHeightDip_ = 0.0f;
    float currentDpi_ = 96.0f;
    UiViewState layoutView_{};
    LayoutMetricsReport lastMetrics_{};
};

} // namespace wgc_itm
