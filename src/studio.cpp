#include "studio.h"
#include "display.h"
#include "profiles.h"
#include "hud_learner.h"
#include "resource.h"

#include <winrt/base.h>
#include <charconv>
#include <limits>

namespace wgc_itm {

namespace {

constexpr wchar_t kStudioClass[] = L"WgcItmControlStudio_v1";

struct PromptData {
    std::wstring result;
    bool replace = false; // the user confirmed replacing an existing file
};

constexpr WORD kIdEdit = 101;
constexpr WORD kIdMsg  = 102;

INT_PTR CALLBACK SaveAsDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    auto* pd = reinterpret_cast<PromptData*>(GetWindowLongPtrW(hDlg, GWLP_USERDATA));
    switch (msg) {
    case WM_INITDIALOG: {
        pd = reinterpret_cast<PromptData*>(lp);
        SetWindowLongPtrW(hDlg, GWLP_USERDATA, lp);
        SetDlgItemTextW(hDlg, kIdEdit, L"Custom");
        SetDlgItemTextW(hDlg, kIdMsg, L"1-48 ASCII: A-Z, a-z, 0-9, space, _, -");
        HWND hEdit = GetDlgItem(hDlg, kIdEdit);
        SendMessageW(hEdit, EM_SETLIMITTEXT, 48, 0);
        SendMessageW(hEdit, EM_SETSEL, 0, -1);
        SetFocus(hEdit);
        return FALSE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK && pd) {
            wchar_t buf[64]{};
            GetDlgItemTextW(hDlg, kIdEdit, buf, 64);
            std::wstring name = buf;
            if (!ProfileStore::IsValidPresetName(name)) {
                SetDlgItemTextW(hDlg, kIdMsg, L"Invalid name (no path/device chars, max 48)");
                return TRUE;
            }
            // Checked on disk at this moment, not against the last preset list.
            std::wstring existing;
            const bool replaces = ProfileStore::PresetExists(ProfileStore::DefaultPresetsDir(), name, &existing);
            if (replaces) {
                const std::wstring ask = (existing == L"Default")
                    ? std::wstring(L"Save your startup preset?")
                    : L"Replace the existing preset \"" + existing + L"\"?";
                if (MessageBoxW(hDlg, ask.c_str(), L"Confirm Overwrite",
                                MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return TRUE;
            }
            pd->replace = replaces;
            pd->result = name;
            EndDialog(hDlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) {
            EndDialog(hDlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

void AppendWord(std::vector<uint8_t>& buf, WORD v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}
void AppendDword(std::vector<uint8_t>& buf, DWORD v) {
    AppendWord(buf, static_cast<WORD>(v & 0xFFFF));
    AppendWord(buf, static_cast<WORD>((v >> 16) & 0xFFFF));
}
void AlignDword(std::vector<uint8_t>& buf) {
    while ((buf.size() & 3u) != 0u) buf.push_back(0);
}
void AppendWStr(std::vector<uint8_t>& buf, const wchar_t* s) {
    while (*s) { AppendWord(buf, static_cast<WORD>(*s)); ++s; }
    AppendWord(buf, 0);
}

void AddDlgItem(std::vector<uint8_t>& buf, DWORD style, short x, short y, short cx, short cy,
                WORD id, WORD clsAtom, const wchar_t* text) {
    AlignDword(buf);
    AppendDword(buf, WS_CHILD | WS_VISIBLE | style);
    AppendDword(buf, 0);
    AppendWord(buf, static_cast<WORD>(x));
    AppendWord(buf, static_cast<WORD>(y));
    AppendWord(buf, static_cast<WORD>(cx));
    AppendWord(buf, static_cast<WORD>(cy));
    AppendWord(buf, id);
    AppendWord(buf, 0xFFFF);
    AppendWord(buf, clsAtom);
    AppendWStr(buf, text);
    AppendWord(buf, 0);
}

bool ShowSaveAsDialog(HWND parent, std::wstring& outName, bool& outReplace) {
    std::vector<uint8_t> tpl;
    tpl.reserve(512);
    AppendDword(tpl, DS_MODALFRAME | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_SETFONT);
    AppendDword(tpl, 0);
    AppendWord(tpl, 5);
    AppendWord(tpl, 0); AppendWord(tpl, 0); AppendWord(tpl, 220); AppendWord(tpl, 76);
    AppendWord(tpl, 0);
    AppendWord(tpl, 0);
    AppendWStr(tpl, L"Save Preset As");
    AppendWord(tpl, 9);
    AppendWStr(tpl, L"Segoe UI");

    AddDlgItem(tpl, SS_LEFT, 10, 8, 200, 12, kIdMsg, 0x0082 /*STATIC*/, L"");
    AddDlgItem(tpl, WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 10, 24, 200, 16, kIdEdit, 0x0081 /*EDIT*/, L"");
    AddDlgItem(tpl, WS_TABSTOP | BS_DEFPUSHBUTTON, 100, 50, 50, 16, IDOK, 0x0080 /*BUTTON*/, L"Save");
    AddDlgItem(tpl, WS_TABSTOP | BS_PUSHBUTTON, 160, 50, 50, 16, IDCANCEL, 0x0080 /*BUTTON*/, L"Cancel");
    AddDlgItem(tpl, SS_LEFT, 10, 52, 84, 12, 103, 0x0082 /*STATIC*/, L"presets\\*.json");

    PromptData pd{};
    INT_PTR rc = DialogBoxIndirectParamW(
        GetModuleHandleW(nullptr),
        reinterpret_cast<LPCDLGTEMPLATEW>(tpl.data()),
        parent,
        &SaveAsDlgProc,
        reinterpret_cast<LPARAM>(&pd));
    if (rc == IDOK && !pd.result.empty()) {
        outName = pd.result;
        outReplace = pd.replace;
        return true;
    }
    return false;
}

SettingField SliderField(UiControlId id) {
    switch (id) {
    case UiControlId::SldTargetGamma:         return SettingField::TargetGamma;
    case UiControlId::SldPaperWhite:          return SettingField::PaperWhite;
    case UiControlId::SldDisplayPeak:         return SettingField::DisplayPeak;
    case UiControlId::SldSaturation:          return SettingField::Saturation;
    case UiControlId::SldEmissiveLift:        return SettingField::EmissiveLift;
    case UiControlId::SldHighlightSat:        return SettingField::HighlightSat;
    case UiControlId::SldSpecularBlowout:     return SettingField::SpecularBlowout;
    case UiControlId::SldExpansionStart:      return SettingField::ExpansionStart;
    case UiControlId::SldRationalShape:       return SettingField::RationalShape;
    case UiControlId::SldRenofxStart:         return SettingField::RenofxStart;
    case UiControlId::SldRenofxRamp:          return SettingField::RenofxRamp;
    case UiControlId::SldRenofxGamutExp:      return SettingField::RenofxGamutExp;
    case UiControlId::SldAplFloor:            return SettingField::AplFloor;
    case UiControlId::SldReleaseSec:          return SettingField::ReleaseSeconds;
    case UiControlId::SldLocalHighlightFloor: return SettingField::LocalHighlightFloor;
    case UiControlId::SldRcasAmount:          return SettingField::RcasAmount;
    case UiControlId::SldFineRadius:          return SettingField::FineRadius;
    case UiControlId::SldWideRadius:          return SettingField::WideRadius;
    case UiControlId::SldThreshold:           return SettingField::Threshold;
    case UiControlId::SldGrainProtect:        return SettingField::GrainProtect;
    case UiControlId::SldMarginWhite:         return SettingField::MarginWhite;
    case UiControlId::SldMarginFeather:       return SettingField::MarginFeather;
    case UiControlId::SldMarginTop:           return SettingField::Top;
    case UiControlId::SldMarginBottom:        return SettingField::Bottom;
    case UiControlId::SldMarginLeft:          return SettingField::Left;
    case UiControlId::SldMarginRight:         return SettingField::Right;
    case UiControlId::SldSplit:               return SettingField::Split;
    default:                                  return SettingField::None;
    }
}

HostCommand EditCommand(SettingField field, SettingOp op, float value) {
    HostCommand c{};
    c.type = HostCommandType::EditSetting;
    c.field = field;
    c.op = op;
    c.value = value;
    return c;
}

// The decimal value a float stands for (0.03, not 0.0299999993), so ticks carry no binary residue.
double DecimalOf(float f) {
    char buf[32]{};
    const auto end = std::to_chars(buf, buf + sizeof(buf), f).ptr;
    double d = f;
    std::from_chars(buf, end, d);
    return d;
}

bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

} // namespace

ControlStudio::ControlStudio(std::shared_ptr<AppSharedState> shared)
    : shared_(std::move(shared)) {
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wakeEvent_ && shared_) {
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
    }
}

ControlStudio::~ControlStudio() {
    SignalStop();
    if (thread_) {
        WaitForSingleObject(thread_, INFINITE);
        SafeCloseHandle(thread_);
    }
    ReleaseWindowIcons();
    SafeCloseHandle(wakeEvent_);
}

void ControlStudio::ApplyWindowIcons(UINT dpi) noexcept {
    if (!hwnd_ || !IsWindow(hwnd_)) return;
    const UINT useDpi = (dpi > 0) ? dpi : 96u;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    const int bigW = GetSystemMetricsForDpi(SM_CXICON, useDpi);
    const int bigH = GetSystemMetricsForDpi(SM_CYICON, useDpi);
    const int smlW = GetSystemMetricsForDpi(SM_CXSMICON, useDpi);
    const int smlH = GetSystemMetricsForDpi(SM_CYSMICON, useDpi);

    HICON newBig = static_cast<HICON>(LoadImageW(
        inst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, bigW, bigH, LR_DEFAULTCOLOR));
    if (newBig) {
        SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(newBig));
        if (iconBig_) DestroyIcon(iconBig_);
        iconBig_ = newBig;
    }

    HICON newSmall = static_cast<HICON>(LoadImageW(
        inst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, smlW, smlH, LR_DEFAULTCOLOR));
    if (newSmall) {
        SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(newSmall));
        if (iconSmall_) DestroyIcon(iconSmall_);
        iconSmall_ = newSmall;
    }
}

void ControlStudio::ReleaseWindowIcons() noexcept {
    if (iconBig_) {
        DestroyIcon(iconBig_);
        iconBig_ = nullptr;
    }
    if (iconSmall_) {
        DestroyIcon(iconSmall_);
        iconSmall_ = nullptr;
    }
}

bool ControlStudio::CommandForClick(UiControlId id, HostCommand& out) {
    SettingField f = SettingField::None;
    SettingOp op = SettingOp::Toggle;
    switch (id) {
    case UiControlId::ChkRcas:            f = SettingField::Rcas; break;
    case UiControlId::ChkDenoise:         f = SettingField::Denoise; break;
    case UiControlId::ChkDeband:          f = SettingField::Deband; break;
    case UiControlId::ChkMultiScale:      f = SettingField::MultiScale; break;
    case UiControlId::ChkAnimateTaps:     f = SettingField::AnimateTaps; break;
    case UiControlId::ChkMarginDimmer:    f = SettingField::MarginDimmer; break;
    case UiControlId::ChkLocalHighlights: f = SettingField::LocalHighlights; break;
    case UiControlId::ChkOutputDither:    f = SettingField::OutputDither; break;
    case UiControlId::ChkAnalysis:        f = SettingField::AnalysisOverlay; break;
    case UiControlId::ChkHudMetrics:      f = SettingField::ShowMetricsHud; break;
    case UiControlId::ChkHudWave:         f = SettingField::ShowWaveform; break;
    case UiControlId::ChkHudCie:          f = SettingField::ShowCie; break;
    case UiControlId::ChkShotHud:         f = SettingField::ShotIncludeHud; break;
    case UiControlId::ChkInvertMask:      f = SettingField::InvertMask; break;
    case UiControlId::CmbAdaptation:      f = SettingField::Adaptation; op = SettingOp::Cycle; break;
    case UiControlId::CmbSourceEotf:      f = SettingField::SourceEotfF; op = SettingOp::Cycle; break;
    case UiControlId::CmbGamutTarget:     f = SettingField::GamutTargetF; op = SettingOp::Cycle; break;
    case UiControlId::CmbToneCurve:       f = SettingField::ToneCurveF; op = SettingOp::Cycle; break;
    case UiControlId::CmbPreview:         f = SettingField::Preview; op = SettingOp::Cycle; break;
    case UiControlId::CmbPresentation:    f = SettingField::Presentation; op = SettingOp::Cycle; break;
    case UiControlId::CmbShotMode:        f = SettingField::ShotModeF; op = SettingOp::Cycle; break;
    case UiControlId::CmbShotSize:        f = SettingField::ShotSizeF; op = SettingOp::Cycle; break;
    default: return false;
    }
    out = EditCommand(f, op, 0.0f);
    return true;
}

ControlStudio::MaskIntent ControlStudio::MaskIntentOf(const UiStatusSnapshot& st) {
    return { st.maskCatalog ? st.maskCatalog->serial : 0, st.settings.uiMaskFile, st.maskContentId, st.settings.invertMask,
             st.learn.session, st.learn.state, st.learn.saving, st.learn.included, -1 };
}

bool ControlStudio::MaskIntentHolds(UiControlId id, const MaskIntent& pressed, const UiStatusSnapshot& fresh) {
    const MaskIntent now = MaskIntentOf(fresh);
    const bool sameFile = now.catalogSerial == pressed.catalogSerial && now.leaf == pressed.leaf;
    const bool sameLearn = now.learnSession == pressed.learnSession && now.learnState == pressed.learnState;
    switch (id) {
    case UiControlId::BtnLearnHud:
    case UiControlId::BtnLearnRetry:
    case UiControlId::LearnRegionMap:
        return sameLearn;
    case UiControlId::BtnLearnAdd:
        return sameLearn && sameFile && now.contentId == pressed.contentId && now.invertMask == pressed.invertMask;
    case UiControlId::BtnLearnSave:
        return sameLearn && now.learnIncluded == pressed.learnIncluded;
    case UiControlId::BtnLearnCancel: // a result that arrived in between has not been seen yet
        return now.learnSession == pressed.learnSession && now.learnSaving == pressed.learnSaving &&
               (now.learnState == LearnHudState::Review) == (pressed.learnState == LearnHudState::Review);
    case UiControlId::BtnMaskPrev:
    case UiControlId::BtnMaskNext:
    case UiControlId::ChkInvertMask:
        return sameFile && !LearnHudBusy(now.learnState);
    case UiControlId::ChkMaskOverlay:
        return sameFile && !LearnHudBusy(now.learnState) && now.contentId == pressed.contentId;
    default:
        return true; // Refresh always acts on the latest selection
    }
}

bool ControlStudio::MaskCommandForClick(UiControlId id, const UiStatusSnapshot& st, HostCommand& out) {
    HostCommand c{};
    c.maskCatalogSerial = st.maskCatalog ? st.maskCatalog->serial : 0;
    c.expectedMaskLeaf = st.settings.uiMaskFile;
    c.expectedMaskContentId = st.maskContentId;
    switch (id) {
    case UiControlId::BtnMaskPrev:
    case UiControlId::BtnMaskNext:
        c.type = HostCommandType::CycleMask;
        c.maskStep = (id == UiControlId::BtnMaskPrev) ? -1 : 1;
        break;
    case UiControlId::BtnMaskRefresh:
        c.type = HostCommandType::RefreshMasks;
        break;
    case UiControlId::ChkMaskOverlay:
        c.type = HostCommandType::ToggleMaskOverlay;
        break;
    case UiControlId::ChkInvertMask:
        c.type = HostCommandType::EditSetting;
        c.field = SettingField::InvertMask;
        c.op = SettingOp::Toggle;
        break;
    case UiControlId::CmbPreview:
        // The temporary mask view is left first; the saved view underneath has not changed.
        if (!st.maskOverlay) return false;
        c.type = HostCommandType::ToggleMaskOverlay;
        c.flag = true; // only turn off
        break;
    default:
        return false;
    }
    out = c;
    return true;
}

bool ControlStudio::LearnCommandForClick(UiControlId id, const UiStatusSnapshot& st, int region, HostCommand& out) {
    HostCommand c{};
    c.learnSession = st.learn.session;
    switch (id) {
    case UiControlId::BtnLearnHud:
    case UiControlId::BtnLearnAdd:
        c.type = HostCommandType::StartLearnHud;
        c.flag = id == UiControlId::BtnLearnAdd;
        if (c.flag) {
            c.expectedMaskLeaf = st.settings.uiMaskFile;
            c.expectedMaskContentId = st.maskContentId;
            c.expectedMaskInvert = st.settings.invertMask;
        }
        break;
    case UiControlId::BtnLearnCancel:
        c.type = HostCommandType::CancelLearnHud;
        break;
    case UiControlId::BtnLearnRetry:
        c.type = HostCommandType::RetryLearnHud;
        break;
    case UiControlId::BtnLearnSave:
        c.type = HostCommandType::SaveLearnHud;
        c.learnIncluded = st.learn.included;
        break;
    case UiControlId::LearnRegionMap:
        if (!st.learn.draft || region < 0 || static_cast<size_t>(region) >= st.learn.draft->regions.size()) return false;
        c.type = HostCommandType::ToggleLearnRegion;
        c.learnRegion = static_cast<uint32_t>(region);
        break;
    default:
        return false;
    }
    out = c;
    return true;
}

bool ControlStudio::Start() {
    if (thread_) return true;
    if (!wakeEvent_) return false;
    thread_ = CreateThread(nullptr, 0, &ControlStudio::ThreadProc, this, 0, nullptr);
    if (!thread_ && shared_) {
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
    }
    return thread_ != nullptr;
}

void ControlStudio::SignalStop() {
    HWND h = shared_->studioHwnd.load(std::memory_order_acquire);
    if (h && IsWindow(h)) {
        PostMessageW(h, WM_CLOSE, 0, 0);
    }
    if (wakeEvent_) SetEvent(wakeEvent_);
}

void ControlStudio::SendCmd(HostCommand cmd) {
    EnqueueHostCommand(shared_, std::move(cmd));
}

void ControlStudio::SetScrollY(float y, float hDip) {
    ActiveScrollY() = std::clamp(y, 0.0f, ui_.MaxScroll(hDip));
    dirty_ = true;
}

bool ControlStudio::FindWindowEntry(const std::vector<WindowListEntry>& wins,
                                    HWND hwnd, DWORD pid, DWORD tid, size_t& outIdx) {
    if (!hwnd) return false;
    for (size_t i = 0; i < wins.size(); ++i) {
        if (wins[i].hwnd == hwnd && wins[i].pid == pid && wins[i].tid == tid) {
            outIdx = i;
            return true;
        }
    }
    return false;
}

void ControlStudio::ReadFreshSnapshot(UiStatusSnapshot& outStatus,
                                      std::vector<WindowListEntry>& outWins,
                                      std::vector<std::wstring>& outPresets,
                                      uint64_t& outPanicEpoch) const {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    outStatus = shared_->uiStatus;
    outWins = shared_->windowList;
    outPresets = shared_->presetNames;
    outPanicEpoch = shared_->panicEpoch.load(std::memory_order_acquire);
}

bool ControlStudio::IsControlEnabledFresh(UiControlId id,
                                          const UiStatusSnapshot& st,
                                          const std::vector<WindowListEntry>& wins,
                                          size_t selWinIdx,
                                          const std::vector<std::wstring>& presets,
                                          bool hasUndo) {
    const bool attached = st.hasAttachedTarget;
    switch (id) {
    case UiControlId::BtnWindowPrev:
    case UiControlId::BtnWindowNext:
        return !wins.empty();
    case UiControlId::BtnStartHdr:
        return UiRenderer::ResolvePrimaryAction(st, wins, selWinIdx).enabled;
    case UiControlId::BtnPauseResume:
        return attached && st.attachId != 0;
    case UiControlId::BtnStop:
        return attached || st.countdownActive;
    case UiControlId::BtnScreenshot:
        return UiRenderer::CanScreenshotFromStatus(st, attached);
    case UiControlId::BtnVerifyTransport:
        return !attached;
    case UiControlId::BtnUndoStarter:
        return hasUndo;
    case UiControlId::BtnMatchDisplayPeak:
        return UiRenderer::ResolvePeakReadout(st, wins, selWinIdx).CanMatch();
    case UiControlId::BtnPresetPrev:
    case UiControlId::BtnPresetNext:
    case UiControlId::BtnPresetLoad:
        return !presets.empty();
    case UiControlId::None:
    case UiControlId::MaxControlId:
        return false;
    default:
        return UiRenderer::SettingControlEnabled(id, st);
    }
}

void ControlStudio::SyncSelections(const std::vector<WindowListEntry>& wins,
                                   const std::vector<std::wstring>& presets,
                                   const UiStatusSnapshot& status) {
    if (selectedWinHwnd_ != nullptr) {
        size_t foundIdx = 0;
        if (FindWindowEntry(wins, selectedWinHwnd_, selectedWinPid_, selectedWinTid_, foundIdx)) {
            selectedWinIdx_ = foundIdx;
        } else {
            selectedWinIdx_ = 0;
            if (!wins.empty()) {
                selectedWinHwnd_ = wins[0].hwnd;
                selectedWinPid_ = wins[0].pid;
                selectedWinTid_ = wins[0].tid;
            } else {
                selectedWinHwnd_ = nullptr;
                selectedWinPid_ = 0;
                selectedWinTid_ = 0;
            }
        }
    } else if (!wins.empty()) {
        selectedWinIdx_ = 0;
        selectedWinHwnd_ = wins[0].hwnd;
        selectedWinPid_ = wins[0].pid;
        selectedWinTid_ = wins[0].tid;
    } else {
        selectedWinIdx_ = 0;
    }

    auto selectPreset = [&](const std::wstring& name) {
        auto it = std::find_if(presets.begin(), presets.end(), [&](const std::wstring& n) {
            return _wcsicmp(n.c_str(), name.c_str()) == 0;
        });
        if (it != presets.end()) selectedPresetIdx_ = static_cast<size_t>(it - presets.begin());
    };
    // Follow the active preset whenever it changes (startup, Load, Save As, Undo)...
    if (_wcsicmp(status.presetName.c_str(), lastActivePresetName_.c_str()) != 0) {
        lastActivePresetName_ = status.presetName;
        selectPreset(status.presetName);
    }
    // ...and return to it after a Save that was clicked while browsing another one.
    if (pendingPresetOpToken_ != 0 && status.presetOpToken >= pendingPresetOpToken_) {
        pendingPresetOpToken_ = 0;
        if (status.presetOpOk) selectPreset(status.presetName);
    }
    if (selectedPresetIdx_ >= presets.size()) selectedPresetIdx_ = 0;
}

DWORD WINAPI ControlStudio::ThreadProc(LPVOID param) {
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    {
        static_cast<ControlStudio*>(param)->Run();
    }
    winrt::uninit_apartment();
    return 0;
}

bool ControlStudio::CreateDeviceAndSwapChain(uint32_t w, uint32_t h) {
    ReleaseGraphics();
    DisplayCatalog cat;
    cat.Refresh();
    OutputInfo hdr{};
    OutputInfo uiOut{};
    bool hasHdr = cat.FindPrimaryHdr(hdr);
    bool hasUi = cat.FindSecondarySdr(hasHdr ? hdr.monitor : nullptr, uiOut);

    ComPtr<IDXGIFactory2> fac;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(fac.GetAddressOf())))) {
        return false;
    }

    ComPtr<IDXGIAdapter1> adapter;
    if (hasUi) {
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> a;
            if (fac->EnumAdapters1(i, a.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 d{};
            if (SUCCEEDED(a->GetDesc1(&d)) &&
                d.AdapterLuid.LowPart == uiOut.adapterLuid.LowPart &&
                d.AdapterLuid.HighPart == uiOut.adapterLuid.HighPart) {
                adapter = a;
                break;
            }
        }
    }

    D3D_FEATURE_LEVEL lv = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        adapter.Get(),
        adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION,
        dev_.GetAddressOf(), &lv, ctx_.GetAddressOf());
    if (FAILED(hr) || !dev_) return false;

    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = std::max(1u, w);
    d.Height = std::max(1u, h);
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.Scaling = DXGI_SCALING_STRETCH;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    if (FAILED(fac->CreateSwapChainForHwnd(dev_.Get(), hwnd_, &d, nullptr, nullptr, swapChain_.GetAddressOf()))) {
        ReleaseGraphics();
        return false;
    }
    fac->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);

    if (!ui_.Init(dev_.Get(), swapChain_.Get(), dpi_)) {
        ReleaseGraphics();
        return false;
    }
    return true;
}

void ControlStudio::ResizeSwapChain(uint32_t w, uint32_t h) {
    if (!swapChain_ || w == 0 || h == 0) return;
    ui_.ReleaseTarget();
    HRESULT hr = swapChain_->ResizeBuffers(2, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (FAILED(hr)) {
        CreateDeviceAndSwapChain(w, h);
        return;
    }
    ui_.RebuildTarget(swapChain_.Get(), dpi_);
    clientW_ = w;
    clientH_ = h;
    dirty_ = true;
}

void ControlStudio::ReleaseGraphics() noexcept {
    ui_.Shutdown();
    swapChain_.Reset();
    if (ctx_) {
        ctx_->ClearState();
        ctx_->Flush();
    }
    ctx_.Reset();
    dev_.Reset();
}

void ControlStudio::DrawFrame() {
    if (minimized_ || !swapChain_ || !dev_) return;
    UiStatusSnapshot st{};
    std::vector<WindowListEntry> wins;
    std::vector<std::wstring> presets;
    uint64_t panicEpoch = 0;
    ReadFreshSnapshot(st, wins, presets, panicEpoch);
    if (countdownStartPending_ && (st.countdownActive || panicEpoch != countdownPendingEpoch_ || QpcNowMs() > countdownPendingUntilMs_)) {
        countdownStartPending_ = false;
    }
    SyncSelections(wins, presets, st);
    view_.hasUndo = st.hasUndo;

    float scale = (dpi_ > 0.0f) ? (96.0f / dpi_) : 1.0f;
    float wDip = static_cast<float>(clientW_) * scale;
    float hDip = static_cast<float>(clientH_) * scale;
    float& sy = ActiveScrollY();
    sy = std::clamp(sy, 0.0f, ui_.MaxScroll(hDip));

    if (!ui_.Render(st, wins, selectedWinIdx_, presets, selectedPresetIdx_, wDip, hDip, sy, focusedId_, hoveredId_, view_, lastInputWasKeyboard_)) {
        CreateDeviceAndSwapChain(clientW_, clientH_);
        return;
    }
    sy = std::clamp(sy, 0.0f, ui_.MaxScroll(hDip));
    if (hoverRecheckPending_) {
        hoverRecheckPending_ = false;
        const UiControlId hit = ui_.HoverHitTest(lastMouseDipX_, lastMouseDipY_);
        if (hit != hoveredId_) {
            hoveredId_ = hit;
            if (!ui_.Render(st, wins, selectedWinIdx_, presets, selectedPresetIdx_, wDip, hDip, sy, focusedId_, hoveredId_, view_, lastInputWasKeyboard_)) {
                CreateDeviceAndSwapChain(clientW_, clientH_);
                return;
            }
        }
    }
    HRESULT hr = swapChain_->Present(1, 0);
    if (IsDeviceLostHr(hr)) {
        CreateDeviceAndSwapChain(clientW_, clientH_);
    }
    lastDrawMs_ = QpcNowMs();
    dirty_ = false;
}

bool ControlStudio::PromptSaveAsPreset(std::wstring& outName, bool& outReplace) {
    return ShowSaveAsDialog(hwnd_, outName, outReplace);
}

float ControlStudio::SliderValueAt(const UiControlItem& it, float xDip, bool fine) {
    float trL = 0.0f, trR = 0.0f;
    UiRenderer::ComputeSliderTrackBounds(it.rect, trL, trR, it.valueSplit, it.id == UiControlId::SldAplFloor);
    const float frac = std::clamp((xDip - trL) / std::max(1.0f, trR - trL), 0.0f, 1.0f);
    const double lo = DecimalOf(it.minVal);
    const double step = DecimalOf(it.step) * (fine ? 0.25 : 1.0);
    double offset = static_cast<double>(frac) * (DecimalOf(it.maxVal) - lo);
    if (step > 0.0) offset = std::round(offset / step) * step;
    return std::clamp(static_cast<float>(lo + offset), it.minVal, it.maxVal);
}

void ControlStudio::ApplySliderAt(const UiControlItem& it, float xDip, bool fine) {
    keyOrigin_.Reset();
    const float raw = SliderValueAt(it, xDip, fine);
    const SettingField field = SliderField(it.id);
    if (field == SettingField::None) return;
    HostCommand c = EditCommand(field, SettingOp::Set, raw);
    if (field == SettingField::DisplayPeak) {
        // Lowering Peak also lowers Limit; the host remembers both until the drag ends.
        c.type = HostCommandType::DragDisplayPeak;
        c.gestureId = peakDragId_;
    }
    SendCmd(std::move(c));
    dirty_ = true;
}

float ControlStudio::StepSliderValue(float val, float dirSteps, float step, float minVal, float maxVal) {
    // Off-step values, such as a matched 1499.25-nit peak, keep their offset.
    return std::clamp(static_cast<float>(DecimalOf(val) + static_cast<double>(dirSteps) * DecimalOf(step)), minVal, maxVal);
}

float ControlStudio::KeyboardSliderOrigin::Step(UiControlId id, float current, uint64_t currentBaselineRev, int quarterSteps,
                                                float step, float minVal, float maxVal) {
    // A host-side limit that moved the value, or a preset load or Undo even at the same value, starts a new run.
    if (!valid || id != sliderId || current != lastFloat || currentBaselineRev != baselineRev) {
        *this = { id, current, current, 0, true, currentBaselineRev };
    }
    quarterStepNetOffset += quarterSteps;
    constexpr float kNoLimit = std::numeric_limits<float>::max();
    const float next = (quarterStepNetOffset == 0)
        ? originFloat
        : StepSliderValue(originFloat, static_cast<float>(quarterStepNetOffset) * 0.25f, step, -kNoLimit, kNoLimit);
    const float clamped = std::clamp(next, minVal, maxVal);
    if (clamped != next) Reset(); // part of the step was lost, so the way back starts at the limit
    else lastFloat = next;
    return clamped;
}

float ControlStudio::KeyboardSliderOrigin::StepFromHost(AppSharedState& shared, const UiControlItem& it,
                                                        SettingField field, int quarterSteps) {
    float currentVal = 0.0f;
    uint64_t currentBaselineRev = 0;
    {
        std::lock_guard<std::mutex> lock(shared.mutex);
        currentVal = GetSettingValue(shared.settings, field);
        currentBaselineRev = shared.presetBaselineRevision;
    }
    return Step(it.id, currentVal, currentBaselineRev, quarterSteps, it.step, it.minVal, it.maxVal);
}

void ControlStudio::SetFocusedControl(UiControlId id) {
    if (id != focusedId_) keyOrigin_.Reset();
    focusedId_ = id;
}

void ControlStudio::StepFocusedSlider(int quarterSteps, bool toEdge, bool toMin) {
    if (focusedId_ == UiControlId::None) return;
    for (const auto& it : ui_.Items()) {
        if (it.id != focusedId_ || it.kind != UiControlKind::Slider || !it.enabled) continue;
        const SettingField field = SliderField(it.id);
        if (field == SettingField::None || !ControlEnabledNow(it.id)) return;
        float val = toMin ? it.minVal : it.maxVal;
        if (toEdge) {
            keyOrigin_.Reset();
        } else {
            // The host's value, not the drawn one: a preset change may not have been laid out yet.
            val = keyOrigin_.StepFromHost(*shared_, it, field, quarterSteps);
        }
        SendCmd(EditCommand(field, SettingOp::Set, val));
        lastInputWasKeyboard_ = true;
        dirty_ = true;
        return;
    }
}

bool ControlStudio::ControlEnabledNow(UiControlId id) const {
    UiStatusSnapshot st{};
    std::vector<WindowListEntry> wins;
    std::vector<std::wstring> presets;
    uint64_t panicEpoch = 0;
    ReadFreshSnapshot(st, wins, presets, panicEpoch);
    size_t sel = wins.size();
    if (!FindWindowEntry(wins, selectedWinHwnd_, selectedWinPid_, selectedWinTid_, sel)) sel = wins.size();
    return IsControlEnabledFresh(id, st, wins, sel, presets, st.hasUndo);
}

bool ControlStudio::CycleFocusedMask(int dir) {
    if (focusedId_ != UiControlId::BtnMaskPrev && focusedId_ != UiControlId::BtnMaskNext) return false;
    const auto& items = ui_.Items();
    if (std::none_of(items.begin(), items.end(), [this](const UiControlItem& it) { return it.id == focusedId_; })) {
        return false; // focus can outlive the page that held it
    }
    lastInputWasKeyboard_ = true;
    HandleControlClick(dir < 0 ? UiControlId::BtnMaskPrev : UiControlId::BtnMaskNext, nullptr);
    return true;
}

bool ControlStudio::CycleLearnRegion(int dir) {
    if (focusedId_ != UiControlId::LearnRegionMap) return false;
    UiStatusSnapshot st{};
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        st.learn = shared_->uiStatus.learn;
    }
    if (!st.learn.draft || st.learn.draft->regions.empty()) return false; // focus can outlive the review
    const auto n = static_cast<uint32_t>(st.learn.draft->regions.size());
    view_.learnRegion = (std::min(view_.learnRegion, n - 1) + (dir < 0 ? n - 1 : 1)) % n;
    lastInputWasKeyboard_ = true;
    dirty_ = true;
    return true;
}

void ControlStudio::MoveFocus(int dir) {
    lastInputWasKeyboard_ = true;
    const UiControlId next = UiRenderer::NextFocus(ui_.Items(), focusedId_, dir);
    if (next == UiControlId::None) return;
    SetFocusedControl(next);
    float hDip = static_cast<float>(clientH_) * (96.0f / std::max(1.0f, dpi_));
    for (const auto& it : ui_.Items()) {
        if (it.id != focusedId_ || it.isHeader) continue;
        float top = it.rect.top;
        float bot = it.rect.bottom;
        float visTop = ui_.BodyTop() + 4.0f;
        float visBot = ui_.BodyBottom() - 4.0f;
        if (top < visTop) {
            SetScrollY(ActiveScrollY() - (visTop - top), hDip);
        } else if (bot > visBot) {
            SetScrollY(ActiveScrollY() + (bot - visBot), hDip);
        }
        break;
    }
    dirty_ = true;
}

void ControlStudio::HandleControlClick(UiControlId id, const PressedGesture* gesture) {
    UiStatusSnapshot st{};
    std::vector<WindowListEntry> wins;
    std::vector<std::wstring> presets;
    uint64_t panicEpoch = 0;
    ReadFreshSnapshot(st, wins, presets, panicEpoch);

    // Full gesture intent verification against fresh state (before any fallback or selection sync).
    size_t selWinIdx = wins.size();
    bool hasExactSelWin = FindWindowEntry(wins, selectedWinHwnd_, selectedWinPid_, selectedWinTid_, selWinIdx);
    if (!hasExactSelWin) selWinIdx = wins.size();

    if (gesture) {
        if (!gesture->active || gesture->id != id || panicEpoch != gesture->panicEpoch) {
            return;
        }
        if (id == UiControlId::BtnStartHdr) {
            if (gesture->action == PrimaryActionKind::StartHdr || gesture->action == PrimaryActionKind::Switch) {
                if (!FindWindowEntry(wins, gesture->winHwnd, gesture->winPid, gesture->winTid, selWinIdx)) {
                    return; // Selected window vanished or identity changed — NEVER fall back to index 0!
                }
                hasExactSelWin = true;
            } else {
                if (gesture->attachId == 0 || !st.hasAttachedTarget || st.attachId != gesture->attachId) {
                    return;
                }
            }
            const auto freshPrimary = UiRenderer::ResolvePrimaryAction(st, wins, selWinIdx);
            if (freshPrimary.kind != gesture->action || !freshPrimary.enabled) {
                return;
            }
        } else if (id == UiControlId::BtnFocus5s) {
            if (gesture->countdownActive) {
                if (!st.countdownActive || gesture->countdownSeq == 0 || st.countdownSeq != gesture->countdownSeq) {
                    return; // Timer already expired or rotated — never re-arm or cancel a newer countdown!
                }
            } else if (st.countdownActive) {
                return;
            }
        } else if (id == UiControlId::BtnMatchDisplayPeak) {
            // Bound to the display that was named when the button was pressed.
            if (st.hasAttachedTarget != gesture->attached || (gesture->attached && st.attachId != gesture->attachId)) {
                return;
            }
            if (!gesture->attached &&
                !FindWindowEntry(wins, gesture->winHwnd, gesture->winPid, gesture->winTid, selWinIdx)) {
                return;
            }
        } else if (id == UiControlId::BtnScreenshot || id == UiControlId::BtnPauseResume) {
            if (gesture->attachId == 0 || !st.hasAttachedTarget || st.attachId != gesture->attachId) {
                return;
            }
        } else if (id == UiControlId::BtnShotOptions) {
            if (view_.shotOptionsOpen != gesture->shotDrawerOpen) {
                return;
            }
        } else if (!MaskIntentHolds(id, gesture->mask, st)) {
            return; // another file, list or image since the press
        }
    }

    if (!IsControlEnabledFresh(id, st, wins, selWinIdx, presets, st.hasUndo)) {
        return;
    }

    auto sendSimple = [&](HostCommandType t) {
        HostCommand c{};
        c.type = t;
        SendCmd(std::move(c));
    };
    auto sendStarter = [&](DisplayStarter starter) {
        HostCommand c{};
        c.type = HostCommandType::ApplyDisplayStarter;
        c.value = static_cast<float>(starter);
        SendCmd(std::move(c));
    };
    auto sendPresetOp = [&](HostCommand c) {
        c.presetOpToken = pendingPresetOpToken_ = ++presetOpToken_;
        SendCmd(std::move(c));
    };

    // Before the generic commands: an Invert edit must name its file, and Diagnostic View first leaves Mask Overlay.
    HostCommand edit{};
    const int learnRegion = gesture ? gesture->mask.learnRegion
        : st.learn.draft ? static_cast<int>(std::min<size_t>(view_.learnRegion, st.learn.draft->regions.size() - 1)) : -1;
    if (LearnCommandForClick(id, st, learnRegion, edit)) {
        if (id == UiControlId::BtnLearnHud || id == UiControlId::BtnLearnAdd) view_.learnRegion = 0;
        if (id == UiControlId::LearnRegionMap) view_.learnRegion = static_cast<uint32_t>(learnRegion);
        SendCmd(std::move(edit));
        dirty_ = true;
        return;
    }
    if (MaskCommandForClick(id, st, edit) || CommandForClick(id, edit)) {
        SendCmd(std::move(edit));
        dirty_ = true;
        return;
    }

    switch (id) {
    case UiControlId::BtnRefresh:
        sendSimple(HostCommandType::RefreshWindowList);
        break;
    case UiControlId::BtnWindowPrev:
        if (!wins.empty()) {
            const size_t base = (selWinIdx < wins.size()) ? selWinIdx : 0;
            selectedWinIdx_ = (base + wins.size() - 1) % wins.size();
            selectedWinHwnd_ = wins[selectedWinIdx_].hwnd;
            selectedWinPid_ = wins[selectedWinIdx_].pid;
            selectedWinTid_ = wins[selectedWinIdx_].tid;
        }
        break;
    case UiControlId::BtnWindowNext:
        if (!wins.empty()) {
            const size_t base = (selWinIdx < wins.size()) ? selWinIdx : (wins.size() - 1);
            selectedWinIdx_ = (base + 1) % wins.size();
            selectedWinHwnd_ = wins[selectedWinIdx_].hwnd;
            selectedWinPid_ = wins[selectedWinIdx_].pid;
            selectedWinTid_ = wins[selectedWinIdx_].tid;
        }
        break;
    case UiControlId::BtnStartHdr: {
        const auto action = UiRenderer::ResolvePrimaryAction(st, wins, selWinIdx);
        if (!action.enabled) break;
        if (action.kind == PrimaryActionKind::Retry) {
            HostCommand c{};
            c.type = HostCommandType::RetryCurrentTarget;
            c.attachId = gesture ? gesture->attachId : st.attachId;
            if (c.attachId == 0) break;
            SendCmd(std::move(c));
        } else if (action.kind == PrimaryActionKind::ResumeSdr) {
            HostCommand c{};
            c.type = HostCommandType::ResumeFromSdr;
            c.attachId = gesture ? gesture->attachId : st.attachId;
            if (c.attachId == 0) break;
            SendCmd(std::move(c));
        } else if (action.kind == PrimaryActionKind::RestartHdr) {
            HostCommand c{};
            c.type = HostCommandType::StartHdrTarget;
            c.targetHwnd = st.attachedHwnd;
            c.targetPid = st.attachedPid;
            c.targetTid = st.attachedTid;
            c.allowSdrForSmoke = false;
            if (c.targetHwnd) SendCmd(std::move(c));
        } else if (selWinIdx < wins.size()) {
            HostCommand c{};
            c.type = HostCommandType::StartHdrTarget;
            c.targetHwnd = wins[selWinIdx].hwnd;
            c.targetPid = wins[selWinIdx].pid;
            c.targetTid = wins[selWinIdx].tid;
            c.allowSdrForSmoke = false;
            SendCmd(std::move(c));
        }
        break;
    }
    case UiControlId::BtnFocus5s: {
        const bool wantCancel = gesture ? gesture->countdownActive : st.countdownActive;
        if (wantCancel) {
            const uint64_t seq = gesture ? gesture->countdownSeq : st.countdownSeq;
            if (seq == 0 || !st.countdownActive || st.countdownSeq != seq) break;
            countdownStartPending_ = false;
            HostCommand c{};
            c.type = HostCommandType::CancelForegroundCountdown;
            c.countdownSeq = seq;
            SendCmd(std::move(c));
        } else {
            const double nowMs = QpcNowMs();
            if (countdownStartPending_ &&
                (st.countdownActive || panicEpoch != countdownPendingEpoch_ || nowMs > countdownPendingUntilMs_)) {
                countdownStartPending_ = false;
            }
            if (st.countdownActive || countdownStartPending_) break;
            countdownStartPending_ = true;
            countdownPendingEpoch_ = panicEpoch;
            countdownPendingUntilMs_ = nowMs + 750.0;
            sendSimple(HostCommandType::StartForegroundCountdown);
        }
        break;
    }
    case UiControlId::BtnStop:
        countdownStartPending_ = false;
        sendSimple(HostCommandType::PanicHideAndDetach);
        break;
    case UiControlId::BtnPauseResume: {
        const uint64_t aid = gesture ? gesture->attachId : st.attachId;
        if (aid == 0) break;
        HostCommand c{};
        c.type = HostCommandType::ToggleOverlay;
        c.attachId = aid;
        SendCmd(std::move(c));
        break;
    }
    case UiControlId::BtnShotOptions:
        if (OnOutputShotsTab(view_)) break; // the same settings are already on this page
        view_.shotOptionsOpen = !view_.shotOptionsOpen;
        if (view_.shotOptionsOpen) {
            ActiveScrollY() = 0.0f;
        }
        break;
    case UiControlId::BtnTabBasic:
        view_.page = UiPage::Basic;
        break;
    case UiControlId::BtnTabAdvanced:
        view_.page = UiPage::Advanced;
        if (OnOutputShotsTab(view_)) view_.shotOptionsOpen = false;
        break;
    case UiControlId::BtnSubToneColor:
        view_.advTab = AdvancedSubTab::ToneColor;
        scrollAdvY_ = 0.0f;
        break;
    case UiControlId::BtnSubFilters:
        view_.advTab = AdvancedSubTab::Filters;
        scrollAdvY_ = 0.0f;
        break;
    case UiControlId::BtnSubEdgeDimming:
        view_.advTab = AdvancedSubTab::EdgeDimming;
        scrollAdvY_ = 0.0f;
        break;
    case UiControlId::BtnSubAnalysis:
        view_.advTab = AdvancedSubTab::Analysis;
        scrollAdvY_ = 0.0f;
        break;
    case UiControlId::BtnSubDelivery:
        view_.advTab = AdvancedSubTab::Delivery;
        view_.shotOptionsOpen = false;
        scrollAdvY_ = 0.0f;
        break;
    case UiControlId::BtnSubDiagnostics:
        view_.advTab = AdvancedSubTab::Diagnostics;
        scrollAdvY_ = 0.0f;
        break;
    case UiControlId::BtnVerifyTransport:
        sendSimple(HostCommandType::VerifyTransport);
        break;
    case UiControlId::BtnRetryHotkeys:
        sendSimple(HostCommandType::RetryHotkeys);
        break;
    case UiControlId::BtnStarterMiniLed:
        sendStarter(DisplayStarter::MiniLed);
        break;
    case UiControlId::BtnStarterOled:
        sendStarter(DisplayStarter::Oled);
        break;
    case UiControlId::BtnStarterReference:
        sendStarter(DisplayStarter::Reference);
        break;
    case UiControlId::BtnUndoStarter:
        sendSimple(HostCommandType::UndoLastChange);
        break;
    case UiControlId::BtnMatchEdgeWhite:
        sendSimple(HostCommandType::MatchEdgeWhite);
        break;
    case UiControlId::BtnMatchDisplayPeak: {
        HostCommand c{};
        c.type = HostCommandType::MatchDisplayPeak;
        if (st.hasAttachedTarget) {
            c.attachId = st.attachId;
        } else if (selWinIdx < wins.size()) {
            c.targetHwnd = wins[selWinIdx].hwnd;
            c.targetPid = wins[selWinIdx].pid;
            c.targetTid = wins[selWinIdx].tid;
        }
        SendCmd(std::move(c));
        break;
    }
    case UiControlId::BtnCompareSplit:
        sendSimple(HostCommandType::ToggleSplit);
        break;
    case UiControlId::ChkNativeBypass: {
        HostCommand c{};
        c.type = HostCommandType::SetExplicitNativeBypass;
        c.flag = !st.explicitNativeBypass;
        SendCmd(std::move(c));
        break;
    }
    case UiControlId::BtnScreenshot: {
        const uint64_t aid = gesture ? gesture->attachId : st.attachId;
        if (aid == 0 || !UiRenderer::CanScreenshotFromStatus(st, st.hasAttachedTarget)) break;
        HostCommand c{};
        c.type = HostCommandType::CaptureScreenshot;
        c.attachId = aid;
        SendCmd(std::move(c));
        break;
    }
    case UiControlId::BtnResetSessionMax:
        sendSimple(HostCommandType::ResetSessionMax);
        break;
    case UiControlId::BtnPresetPrev:
        if (!presets.empty()) selectedPresetIdx_ = (selectedPresetIdx_ + presets.size() - 1) % presets.size();
        break;
    case UiControlId::BtnPresetNext:
        if (!presets.empty()) selectedPresetIdx_ = (selectedPresetIdx_ + 1) % presets.size();
        break;
    case UiControlId::BtnPresetLoad:
        if (selectedPresetIdx_ < presets.size()) {
            HostCommand c{};
            c.type = HostCommandType::LoadPreset;
            c.text = presets[selectedPresetIdx_];
            sendPresetOp(std::move(c));
        }
        break;
    case UiControlId::BtnPresetSave: {
        const std::wstring activeName = st.presetName;
        if (_wcsicmp(activeName.c_str(), L"Default") == 0) {
            int ans = MessageBoxW(hwnd_, L"Save your startup preset?", L"Confirm Save",
                                  MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
            if (ans != IDYES) break;
        }
        HostCommand c{};
        c.type = HostCommandType::SavePreset;
        c.text = activeName;
        c.flag = true;         // replaces the active preset's own file
        c.onlyIfActive = true; // a Load that lands first must not redirect this Save
        sendPresetOp(std::move(c));
        break;
    }
    case UiControlId::BtnPresetSaveAs: {
        std::wstring newName;
        bool replace = false;
        if (PromptSaveAsPreset(newName, replace)) {
            HostCommand c{};
            c.type = HostCommandType::SavePreset;
            c.text = newName;
            c.flag = replace;
            sendPresetOp(std::move(c));
        }
        break;
    }
    case UiControlId::BtnRestoreDefaults:
        sendSimple(HostCommandType::RestoreDefaults);
        break;
    default:
        break;
    }
    dirty_ = true;
}

LRESULT CALLBACK ControlStudio::WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(l);
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(h, m, w, l);
    }
    auto* self = reinterpret_cast<ControlStudio*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (!self) return DefWindowProcW(h, m, w, l);

    auto pxToDip = [&](int px) { return static_cast<float>(px) * (96.0f / std::max(1.0f, self->dpi_)); };
    auto viewHDip = [&]() { return static_cast<float>(self->clientH_) * (96.0f / std::max(1.0f, self->dpi_)); };

    switch (m) {
    case kMsgStudioNotify:
        self->dirty_ = true;
        return 0;

    case WM_SIZE:
        if (w == SIZE_MINIMIZED) {
            self->minimized_ = true;
        } else {
            self->minimized_ = false;
            UINT nw = LOWORD(l), nh = HIWORD(l);
            if (nw > 0 && nh > 0) self->ResizeSwapChain(nw, nh);
        }
        return 0;

    case WM_DPICHANGED: {
        self->dpi_ = static_cast<float>(HIWORD(w));
        auto* sug = reinterpret_cast<RECT*>(l);
        SetWindowPos(h, nullptr, sug->left, sug->top, sug->right - sug->left, sug->bottom - sug->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        if (!self->shared_->testHiddenStudioOnDisplay2.load(std::memory_order_acquire)) {
            self->ApplyWindowIcons(HIWORD(w));
        }
        if (self->swapChain_) {
            self->ui_.RebuildTarget(self->swapChain_.Get(), self->dpi_);
        }
        self->dirty_ = true;
        return 0;
    }

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(l);
        float s = self->dpi_ / 96.0f;
        RECT min{ 0, 0, static_cast<LONG>(540.0f * s), static_cast<LONG>(420.0f * s) };
        AdjustWindowRectExForDpi(&min, WS_OVERLAPPEDWINDOW, FALSE, 0, static_cast<UINT>(std::max(96.0f, self->dpi_)));
        mmi->ptMinTrackSize.x = min.right - min.left;
        mmi->ptMinTrackSize.y = min.bottom - min.top;
        return 0;
    }

    case WM_MOUSEMOVE: {
        self->lastInputWasKeyboard_ = false;
        if (!self->mouseTracking_) {
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, h, 0 };
            if (TrackMouseEvent(&tme)) self->mouseTracking_ = true;
        }
        float x = pxToDip(static_cast<short>(LOWORD(l)));
        float y = pxToDip(static_cast<short>(HIWORD(l)));
        self->lastMouseDipX_ = x;
        self->lastMouseDipY_ = y;
        self->hoverRecheckPending_ = false;
        if (self->draggingScrollbar_ && self->ui_.HasScrollbar()) {
            const auto& tr = self->ui_.ScrollTrackRect();
            const auto& th = self->ui_.ScrollThumbRect();
            const float thumbH = th.bottom - th.top;
            const float span = std::max(1.0f, (tr.bottom - tr.top - 4.0f) - thumbH);
            const float frac = std::clamp((y - self->scrollDragGrabOffset_ - (tr.top + 2.0f)) / span, 0.0f, 1.0f);
            self->SetScrollY(frac * self->ui_.MaxScroll(viewHDip()), viewHDip());
        } else if (self->draggingId_ != UiControlId::None) {
            self->ApplySliderAt(self->draggingItem_, x, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
        } else {
            self->hoveredId_ = self->ui_.HoverHitTest(x, y);
            self->dirty_ = true;
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        self->mouseTracking_ = false;
        self->hoverRecheckPending_ = false;
        if (self->hoveredId_ != UiControlId::None) {
            self->hoveredId_ = UiControlId::None;
            self->dirty_ = true;
        }
        return 0;

    case WM_LBUTTONDOWN: {
        float x = pxToDip(static_cast<short>(LOWORD(l)));
        float y = pxToDip(static_cast<short>(HIWORD(l)));

        // Scrollbar track / thumb interaction
        if (self->ui_.HasScrollbar() && PtInRectF(self->ui_.ScrollTrackRect(), x, y)) {
            const auto& tr = self->ui_.ScrollTrackRect();
            const auto& th = self->ui_.ScrollThumbRect();
            if (PtInRectF(th, x, y)) {
                self->draggingScrollbar_ = true;
                self->scrollDragGrabOffset_ = y - th.top;
                SetCapture(h);
            } else {
                const float thumbH = th.bottom - th.top;
                const float span = std::max(1.0f, (tr.bottom - tr.top - 4.0f) - thumbH);
                const float frac = std::clamp((y - thumbH * 0.5f - (tr.top + 2.0f)) / span, 0.0f, 1.0f);
                self->SetScrollY(frac * self->ui_.MaxScroll(viewHDip()), viewHDip());
            }
            return 0;
        }

        UiControlItem item{};
        UiControlId id = self->ui_.HitTest(x, y, &item);
        if (id != UiControlId::None) {
            self->SetFocusedControl(id);
            if (item.kind == UiControlKind::Slider && !UiRenderer::SliderTrackHit(item, x)) {
                self->dirty_ = true; // a click on the label or value only selects the row
            } else if (item.kind == UiControlKind::Slider && !self->ControlEnabledNow(id)) {
                self->dirty_ = true; // became unavailable after it was drawn
            } else if (item.kind == UiControlKind::Slider) {
                ++self->peakDragId_;
                self->draggingId_ = id;
                self->draggingItem_ = item;
                {
                    std::lock_guard<std::mutex> lock(self->shared_->mutex);
                    self->dragStartSettings_ = self->shared_->settings;
                    self->hasDragStart_ = true;
                }
                SetCapture(h);
                self->ApplySliderAt(item, x, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            } else {
                // Release-to-activate: capture complete gesture intent bound to current fresh state.
                UiStatusSnapshot st{};
                std::vector<WindowListEntry> wins;
                std::vector<std::wstring> presets;
                uint64_t panicEpoch = 0;
                self->ReadFreshSnapshot(st, wins, presets, panicEpoch);
                size_t selIdx = wins.size();
                if (!ControlStudio::FindWindowEntry(wins, self->selectedWinHwnd_, self->selectedWinPid_, self->selectedWinTid_, selIdx)) {
                    selIdx = wins.size();
                }
                if (!ControlStudio::IsControlEnabledFresh(id, st, wins, selIdx, presets, st.hasUndo)) {
                    return 0;
                }
                const auto primary = UiRenderer::ResolvePrimaryAction(st, wins, selIdx);
                PressedGesture g{};
                g.active = true;
                g.id = id;
                g.action = primary.kind;
                if (selIdx < wins.size()) {
                    g.winHwnd = wins[selIdx].hwnd;
                    g.winPid = wins[selIdx].pid;
                    g.winTid = wins[selIdx].tid;
                } else if (id == UiControlId::BtnStartHdr && primary.kind == PrimaryActionKind::RestartHdr) {
                    g.winHwnd = st.attachedHwnd;
                    g.winPid = st.attachedPid;
                    g.winTid = st.attachedTid;
                }
                g.attachId = st.attachId;
                g.countdownSeq = st.countdownSeq;
                g.countdownActive = st.countdownActive;
                g.panicEpoch = panicEpoch;
                g.shotDrawerOpen = self->view_.shotOptionsOpen;
                g.attached = st.hasAttachedTarget;
                g.mask = MaskIntentOf(st);
                if (item.kind == UiControlKind::RegionMap) g.mask.learnRegion = UiRenderer::LearnRegionAt(item, st.learn, x, y);
                self->pressedId_ = id;
                self->pressedRect_ = item.rect;
                self->pressedGesture_ = g;
                SetCapture(h);
            }
        } else {
            // Allow clicking disabled controls to show their reason in keyboard/focus help bar
            UiControlItem hItem{};
            UiControlId hid = self->ui_.HoverHitTest(x, y, &hItem);
            if (hid != UiControlId::None) {
                self->SetFocusedControl(hid);
                self->dirty_ = true;
            }
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        float x = pxToDip(static_cast<short>(LOWORD(l)));
        float y = pxToDip(static_cast<short>(HIWORD(l)));
        if (self->draggingScrollbar_) {
            self->draggingScrollbar_ = false;
            ReleaseCapture();
            return 0;
        }
        if (self->draggingId_ != UiControlId::None) {
            self->draggingId_ = UiControlId::None;
            self->hasDragStart_ = false;
            ReleaseCapture();
            return 0;
        }
        if (self->pressedId_ != UiControlId::None) {
            const UiControlId pid = self->pressedId_;
            const PressedGesture g = self->pressedGesture_;
            self->pressedId_ = UiControlId::None;
            self->pressedGesture_ = {};
            ReleaseCapture();
            // Fresh geometry hit test inside the same control (drag-away cancels),
            // followed by fresh snapshot/gesture intent validation in HandleControlClick.
            UiControlItem item{};
            const UiControlId hitNow = self->ui_.HitTest(x, y, &item);
            bool sameSpot = hitNow == pid && item.enabled;
            if (sameSpot && item.kind == UiControlKind::RegionMap) {
                UiStatusSnapshot st{};
                {
                    std::lock_guard<std::mutex> lock(self->shared_->mutex);
                    st.learn = self->shared_->uiStatus.learn;
                }
                sameSpot = g.mask.learnRegion >= 0 && UiRenderer::LearnRegionAt(item, st.learn, x, y) == g.mask.learnRegion;
            }
            if (sameSpot) {
                self->HandleControlClick(pid, &g);
            }
            return 0;
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        self->draggingScrollbar_ = false;
        self->draggingId_ = UiControlId::None;
        self->pressedId_ = UiControlId::None;
        self->pressedGesture_ = {};
        self->hasDragStart_ = false;
        return 0;

    case WM_MOUSEWHEEL: {
        self->lastInputWasKeyboard_ = false;
        short delta = GET_WHEEL_DELTA_WPARAM(w);
        self->SetScrollY(self->ActiveScrollY() - (static_cast<float>(delta) / 120.0f) * 42.0f, viewHDip());
        POINT pt{};
        RECT cr{};
        if (GetCursorPos(&pt) && ScreenToClient(h, &pt) && GetClientRect(h, &cr) && PtInRect(&cr, pt)) {
            self->lastMouseDipX_ = pxToDip(pt.x);
            self->lastMouseDipY_ = pxToDip(pt.y);
            self->hoverRecheckPending_ = true;
        } else {
            self->hoveredId_ = UiControlId::None;
            self->hoverRecheckPending_ = false;
        }
        return 0;
    }

    case WM_KEYDOWN: {
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (w == VK_ESCAPE) {
            if (self->draggingId_ != UiControlId::None) {
                self->draggingId_ = UiControlId::None;
                const SettingField field = SliderField(self->draggingItem_.id);
                if (field == SettingField::DisplayPeak) {
                    HostCommand c{};
                    c.type = HostCommandType::DragDisplayPeak;
                    c.gestureId = self->peakDragId_;
                    c.flag = true; // cancel: restore Peak and Limit together
                    self->SendCmd(std::move(c));
                    self->hasDragStart_ = false;
                } else if (self->hasDragStart_ && field != SettingField::None) {
                    self->SendCmd(EditCommand(field, SettingOp::Set,
                                              GetSettingValue(self->dragStartSettings_, field)));
                    self->hasDragStart_ = false;
                }
                ReleaseCapture();
                self->dirty_ = true;
            } else if (self->pressedId_ != UiControlId::None) {
                self->pressedId_ = UiControlId::None;
                self->pressedGesture_ = {};
                ReleaseCapture();
            }
            return 0;
        }
        if (w == VK_PRIOR) {
            const float pageStep = std::max(80.0f, (self->ui_.BodyBottom() - self->ui_.BodyTop()) * 0.85f);
            self->SetScrollY(self->ActiveScrollY() - pageStep, viewHDip());
            return 0;
        }
        if (w == VK_NEXT) {
            const float pageStep = std::max(80.0f, (self->ui_.BodyBottom() - self->ui_.BodyTop()) * 0.85f);
            self->SetScrollY(self->ActiveScrollY() + pageStep, viewHDip());
            return 0;
        }
        if (w == VK_TAB) {
            self->MoveFocus(shift ? -1 : 1);
            return 0;
        }
        if ((w == VK_LEFT || w == VK_RIGHT) && self->CycleFocusedMask(w == VK_LEFT ? -1 : 1)) return 0;
        if ((w == VK_LEFT || w == VK_RIGHT) && self->CycleLearnRegion(w == VK_LEFT ? -1 : 1)) return 0;
        if (w == VK_LEFT) {
            self->StepFocusedSlider(shift ? -1 : -4, false, false);
            return 0;
        }
        if (w == VK_RIGHT) {
            self->StepFocusedSlider(shift ? 1 : 4, false, false);
            return 0;
        }
        if (w == VK_HOME) {
            self->StepFocusedSlider(0, true, true);
            return 0;
        }
        if (w == VK_END) {
            self->StepFocusedSlider(0, true, false);
            return 0;
        }
        if ((w == VK_RETURN || w == VK_SPACE) && self->focusedId_ != UiControlId::None) {
            self->lastInputWasKeyboard_ = true;
            // Re-evaluate enabled state and action against the FRESH shared_ snapshot (not stale rendered items).
            bool present = false; // focus can outlive the page that held it
            bool isSlider = false;
            for (const auto& it : self->ui_.Items()) {
                if (it.id == self->focusedId_) {
                    present = true;
                    isSlider = (it.kind == UiControlKind::Slider);
                    break;
                }
            }
            if (present && !isSlider) {
                self->HandleControlClick(self->focusedId_, nullptr);
            }
            return 0;
        }
        return 0;
    }

    case WM_CLOSE:
        self->shared_->stopFlag.store(true, std::memory_order_release);
        self->shared_->hostVisible.store(false, std::memory_order_release);
        if (HWND overlay = self->shared_->overlayHwnd.load(std::memory_order_acquire)) {
            ShowWindowAsync(overlay, SW_HIDE);
        }
        if (HWND host = self->shared_->hostHwnd.load(std::memory_order_acquire)) {
            PostMessageW(host, kMsgHostPanic, 0, 0);
        }
        if (self->shared_->stopEvent) SetEvent(self->shared_->stopEvent);
        DestroyWindow(h);
        return 0;

    case WM_DESTROY:
        self->hwnd_ = nullptr;
        self->shared_->studioHwnd.store(nullptr, std::memory_order_release);
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(h, m, w, l);
    }
}

void ControlStudio::Run() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = &ControlStudio::WndProc;
    wc.lpszClassName = kStudioClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = static_cast<HICON>(LoadImageW(
        wc.hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageW(
        wc.hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    RegisterClassExW(&wc);

    DisplayCatalog cat;
    cat.Refresh();
    OutputInfo hdr{};
    OutputInfo uiOut{};
    bool hasHdr = cat.FindPrimaryHdr(hdr);
    bool hasUi = cat.FindSecondarySdr(hasHdr ? hdr.monitor : nullptr, uiOut);

    dpi_ = hasUi ? static_cast<float>(uiOut.dpiX) : 96.0f;
    float s = dpi_ / 96.0f;
    int targetW = static_cast<int>(960.0f * s);
    int targetH = static_cast<int>(760.0f * s);
    int posX = CW_USEDEFAULT;
    int posY = CW_USEDEFAULT;

    if (hasUi) {
        RECT work = uiOut.workRect;
        targetW = std::min(targetW, static_cast<int>(work.right - work.left - 32));
        targetH = std::min(targetH, static_cast<int>(work.bottom - work.top - 32));
        posX = work.left + 24;
        posY = work.top + 24;
    }

    const bool testHidden = shared_->testHiddenStudioOnDisplay2.load(std::memory_order_acquire);
    if (testHidden && !hasUi) {
        shared_->studioInitFailed.store(true, std::memory_order_release);
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
        shared_->stopFlag.store(true, std::memory_order_release);
        if (shared_->stopEvent) SetEvent(shared_->stopEvent);
        return;
    }

    DWORD exStyle = 0;
    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    int winW = 0;
    int winH = 0;
    if (testHidden) {
        exStyle = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
        style = WS_POPUP;
        posX = uiOut.workRect.left + 16;
        posY = uiOut.workRect.top + 16;
        winW = 64;
        winH = 32;
    } else {
        RECT wr{ 0, 0, targetW, targetH };
        AdjustWindowRectExForDpi(&wr, WS_OVERLAPPEDWINDOW, FALSE, 0, static_cast<UINT>(dpi_));
        winW = wr.right - wr.left;
        winH = wr.bottom - wr.top;
    }

    if (shared_->stopFlag.load(std::memory_order_acquire)) {
        return;
    }

    hwnd_ = CreateWindowExW(
        exStyle, kStudioClass, L"WGC HDR Inverse Tone Mapper Studio",
        style,
        posX, posY, winW, winH,
        nullptr, nullptr, GetModuleHandleW(nullptr), this);
    if (!hwnd_) {
        shared_->studioInitFailed.store(true, std::memory_order_release);
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
        shared_->stopFlag.store(true, std::memory_order_release);
        if (shared_->stopEvent) SetEvent(shared_->stopEvent);
        return;
    }

    UINT actualDpi = GetDpiForWindow(hwnd_);
    if (actualDpi > 0) dpi_ = static_cast<float>(actualDpi);
    if (!testHidden) {
        ApplyWindowIcons(static_cast<UINT>(dpi_));
    }

    shared_->studioHwnd.store(hwnd_, std::memory_order_release);
    RECT cr{};
    GetClientRect(hwnd_, &cr);
    clientW_ = static_cast<uint32_t>(std::max<LONG>(1, cr.right - cr.left));
    clientH_ = static_cast<uint32_t>(std::max<LONG>(1, cr.bottom - cr.top));

    if (!CreateDeviceAndSwapChain(clientW_, clientH_)) {
        shared_->studioInitFailed.store(true, std::memory_order_release);
        shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
        shared_->stopFlag.store(true, std::memory_order_release);
        if (shared_->stopEvent) SetEvent(shared_->stopEvent);
        ReleaseGraphics();
        shared_->studioHwnd.store(nullptr, std::memory_order_release);
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        ReleaseWindowIcons();
        return;
    }

    HostCommand initCmd{};
    initCmd.type = HostCommandType::RefreshWindowList;
    SendCmd(std::move(initCmd));

    if (shared_->stopFlag.load(std::memory_order_acquire)) {
        ReleaseGraphics();
        if (hwnd_ && IsWindow(hwnd_)) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        shared_->studioHwnd.store(nullptr, std::memory_order_release);
        ReleaseWindowIcons();
        return;
    }

    HANDLE waits[2] = { shared_->stopEvent, wakeEvent_ };
    bool quitting = false;
    while (!quitting && !shared_->stopFlag.load(std::memory_order_acquire)) {
        const bool injectedWaitFail = shared_->testInjectStudioWaitFailOnce.exchange(false, std::memory_order_acq_rel);
        DWORD r = injectedWaitFail
            ? WAIT_FAILED
            : MsgWaitForMultipleObjectsEx(2, waits, 60, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (r == WAIT_FAILED) {
            (injectedWaitFail ? shared_->injectedErrorCount : shared_->errorCount)
                .fetch_add(1, std::memory_order_relaxed);
            shared_->studioInitFailed.store(true, std::memory_order_release);
            shared_->stopFlag.store(true, std::memory_order_release);
            if (shared_->stopEvent) SetEvent(shared_->stopEvent);
            break;
        }
        if (r == WAIT_OBJECT_0) break;
        if (r == WAIT_OBJECT_0 + 2) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    quitting = true;
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        double nowMs = QpcNowMs();
        bool telemDue = (nowMs - lastTelemetryDrawMs_ >= 250.0);
        bool dragDue = dirty_ && (nowMs - lastDrawMs_ >= 16.0);
        if (!minimized_ && hwnd_ && (dragDue || telemDue)) {
            DrawFrame();
            if (telemDue) lastTelemetryDrawMs_ = nowMs;
        }
    }

    ReleaseGraphics();
    if (hwnd_ && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    shared_->studioHwnd.store(nullptr, std::memory_order_release);
    ReleaseWindowIcons();
}

} // namespace wgc_itm
