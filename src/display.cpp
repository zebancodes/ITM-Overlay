#include "display.h"

#include <shellscalingapi.h>
#include <cwctype>

namespace wgc_itm {

namespace {

bool IsRectEmptyStrict(const RECT& r) {
    return r.right <= r.left || r.bottom <= r.top;
}

bool GetMonitorWorkArea(HMONITOR mon, RECT& outWork) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;
    outWork = mi.rcWork;
    return true;
}

bool RectContainsRect(const RECT& outer, const RECT& inner) {
    return inner.left >= outer.left && inner.top >= outer.top &&
           inner.right <= outer.right && inner.bottom <= outer.bottom;
}

bool EqualsInsensitive(const wchar_t* a, const wchar_t* b) {
    if (!a || !b) return false;
    return _wcsicmp(a, b) == 0;
}

bool IsTransparentLayeredFull(HWND hwnd) {
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (!(ex & WS_EX_LAYERED)) return false;
    COLORREF crKey = 0;
    BYTE alpha = 255;
    DWORD flags = 0;
    if (GetLayeredWindowAttributes(hwnd, &crKey, &alpha, &flags)) {
        if ((flags & LWA_ALPHA) && alpha == 0) return true;
    }
    return false;
}

using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);

} // namespace

bool DisplayCatalog::QuerySdrWhiteLevel(const wchar_t* gdiDeviceName, uint32_t& outLevel, bool& outAmbiguous) {
    outLevel = 0;
    outAmbiguous = false;
    if (!gdiDeviceName || !*gdiDeviceName) return false;

    for (int attempt = 0; attempt < 3; ++attempt) {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        LONG rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (rc != ERROR_SUCCESS) return false;

        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (rc == ERROR_INSUFFICIENT_BUFFER) continue;
        if (rc != ERROR_SUCCESS) return false;

        uint32_t matches = 0;
        uint32_t sourcePaths = 0; // every clone path, whether or not its white query works
        uint32_t levelFound = 0;
        for (UINT32 i = 0; i < pathCount; ++i) {
            const auto& p = paths[i];
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
            src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src.header.size = sizeof(src);
            src.header.adapterId = p.sourceInfo.adapterId;
            src.header.id = p.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;
            if (wcscmp(gdiDeviceName, src.viewGdiDeviceName) != 0) continue;
            ++sourcePaths;

            DISPLAYCONFIG_SDR_WHITE_LEVEL wl{};
            wl.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            wl.header.size = sizeof(wl);
            wl.header.adapterId = p.targetInfo.adapterId;
            wl.header.id = p.targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&wl.header) == ERROR_SUCCESS && wl.SDRWhiteLevel > 0) {
                ++matches;
                levelFound = wl.SDRWhiteLevel;
            }
        }
        if (sourcePaths > 1 || matches > 1) {
            outAmbiguous = true;
            return false;
        }
        if (matches == 1) {
            outLevel = levelFound;
            return true;
        }
        return false;
    }
    return false;
}

bool DisplayCatalog::QueryOutputDpi(HMONITOR mon, uint32_t& dpiX, uint32_t& dpiY) {
    dpiX = 96;
    dpiY = 96;
    if (!mon) return false;
    static const GetDpiForMonitorFn fn = []() -> GetDpiForMonitorFn {
        HMODULE shcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!shcore) return nullptr;
        return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
    }();
    if (!fn) return false;
    UINT x = 96, y = 96;
    if (SUCCEEDED(fn(mon, 0 /* MDT_EFFECTIVE_DPI */, &x, &y)) && x > 0 && y > 0) {
        dpiX = x;
        dpiY = y;
        return true;
    }
    return false;
}

bool DisplayCatalog::GetExtendedFrameBounds(HWND hwnd, RECT& outRect) {
    outRect = {};
    if (!hwnd || !IsWindow(hwnd)) return false;
    HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &outRect, sizeof(outRect));
    if (SUCCEEDED(hr) && !IsRectEmptyStrict(outRect)) return true;
    if (GetWindowRect(hwnd, &outRect) && !IsRectEmptyStrict(outRect)) return true;
    return false;
}

bool DisplayCatalog::IsWindowCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
    }
    return false;
}

bool DisplayCatalog::GetExeBaseName(DWORD pid, std::wstring& outBase) {
    outBase.clear();
    if (pid == 0) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    std::wstring buf(1024, L'\0');
    DWORD len = static_cast<DWORD>(buf.size());
    bool ok = QueryFullProcessImageNameW(h, 0, buf.data(), &len) != FALSE && len > 0;
    CloseHandle(h);
    if (!ok) return false;
    buf.resize(len);
    size_t slash = buf.find_last_of(L"\\/");
    outBase = (slash != std::wstring::npos) ? buf.substr(slash + 1) : buf;
    // Immediately discard full path buffer
    std::fill(buf.begin(), buf.end(), L'\0');
    return !outBase.empty();
}

bool DisplayCatalog::Refresh(float testReportedPeakNits) {
    outputs_.clear();
    ComPtr<IDXGIFactory1> fac;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(fac.GetAddressOf())))) {
        return false;
    }

    for (UINT ai = 0;; ++ai) {
        ComPtr<IDXGIAdapter1> adapter;
        if (fac->EnumAdapters1(ai, adapter.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 ad{};
        if (FAILED(adapter->GetDesc1(&ad))) continue;

        for (UINT oi = 0;; ++oi) {
            ComPtr<IDXGIOutput> rawOut;
            if (adapter->EnumOutputs(oi, rawOut.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
            ComPtr<IDXGIOutput6> out6;
            if (FAILED(rawOut.As(&out6))) continue;

            DXGI_OUTPUT_DESC1 od{};
            if (FAILED(out6->GetDesc1(&od))) continue;
            if (!od.AttachedToDesktop) continue;

            OutputInfo info{};
            info.monitor = od.Monitor;
            info.adapterLuid = ad.AdapterLuid;
            info.deviceName = od.DeviceName;
            info.desktopRect = od.DesktopCoordinates;
            if (!GetMonitorWorkArea(od.Monitor, info.workRect)) {
                info.workRect = od.DesktopCoordinates;
            }
            QueryOutputDpi(od.Monitor, info.dpiX, info.dpiY);
            info.dxgiColorSpace = static_cast<uint32_t>(od.ColorSpace);
            info.isHdr = (od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) ||
                         (od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
            const float reportedPeak = (testReportedPeakNits != 0.0f) ? testReportedPeakNits : od.MaxLuminance;
            info.hasMaxLuminance = std::isfinite(reportedPeak) && reportedPeak > 0.0f;
            info.rawMaxLuminance = info.hasMaxLuminance ? reportedPeak : 0.0f;
            info.maxFullFrameLuminance = (std::isfinite(od.MaxFullFrameLuminance) && od.MaxFullFrameLuminance > 0.0f)
                ? od.MaxFullFrameLuminance : 0.0f;
            info.adapterIdx = ai;
            info.outputIdx = oi;

            uint32_t level = 0;
            bool ambig = false;
            if (QuerySdrWhiteLevel(od.DeviceName, level, ambig)) {
                info.sdrWhiteLevel = level;
                info.sdrWhiteNits = static_cast<float>(level) * 0.08f;
                info.validWhite = (level >= 500u && level <= 10000u);
            } else {
                info.sdrWhiteLevel = 0;
                info.sdrWhiteNits = 0.0f;
                info.validWhite = false;
                info.ambiguousPath = ambig;
            }

            outputs_.push_back(std::move(info));
        }
    }
    return !outputs_.empty();
}

bool DisplayCatalog::FindByMonitor(HMONITOR mon, OutputInfo& out) const {
    for (const auto& o : outputs_) {
        if (o.monitor == mon) {
            out = o;
            return true;
        }
    }
    return false;
}

bool DisplayCatalog::FindByDeviceName(const wchar_t* name, OutputInfo& out) const {
    if (!name) return false;
    for (const auto& o : outputs_) {
        if (EqualsInsensitive(o.deviceName.c_str(), name)) {
            out = o;
            return true;
        }
    }
    return false;
}

bool DisplayCatalog::FindPrimaryHdr(OutputInfo& out) const {
    for (const auto& o : outputs_) {
        if (o.isHdr) {
            out = o;
            return true;
        }
    }
    return false;
}

bool DisplayCatalog::FindSecondarySdr(HMONITOR excludeMon, OutputInfo& out) const {
    // Prefer an explicit non-HDR output separate from excludeMon
    for (const auto& o : outputs_) {
        if (!o.isHdr && o.monitor != excludeMon) {
            out = o;
            return true;
        }
    }
    // Otherwise any non-HDR output
    for (const auto& o : outputs_) {
        if (!o.isHdr) {
            out = o;
            return true;
        }
    }
    return false;
}

bool DisplayCatalog::PickSafeSmokeCorner(const OutputInfo& display2, const OutputInfo* display1,
                                         uint32_t width, uint32_t height, RECT& outRect) {
    outRect = {};
    if (width == 0 || height == 0 || width > 192 || height > 96) return false;
    MONITORINFO target{};
    target.cbSize = sizeof(target);
    if (!display2.monitor || !GetMonitorInfoW(display2.monitor, &target) ||
        (target.dwFlags & MONITORINFOF_PRIMARY) != 0 ||
        (display1 && display1->monitor == display2.monitor)) {
        return false; // test windows never appear on the primary monitor, HDR or not
    }
    const RECT& w = display2.workRect;
    const int cw = static_cast<int>(width);
    const int ch = static_cast<int>(height);
    if (w.right - w.left < cw + 32 || w.bottom - w.top < ch + 32) return false;

    const int pad = 16;
    POINT cursor{};
    bool hasCursor = GetCursorPos(&cursor) != FALSE;

    // Collect visible WS_EX_TOPMOST rects on Display 2
    std::vector<RECT> topmostRects;
    struct EnumCtx {
        RECT work;
        std::vector<RECT>* rects;
    } ctx{ w, &topmostRects };

    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<EnumCtx*>(lp);
        if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
        if (DisplayCatalog::IsWindowCloaked(h)) return TRUE;
        LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if (!(ex & WS_EX_TOPMOST)) return TRUE;
        RECT r{};
        if (DisplayCatalog::GetExtendedFrameBounds(h, r)) {
            RECT isect{};
            if (IntersectRect(&isect, &r, &c->work)) {
                c->rects->push_back(r);
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    // Try 4 inset corners (TL, TR, BL, BR), then shifted insets if needed
    const int offs[2] = { pad, 64 };
    for (int off : offs) {
        const RECT candidates[4] = {
            { w.left + off,      w.top + off,        w.left + off + cw,  w.top + off + ch },
            { w.right - off - cw, w.top + off,       w.right - off,      w.top + off + ch },
            { w.left + off,      w.bottom - off - ch, w.left + off + cw, w.bottom - off },
            { w.right - off - cw, w.bottom - off - ch, w.right - off,    w.bottom - off }
        };
        for (const auto& r : candidates) {
            if (!RectContainsRect(w, r)) continue;
            if (MonitorFromRect(&r, MONITOR_DEFAULTTONULL) != display2.monitor) continue;
            if (display1) {
                RECT inter{};
                if (IntersectRect(&inter, &r, &display1->desktopRect)) continue;
            }
            if (hasCursor) {
                RECT padded = { r.left - 12, r.top - 12, r.right + 12, r.bottom + 12 };
                if (PtInRect(&padded, cursor)) continue;
            }
            bool blocked = false;
            for (const auto& tr : topmostRects) {
                RECT inter{};
                if (IntersectRect(&inter, &r, &tr)) {
                    blocked = true;
                    break;
                }
            }
            if (!blocked) {
                outRect = r;
                return true;
            }
        }
    }
    return false;
}

// ============================================================================
// WindowTracker
// ============================================================================
bool WindowTracker::IsTargetAlive(const TargetIdentity& target) {
    if (!target.valid || !target.hwnd || !IsWindow(target.hwnd)) return false;
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(target.hwnd, &pid);
    return (pid != 0 && pid == target.pid && tid == target.tid);
}

bool WindowTracker::CaptureIdentity(HWND hwnd, TargetIdentity& out) {
    out = {};
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (GetAncestor(hwnd, GA_ROOT) != hwnd) return false;
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || tid == 0 || pid == GetCurrentProcessId()) return false;
    out.hwnd = hwnd;
    out.pid = pid;
    out.tid = tid;
    DisplayCatalog::GetExeBaseName(pid, out.exeBaseName);
    out.valid = true;
    return true;
}

bool WindowTracker::IsSystemOrShellClass(const wchar_t* className) {
    if (!className || !*className) return true;
    static constexpr const wchar_t* kBlockedClasses[] = {
        L"TaskManagerWindow",
        L"MultitaskingViewFrame",
        L"XamlExplorerHostIslandWindow",
        L"Windows.UI.Core.CoreWindow",
        L"Shell_TrayWnd",
        L"Shell_SecondaryTrayWnd",
        L"ApplicationManager_DesktopShellWindow",
        L"ForegroundStaging"
    };
    for (const wchar_t* cls : kBlockedClasses) {
        if (EqualsInsensitive(className, cls)) return true;
    }
    return false;
}

bool WindowTracker::IsInputDesktopActive() {
    HDESK hInput = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!hInput) return false;
    wchar_t name[128]{};
    DWORD needed = 0;
    bool ok = GetUserObjectInformationW(hInput, UOI_NAME, name, sizeof(name), &needed) != FALSE;
    CloseDesktop(hInput);
    if (!ok) return false;
    return EqualsInsensitive(name, L"Default");
}

bool WindowTracker::IsWindowEligibleForStart(HWND h, HWND studioHwnd, HWND overlayHwnd, HWND hostHwnd,
                                             std::wstring& outReason) {
    outReason.clear();
    if (!h || !IsWindow(h)) {
        outReason = L"No eligible window was focused.";
        return false;
    }
    if (h == studioHwnd) {
        outReason = L"Control Studio was still focused.";
        return false;
    }
    if (h == overlayHwnd || h == hostHwnd) {
        outReason = L"Overlay window was focused.";
        return false;
    }
    if (!IsWindowVisible(h) || IsIconic(h)) {
        outReason = L"Focused window is hidden or minimized.";
        return false;
    }
    if (GetAncestor(h, GA_ROOT) != h) {
        outReason = L"Focused window is not a top-level window.";
        return false;
    }
    if (DisplayCatalog::IsWindowCloaked(h)) {
        outReason = L"Focused window is hidden on another desktop.";
        return false;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) {
        outReason = L"Focused window belongs to this app.";
        return false;
    }

    LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    if (ex & WS_EX_TOOLWINDOW) {
        outReason = L"Focused window is a tool window.";
        return false;
    }
    if (ex & WS_EX_TOPMOST) {
        outReason = L"Focused window is always-on-top.";
        return false;
    }

    wchar_t cls[128]{};
    if (GetClassNameW(h, cls, 128) > 0 &&
        (WindowTracker::IsSystemOrShellClass(cls) ||
         EqualsInsensitive(cls, L"Progman") ||
         EqualsInsensitive(cls, L"WorkerW"))) {
        outReason = L"Focused window is part of Windows shell UI.";
        return false;
    }

    RECT cr{};
    if (!GetClientRect(h, &cr) || cr.right - cr.left < 64 || cr.bottom - cr.top < 64) {
        outReason = L"Focused window is too small.";
        return false;
    }

    wchar_t titleBuf[256]{};
    GetWindowTextW(h, titleBuf, 256);
    if (titleBuf[0] == L'\0') {
        outReason = L"Focused window has no title.";
        return false;
    }
    return true;
}

bool WindowTracker::FindWindowOutput(const DisplayCatalog& catalog, HWND hwnd, RECT& outClientRect, OutputInfo& out) {
    RECT cr{};
    if (!GetClientRect(hwnd, &cr)) return false;
    POINT tl{ cr.left, cr.top }, br{ cr.right, cr.bottom };
    if (!ClientToScreen(hwnd, &tl) || !ClientToScreen(hwnd, &br)) return false;
    outClientRect = { tl.x, tl.y, br.x, br.y };
    HMONITOR mon = MonitorFromRect(&outClientRect, MONITOR_DEFAULTTONULL);
    return mon && catalog.FindByMonitor(mon, out);
}

void WindowTracker::RefreshWindowOutputs(const DisplayCatalog& catalog, std::vector<WindowListEntry>& list) {
    for (auto& e : list) {
        TargetIdentity id{};
        id.hwnd = e.hwnd;
        id.pid = e.pid;
        id.tid = e.tid;
        id.valid = true;
        RECT cr{};
        OutputInfo oi{};
        const bool known = IsTargetAlive(id) && !IsIconic(e.hwnd) && FindWindowOutput(catalog, e.hwnd, cr, oi);
        // An unverifiable window keeps its display label but never an old peak report.
        e.hasMaxLuminance = known && oi.hasMaxLuminance;
        e.rawMaxLuminance = known ? oi.rawMaxLuminance : 0.0f;
        if (!known) continue;
        e.clientRect = cr;
        e.outputName = oi.deviceName;
        e.isHdr = oi.isHdr;
    }
}

void WindowTracker::EnumerateEligibleWindows(const DisplayCatalog& catalog, HWND studioHwnd,
                                             std::vector<WindowListEntry>& outList) {
    outList.clear();
    struct Ctx {
        const DisplayCatalog* catalog;
        HWND studio;
        DWORD selfPid;
        std::vector<WindowListEntry>* list;
    } ctx{ &catalog, studioHwnd, GetCurrentProcessId(), &outList };

    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        std::wstring skipReason;
        if (!WindowTracker::IsWindowEligibleForStart(h, c->studio, nullptr, nullptr, skipReason)) {
            return TRUE;
        }
        DWORD pid = 0;
        DWORD tid = GetWindowThreadProcessId(h, &pid);
        if (pid == 0 || pid == c->selfPid) return TRUE;

        RECT cr{};
        if (!GetClientRect(h, &cr) || cr.right - cr.left < 64 || cr.bottom - cr.top < 64) {
            return TRUE;
        }
        RECT screenCr{};
        OutputInfo oi{};
        if (!FindWindowOutput(*c->catalog, h, screenCr, oi)) return TRUE;

        wchar_t titleBuf[256]{};
        GetWindowTextW(h, titleBuf, 256);
        if (titleBuf[0] == L'\0') return TRUE;

        WindowListEntry entry{};
        entry.hwnd = h;
        entry.pid = pid;
        entry.tid = tid;
        entry.title = titleBuf;
        DisplayCatalog::GetExeBaseName(pid, entry.exeBaseName);
        entry.clientRect = screenCr;
        entry.outputName = oi.deviceName;
        entry.isHdr = oi.isHdr;
        entry.hasMaxLuminance = oi.hasMaxLuminance;
        entry.rawMaxLuminance = oi.rawMaxLuminance;
        c->list->push_back(std::move(entry));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    // HDR-display windows first, then stable case-insensitive alphabetical tie-break.
    std::stable_sort(outList.begin(), outList.end(), [](const WindowListEntry& a, const WindowListEntry& b) {
        if (a.isHdr != b.isHdr) return a.isHdr && !b.isHdr;
        const std::wstring& an = a.exeBaseName.empty() ? a.title : a.exeBaseName;
        const std::wstring& bn = b.exeBaseName.empty() ? b.title : b.exeBaseName;
        int cmp = _wcsicmp(an.c_str(), bn.c_str());
        if (cmp != 0) return cmp < 0;
        cmp = _wcsicmp(a.title.c_str(), b.title.c_str());
        if (cmp != 0) return cmp < 0;
        return reinterpret_cast<uintptr_t>(a.hwnd) < reinterpret_cast<uintptr_t>(b.hwnd);
    });
}

bool WindowTracker::VerifyTargetMonitorMatch(const OutputInfo& out, bool allowSdrOutput, std::wstring& outReason) {
    if (out.ambiguousPath) {
        outReason = L"Ambiguous display clone path";
        return false;
    }
    if (!out.isHdr && !allowSdrOutput) {
        outReason = L"Target output is SDR (HDR required)";
        return false;
    }
    if (!out.validWhite || out.sdrWhiteLevel == 0) {
        outReason = L"Invalid SDR white level";
        return false;
    }
    return true;
}

bool WindowTracker::ComputeCropForContentSize(HWND targetHwnd, const RECT& clientScreenRect,
                                              uint32_t contentW, uint32_t contentH,
                                              int& outCropX, int& outCropY, std::wstring& outErr) {
    outCropX = 0;
    outCropY = 0;
    const uint32_t cw = static_cast<uint32_t>(clientScreenRect.right - clientScreenRect.left);
    const uint32_t ch = static_cast<uint32_t>(clientScreenRect.bottom - clientScreenRect.top);
    if (cw == 0 || ch == 0) {
        outErr = L"Empty client rect";
        return false;
    }
    if (contentW == cw && contentH == ch) {
        return true;
    }

    RECT ext{};
    RECT win{};
    bool hasExt = SUCCEEDED(DwmGetWindowAttribute(targetHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext))) && !IsRectEmptyStrict(ext);
    bool hasWin = GetWindowRect(targetHwnd, &win) != FALSE && !IsRectEmptyStrict(win);

    bool matchExt = hasExt &&
                    static_cast<uint32_t>(ext.right - ext.left) == contentW &&
                    static_cast<uint32_t>(ext.bottom - ext.top) == contentH;
    bool matchWin = hasWin &&
                    static_cast<uint32_t>(win.right - win.left) == contentW &&
                    static_cast<uint32_t>(win.bottom - win.top) == contentH;

    if (matchExt && matchWin && (ext.left != win.left || ext.top != win.top)) {
        outErr = L"Ambiguous WGC capture origin";
        return false;
    }

    RECT originRect{};
    if (matchExt) {
        originRect = ext;
    } else if (matchWin) {
        originRect = win;
    } else {
        outErr = L"WGC ContentSize mismatch";
        return false;
    }

    int ox = clientScreenRect.left - originRect.left;
    int oy = clientScreenRect.top - originRect.top;
    if (ox < 0 || oy < 0 ||
        static_cast<uint64_t>(ox) + cw > contentW ||
        static_cast<uint64_t>(oy) + ch > contentH) {
        outErr = L"Client crop out of capture bounds";
        return false;
    }
    outCropX = ox;
    outCropY = oy;
    return true;
}

bool WindowTracker::EvaluateGeometry(const DisplayCatalog& catalog, HWND targetHwnd,
                                     uint32_t wgcContentW, uint32_t wgcContentH,
                                     bool allowSdrOutput, GeometryEval& out) {
    out = {};
    if (!targetHwnd || !IsWindow(targetHwnd)) {
        out.reason = L"Invalid target window";
        return false;
    }
    if (!IsWindowVisible(targetHwnd) || IsIconic(targetHwnd)) {
        out.reason = L"Target hidden or minimized";
        return false;
    }
    if (DisplayCatalog::IsWindowCloaked(targetHwnd)) {
        out.reason = L"Target cloaked";
        return false;
    }
    LONG_PTR ex = GetWindowLongPtrW(targetHwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TOPMOST) {
        out.reason = L"Topmost target refused";
        return false;
    }

    RECT cr{};
    if (!GetClientRect(targetHwnd, &cr) || IsRectEmptyStrict(cr)) {
        out.reason = L"Empty target client area";
        return false;
    }
    POINT tl{ cr.left, cr.top }, br{ cr.right, cr.bottom };
    if (!ClientToScreen(targetHwnd, &tl) || !ClientToScreen(targetHwnd, &br)) {
        out.reason = L"ClientToScreen failed";
        return false;
    }
    RECT screenCr{ tl.x, tl.y, br.x, br.y };
    if (IsRectEmptyStrict(screenCr)) {
        out.reason = L"Degenerate screen client rect";
        return false;
    }
    const uint32_t cw = static_cast<uint32_t>(screenCr.right - screenCr.left);
    const uint32_t ch = static_cast<uint32_t>(screenCr.bottom - screenCr.top);
    if (cw < 2 && ch < 2) {
        out.reason = L"Target smaller than minimum";
        return false;
    }

    HMONITOR mon = MonitorFromRect(&screenCr, MONITOR_DEFAULTTONULL);
    if (!mon) {
        out.reason = L"Target not on any monitor";
        return false;
    }
    OutputInfo oi{};
    if (!catalog.FindByMonitor(mon, oi)) {
        out.reason = L"Target monitor not in active catalog";
        return false;
    }
    if (!RectContainsRect(oi.desktopRect, screenCr)) {
        out.reason = L"Target spans multiple monitors";
        return false;
    }
    if (!VerifyTargetMonitorMatch(oi, allowSdrOutput, out.reason)) {
        return false;
    }

    // Check target display affinity permits capture (reject WDA_MONITOR and WDA_EXCLUDEFROMCAPTURE)
    DWORD aff = WDA_NONE;
    if (GetWindowDisplayAffinity(targetHwnd, &aff) && aff != WDA_NONE) {
        out.reason = L"Target display affinity excludes capture";
        return false;
    }

    if (wgcContentW > 0 && wgcContentH > 0) {
        if (!ComputeCropForContentSize(targetHwnd, screenCr, wgcContentW, wgcContentH,
                                       out.cropX, out.cropY, out.reason)) {
            return false;
        }
    }

    out.output = oi;
    out.clientScreenRect = screenCr;
    DisplayCatalog::GetExtendedFrameBounds(targetHwnd, out.extendedBounds);
    GetWindowRect(targetHwnd, &out.windowRect);
    out.width = cw;
    out.height = ch;
    out.contentW = wgcContentW ? wgcContentW : cw;
    out.contentH = wgcContentH ? wgcContentH : ch;
    out.valid = true;
    return true;
}

// [P0-1] Monitor-Scoped Display-2 Foreground Policy
ForegroundVerdict WindowTracker::EvaluateForeground(HWND targetHwnd, HWND studioHwnd,
                                                    HMONITOR targetMonitor, const RECT& targetMonitorRect,
                                                    HWND fgOverride, bool useOverride) {
    if (!useOverride && !IsInputDesktopActive()) {
        return ForegroundVerdict::DenyDesktopOrLock;
    }

    HWND fg = useOverride ? fgOverride : GetForegroundWindow();
    if (!fg || !IsWindow(fg)) {
        return ForegroundVerdict::DenyNullOrUninspectable;
    }

    // Check target move/size/menu state
    DWORD targetTid = GetWindowThreadProcessId(targetHwnd, nullptr);
    GUITHREADINFO targetGui{};
    targetGui.cbSize = sizeof(targetGui);
    if (targetTid == 0 || !GetGUIThreadInfo(targetTid, &targetGui)) {
        return ForegroundVerdict::DenyNullOrUninspectable; // fail closed
    }
    if (targetGui.flags & (GUI_INMOVESIZE | GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) {
        return ForegroundVerdict::DenyMoveSizeOrMenu;
    }

    if (fg == targetHwnd) {
        return ForegroundVerdict::AllowTarget;
    }

    // Check class name strictly (fail closed on inspection failure or shell/intervention class)
    wchar_t cls[128]{};
    int clsLen = GetClassNameW(fg, cls, 128);
    if (clsLen <= 0) {
        return ForegroundVerdict::DenyNullOrUninspectable;
    }
    if (IsSystemOrShellClass(cls)) {
        return ForegroundVerdict::DenyShellClass;
    }

    // Check foreground extended bounds (fail closed on failure/empty)
    RECT fgRect{};
    if (!DisplayCatalog::GetExtendedFrameBounds(fg, fgRect)) {
        return ForegroundVerdict::DenyNullOrUninspectable;
    }

    RECT inter{};
    const bool intersectsTargetMonitor = IntersectRect(&inter, &fgRect, &targetMonitorRect) != FALSE;

    // Allow off-monitor Control Studio
    if (studioHwnd && fg == studioHwnd) {
        if (!intersectsTargetMonitor) {
            return ForegroundVerdict::AllowOffMonitorStudio;
        }
        return ForegroundVerdict::DenyTargetMonitorStudio;
    }

    // Check monitor handle AND disjoint extended bounds for any other foreground window
    HMONITOR fgMon = MonitorFromWindow(fg, MONITOR_DEFAULTTONULL);
    if (!fgMon || fgMon == targetMonitor || intersectsTargetMonitor) {
        return ForegroundVerdict::DenyTargetMonitorOther;
    }

    // Normal non-shell window strictly confined to another monitor -> keep Display 1 overlay visible.
    return ForegroundVerdict::AllowOffMonitorOther;
}

ObstructionResult WindowTracker::CheckObstruction(HWND targetHwnd, HWND overlayHwnd, HWND studioHwnd,
                                                  const RECT& targetClientRect, const RECT& studioRect) {
    ObstructionResult res{};
    if (!targetHwnd || !IsWindow(targetHwnd)) {
        res.clear = false;
        res.reason = L"Target invalid";
        return res;
    }

    HWND cur = GetWindow(targetHwnd, GW_HWNDPREV);
    int steps = 0;
    constexpr int kMaxWalk = 512;
    while (cur && steps < kMaxWalk) {
        ++steps;
        if (cur == targetHwnd) {
            res.clear = false;
            res.reason = L"Z-order cycle detected";
            return res;
        }
        if (cur != overlayHwnd && IsWindow(cur) && IsWindowVisible(cur) && !IsIconic(cur)) {
            if (!DisplayCatalog::IsWindowCloaked(cur) && !IsTransparentLayeredFull(cur)) {
                RECT wr{};
                RECT raw{};
                const bool haveBounds = DisplayCatalog::GetExtendedFrameBounds(cur, wr);
                // An empty rectangle cannot obstruct; a window that cannot be measured at all can.
                if (!haveBounds && !GetWindowRect(cur, &raw) && IsWindow(cur)) {
                    res.clear = false;
                    res.obstructingHwnd = cur;
                    res.reason = L"Window above the target cannot be measured";
                    return res;
                }
                if (haveBounds) {
                    RECT inter{};
                    if (IntersectRect(&inter, &wr, &targetClientRect)) {
                        // Exclude Studio only if non-intersecting (which we just tested false)
                        (void)studioRect;
                        res.clear = false;
                        res.obstructingHwnd = cur;
                        wchar_t cls[64]{};
                        if (studioHwnd && cur == studioHwnd) {
                            res.reason = L"Obstructed by Control Studio";
                        } else if (GetClassNameW(cur, cls, 64) > 0) {
                            res.reason = std::wstring(L"Obstructed by ") + cls;
                        } else {
                            res.reason = L"Obstructed by top-level window";
                        }
                        return res;
                    }
                }
            }
        }
        cur = GetWindow(cur, GW_HWNDPREV);
    }

    if (steps >= kMaxWalk) {
        res.clear = false;
        res.reason = L"Z-order walk limit exceeded";
        return res;
    }
    return res;
}

HWND WindowTracker::FindNormalInsertAfter(HWND targetHwnd, HWND overlayHwnd, bool& outAlreadyAdjacent) {
    outAlreadyAdjacent = false;
    if (!targetHwnd || !IsWindow(targetHwnd)) {
        return HWND_TOP;
    }
    HWND cur = GetWindow(targetHwnd, GW_HWNDPREV);
    int steps = 0;
    constexpr int kMaxWalk = 64;
    while (cur && steps < kMaxWalk) {
        ++steps;
        if (cur == targetHwnd) {
            return HWND_TOP;
        }
        // [P2-4] If already above target before any visible non-cloaked non-empty window, keep Z-order untouched.
        if (cur == overlayHwnd) {
            outAlreadyAdjacent = true;
            return nullptr;
        }
        // [N-7] Never skip past a WS_EX_TOPMOST boundary (even if hidden/cloaked/empty):
        // passing a higher topmost window to SetWindowPos promotes a non-topmost overlay to WS_EX_TOPMOST.
        if (IsWindow(cur) && (GetWindowLongPtrW(cur, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
            return cur;
        }
        if (IsWindow(cur) && IsWindowVisible(cur) && !IsIconic(cur) &&
            !DisplayCatalog::IsWindowCloaked(cur)) {
            RECT wr{};
            RECT raw{};
            const bool haveBounds = DisplayCatalog::GetExtendedFrameBounds(cur, wr);
            if (haveBounds || (!GetWindowRect(cur, &raw) && IsWindow(cur))) {
                return cur;
            }
        }
        cur = GetWindow(cur, GW_HWNDPREV);
    }
    return HWND_TOP;
}

} // namespace wgc_itm
