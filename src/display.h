#pragma once

#include "common.h"

namespace wgc_itm {

struct GeometryEval {
    bool valid = false;
    std::wstring reason;
    OutputInfo output{};
    RECT clientScreenRect{};
    RECT extendedBounds{};
    RECT windowRect{};
    int cropX = 0;
    int cropY = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t contentW = 0;
    uint32_t contentH = 0;
};

enum class ForegroundVerdict : uint32_t {
    AllowTarget = 0,
    AllowOffMonitorStudio,
    AllowOffMonitorOther,
    DenyNullOrUninspectable,
    DenyShellClass,
    DenyTargetMonitorOther,
    DenyMoveSizeOrMenu,
    DenyDesktopOrLock,
    DenyTargetMonitorStudio // Control Studio is focused on the target's own display
};

struct ObstructionResult {
    bool clear = true;
    std::wstring reason;
    HWND obstructingHwnd = nullptr;
};

class DisplayCatalog {
public:
    // A nonzero test value replaces every reported peak (negative: not reported).
    bool Refresh(float testReportedPeakNits = 0.0f);
    const std::vector<OutputInfo>& Outputs() const { return outputs_; }
    bool FindByMonitor(HMONITOR mon, OutputInfo& out) const;
    bool FindByDeviceName(const wchar_t* name, OutputInfo& out) const;
    bool FindPrimaryHdr(OutputInfo& out) const;
    bool FindSecondarySdr(HMONITOR excludeMon, OutputInfo& out) const;
    static bool QuerySdrWhiteLevel(const wchar_t* gdiDeviceName, uint32_t& outLevel, bool& outAmbiguous);
    static bool QueryOutputDpi(HMONITOR mon, uint32_t& dpiX, uint32_t& dpiY);
    static bool GetExtendedFrameBounds(HWND hwnd, RECT& outRect);
    static bool IsWindowCloaked(HWND hwnd);
    static bool GetExeBaseName(DWORD pid, std::wstring& outBase);
    static bool PickSafeSmokeCorner(const OutputInfo& display2, const OutputInfo* display1,
                                    uint32_t width, uint32_t height, RECT& outRect);

private:
    std::vector<OutputInfo> outputs_;
};

class WindowTracker {
public:
    static bool IsTargetAlive(const TargetIdentity& target);
    static bool CaptureIdentity(HWND hwnd, TargetIdentity& out);
    static void EnumerateEligibleWindows(const DisplayCatalog& catalog, HWND studioHwnd,
                                         std::vector<WindowListEntry>& outList);
    // Re-reads which display each listed window is on, without re-enumerating or reordering.
    static void RefreshWindowOutputs(const DisplayCatalog& catalog, std::vector<WindowListEntry>& list);
    static bool FindWindowOutput(const DisplayCatalog& catalog, HWND hwnd, RECT& outClientRect, OutputInfo& out);
    static bool IsWindowEligibleForStart(HWND hwnd, HWND studioHwnd, HWND overlayHwnd, HWND hostHwnd,
                                         std::wstring& outReason);
    static bool EvaluateGeometry(const DisplayCatalog& catalog, HWND targetHwnd,
                                 uint32_t wgcContentW, uint32_t wgcContentH,
                                 bool allowSdrOutput, GeometryEval& out);
    // [P0-1] Monitor-scoped Display-2 foreground policy.
    static ForegroundVerdict EvaluateForeground(HWND targetHwnd, HWND studioHwnd,
                                                HMONITOR targetMonitor, const RECT& targetMonitorRect,
                                                HWND fgOverride = nullptr,
                                                bool useOverride = false);
    static ObstructionResult CheckObstruction(HWND targetHwnd, HWND overlayHwnd, HWND studioHwnd,
                                              const RECT& targetClientRect, const RECT& studioRect);
    static bool IsSystemOrShellClass(const wchar_t* className);
    static bool IsInputDesktopActive();
    static bool ComputeCropForContentSize(HWND targetHwnd, const RECT& clientScreenRect,
                                        uint32_t contentW, uint32_t contentH,
                                        int& outCropX, int& outCropY, std::wstring& outErr);
    static bool VerifyTargetMonitorMatch(const OutputInfo& out, bool allowSdrOutput, std::wstring& outReason);
    static HWND FindNormalInsertAfter(HWND targetHwnd, HWND overlayHwnd, bool& outAlreadyAdjacent);
};

} // namespace wgc_itm
