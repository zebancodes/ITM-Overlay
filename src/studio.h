#pragma once

#include "common.h"
#include "ui_renderer.h"

namespace wgc_itm {

// [P0-1] ControlStudio holds NO OverlayHost* pointer.
// All commands flow through shared_->cmdQueue + PostMessageW(kMsgHostCommand).
class ControlStudio {
public:
    explicit ControlStudio(std::shared_ptr<AppSharedState> shared);
    ~ControlStudio();
    ControlStudio(const ControlStudio&) = delete;
    ControlStudio& operator=(const ControlStudio&) = delete;

    bool Start();
    void SignalStop();
    HANDLE ThreadHandle() const { return thread_; }
    HWND Hwnd() const { return hwnd_; }

    // Field-level command for a settings toggle / combo click (no stale snapshot involved).
    static bool CommandForClick(UiControlId id, HostCommand& out);
    static bool IsControlEnabledFresh(UiControlId id,
                                      const UiStatusSnapshot& st,
                                      const std::vector<WindowListEntry>& wins,
                                      size_t selWinIdx,
                                      const std::vector<std::wstring>& presets,
                                      bool hasUndo);
    // A click on a mask control counts only if what it was about has not changed since the press.
    struct MaskIntent {
        uint64_t catalogSerial = 0;
        MaskLeaf leaf{};
        uint64_t contentId = 0;
        bool invertMask = false;
        uint64_t learnSession = 0;
        LearnHudState learnState = LearnHudState::Idle;
        bool learnSaving = false;
        uint64_t learnIncluded = 0;
        int learnRegion = -1; // the area under the pointer
    };
    static MaskIntent MaskIntentOf(const UiStatusSnapshot& st);
    static bool MaskIntentHolds(UiControlId id, const MaskIntent& pressed, const UiStatusSnapshot& fresh);
    // The command for a mask control, bound to the state in `st`. False: not a mask control.
    static bool MaskCommandForClick(UiControlId id, const UiStatusSnapshot& st, HostCommand& out);
    // The same for the Learn HUD controls. `region` matters only for the picture.
    static bool LearnCommandForClick(UiControlId id, const UiStatusSnapshot& st, int region, HostCommand& out);
    // Slider values are decimal ticks for pointer and keyboard alike, rounded to float once at the end.
    static float SliderValueAt(const UiControlItem& it, float xDip, bool fine);
    static float StepSliderValue(float val, float dirSteps, float step, float minVal, float maxVal);

    // One run of arrow-key steps on one slider. Rounding can make two floats step to the same value, so
    // stepping back cannot be computed: a net offset of zero returns the starting float itself.
    struct KeyboardSliderOrigin {
        UiControlId sliderId = UiControlId::None;
        float originFloat = 0.0f;
        float lastFloat = 0.0f;       // value this run produced last; anything else means an outside change
        int quarterStepNetOffset = 0; // Shift moves one quarter step, a plain arrow four
        bool valid = false;
        uint64_t baselineRev = 0;     // a preset or bulk change can leave the value alone but not the baseline

        void Reset() { *this = {}; }
        float Step(UiControlId id, float current, uint64_t currentBaselineRev, int quarterSteps,
                   float step, float minVal, float maxVal);
        // Steps from the host's value and baseline revision, read together.
        float StepFromHost(AppSharedState& shared, const UiControlItem& it, SettingField field, int quarterSteps);
    };

private:
    static DWORD WINAPI ThreadProc(LPVOID param);
    static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l);
    void Run();
    void SendCmd(HostCommand cmd);
    bool CreateDeviceAndSwapChain(uint32_t w, uint32_t h);
    void ResizeSwapChain(uint32_t w, uint32_t h);
    void ReleaseGraphics() noexcept;
    void DrawFrame();
    struct PressedGesture {
        bool active = false;
        UiControlId id = UiControlId::None;
        PrimaryActionKind action = PrimaryActionKind::StartHdr;
        HWND winHwnd = nullptr;
        DWORD winPid = 0;
        DWORD winTid = 0;
        uint64_t attachId = 0;
        uint64_t countdownSeq = 0;
        bool countdownActive = false;
        uint64_t panicEpoch = 0;
        bool shotDrawerOpen = false;
        bool attached = false;
        MaskIntent mask{}; // catalog serial, selected file and its content at the press
    };
    void ReadFreshSnapshot(UiStatusSnapshot& outStatus,
                           std::vector<WindowListEntry>& outWins,
                           std::vector<std::wstring>& outPresets,
                           uint64_t& outPanicEpoch) const;
    static bool FindWindowEntry(const std::vector<WindowListEntry>& wins,
                                HWND hwnd, DWORD pid, DWORD tid, size_t& outIdx);
    void HandleControlClick(UiControlId id, const PressedGesture* gesture);
    void ApplySliderAt(const UiControlItem& it, float xDip, bool fine);
    void StepFocusedSlider(int quarterSteps, bool toEdge, bool toMin);
    bool ControlEnabledNow(UiControlId id) const;
    bool CycleFocusedMask(int dir); // left / right on either mask arrow
    bool CycleLearnRegion(int dir); // left / right on the Learn HUD picture
    void SetFocusedControl(UiControlId id);
    void MoveFocus(int dir);
    bool PromptSaveAsPreset(std::wstring& outName, bool& outReplace);
    void ApplyWindowIcons(UINT dpi) noexcept;
    void ReleaseWindowIcons() noexcept;

    float& ActiveScrollY() { return (view_.page == UiPage::Advanced) ? scrollAdvY_ : scrollBasicY_; }
    void SetScrollY(float y, float hDip);
    void SyncSelections(const std::vector<WindowListEntry>& wins,
                        const std::vector<std::wstring>& presets,
                        const UiStatusSnapshot& status);

    std::shared_ptr<AppSharedState> shared_;
    HANDLE thread_ = nullptr;
    HWND hwnd_ = nullptr;
    HICON iconBig_ = nullptr;
    HICON iconSmall_ = nullptr;
    HANDLE wakeEvent_ = nullptr;

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<IDXGISwapChain1> swapChain_;
    UiRenderer ui_;

    float dpi_ = 96.0f;
    uint32_t clientW_ = 960;
    uint32_t clientH_ = 760;
    float scrollBasicY_ = 0.0f;
    float scrollAdvY_ = 0.0f;
    bool minimized_ = false;
    bool dirty_ = true;
    double lastDrawMs_ = 0.0;
    double lastTelemetryDrawMs_ = 0.0;

    UiControlId focusedId_ = UiControlId::None; // change only through SetFocusedControl
    KeyboardSliderOrigin keyOrigin_{};
    UiControlId hoveredId_ = UiControlId::None;
    UiControlId pressedId_ = UiControlId::None;
    D2D1_RECT_F pressedRect_{};
    PressedGesture pressedGesture_{};
    UiControlId draggingId_ = UiControlId::None;
    UiControlItem draggingItem_{};
    bool draggingScrollbar_ = false;
    float scrollDragGrabOffset_ = 0.0f;
    bool hasDragStart_ = false;
    Settings dragStartSettings_{};

    UiViewState view_{};
    uint64_t peakDragId_ = 0; // one per mouse drag of Peak Brightness
    bool lastInputWasKeyboard_ = false;
    bool mouseTracking_ = false;
    bool hoverRecheckPending_ = false;
    float lastMouseDipX_ = 0.0f;
    float lastMouseDipY_ = 0.0f;
    HWND selectedWinHwnd_ = nullptr;
    DWORD selectedWinPid_ = 0;
    DWORD selectedWinTid_ = 0;
    size_t selectedWinIdx_ = 0;
    uint64_t presetOpToken_ = 0;        // last token issued
    uint64_t pendingPresetOpToken_ = 0; // 0: nothing to select
    std::wstring lastActivePresetName_;
    size_t selectedPresetIdx_ = 0;
    bool countdownStartPending_ = false;
    uint64_t countdownPendingEpoch_ = 0;
    double countdownPendingUntilMs_ = 0.0;
};

} // namespace wgc_itm
