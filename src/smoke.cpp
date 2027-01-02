#include "smoke.h"
#include "display.h"
#include "capture.h"
#include "presenter.h"
#include "gpu_pipeline.h"
#include "overlay.h"

#include <DirectXPackedVector.h>
#include <cerrno>
#include <cwctype>
#include <imm.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <winrt/base.h>

namespace wgc_itm {

namespace {

using DirectX::PackedVector::HALF;
using DirectX::PackedVector::XMConvertHalfToFloat;

constexpr wchar_t kSmokeHelperClass[]  = L"WgcItmSmokeHelper_v1";
constexpr wchar_t kSmokeSiblingClass[] = L"WgcItmSmokeSibling_v1";
constexpr UINT kSmokeW = kHelperClientW;
constexpr UINT kSmokeH = kHelperClientH;
constexpr UINT kMsgSmokeResize = WM_APP + 31;

bool g_helperClose = false;
UINT g_helperW = kSmokeW;
UINT g_helperH = kSmokeH;
bool g_helperResizePending = false;
RECT g_helperReserved{}; // exact reserved corner on a secondary monitor: never leaves it

bool InsideRect(const RECT& r, const RECT& bounds) {
    return r.right > r.left && r.bottom > r.top && r.left >= bounds.left && r.top >= bounds.top &&
           r.right <= bounds.right && r.bottom <= bounds.bottom;
}

bool InsideHelperReserved(const RECT& r) {
    return InsideRect(r, g_helperReserved) &&
           (r.right - r.left) <= kHelperMaxOuterW &&
           (r.bottom - r.top) <= kHelperMaxOuterH;
}

bool ParseStrictLong(const wchar_t* s, long lo, long hi, long& out) {
    if (!s || s[0] == L'\0' || s[0] == L'+' || std::iswspace(s[0])) return false;
    wchar_t* end = nullptr;
    errno = 0;
    const long v = wcstol(s, &end, 10);
    if (errno != 0 || !end || *end != L'\0' || v <= lo || v >= hi) return false;
    out = v;
    return true;
}

bool ParseStrictU32(const wchar_t* s, uint32_t& out) {
    if (!s || s[0] == L'\0' || s[0] == L'+' || s[0] == L'-' || std::iswspace(s[0])) return false;
    wchar_t* end = nullptr;
    errno = 0;
    const unsigned long v = wcstoul(s, &end, 10);
    if (errno != 0 || !end || *end != L'\0' || v == 0 || v > 0xFFFFFFFFul) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

bool ParseStrictHex64(const wchar_t* s, uint64_t& out) {
    if (!s || std::wcslen(s) != 16) return false;
    for (int i = 0; i < 16; ++i) {
        const wchar_t c = s[i];
        const bool hex = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
        if (!hex) return false;
    }
    wchar_t* end = nullptr;
    errno = 0;
    const unsigned long long v = wcstoull(s, &end, 16);
    if (errno != 0 || !end || *end != L'\0' || v == 0) return false;
    out = static_cast<uint64_t>(v);
    return true;
}

uint32_t QueryParentPid() {
    const DWORD me = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    uint32_t parent = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == me) {
                parent = static_cast<uint32_t>(pe.th32ParentProcessID);
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return parent;
}

std::wstring HelperEventName(uint32_t parentPid, const std::wstring& tokenHex) {
    wchar_t buf[128]{};
    std::swprintf(buf, std::size(buf), L"Local\\WGC_HDR_ITM_SH_%lu_%ls",
                  static_cast<unsigned long>(parentPid), tokenHex.c_str());
    return buf;
}

struct WinrtApartmentGuard {
    explicit WinrtApartmentGuard(winrt::apartment_type t) { winrt::init_apartment(t); }
    ~WinrtApartmentGuard() { winrt::uninit_apartment(); }
    WinrtApartmentGuard(const WinrtApartmentGuard&) = delete;
    WinrtApartmentGuard& operator=(const WinrtApartmentGuard&) = delete;
};

LRESULT CALLBACK HelperWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) {
        g_helperClose = true;
        return 0;
    }
    if (m == kMsgSmokeHitTest) {
        RECT cr{};
        GetClientRect(h, &cr);
        POINT c{ (cr.left + cr.right) / 2, (cr.top + cr.bottom) / 2 };
        ClientToScreen(h, &c);
        return (WindowFromPoint(c) == h) ? 1 : 0;
    }
    if (m == kMsgSmokeResize) {
        UINT nw = static_cast<UINT>(w);
        UINT nh = static_cast<UINT>(l);
        if (nw >= 64 && nw <= 192 && nh >= 32 && nh <= 96) {
            RECT wr{ 0, 0, static_cast<LONG>(nw), static_cast<LONG>(nh) };
            const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(h, GWL_STYLE));
            const DWORD ex = static_cast<DWORD>(GetWindowLongPtrW(h, GWL_EXSTYLE));
            // Refused before resizing if the decorated window would leave the footprint or the
            // secondary work area.
            RECT now{};
            if (!AdjustWindowRectExForDpi(&wr, style, FALSE, ex, GetDpiForWindow(h)) ||
                wr.right - wr.left > kHelperMaxOuterW || wr.bottom - wr.top > kHelperMaxOuterH ||
                !GetWindowRect(h, &now) ||
                !InsideHelperReserved({ now.left, now.top, now.left + (wr.right - wr.left),
                                        now.top + (wr.bottom - wr.top) }) ||
                !SetWindowPos(h, nullptr, 0, 0, wr.right - wr.left, wr.bottom - wr.top,
                              SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE)) {
                return 0;
            }
            if (!GetWindowRect(h, &now) || !InsideHelperReserved(now)) {
                ShowWindow(h, SW_HIDE);
                g_helperClose = true;
                return 0;
            }
            g_helperW = nw;
            g_helperH = nh;
            g_helperResizePending = true;
        }
        return 1;
    }
    if (m == WM_GETMINMAXINFO) {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(l);
        mmi->ptMinTrackSize.x = 1;
        mmi->ptMinTrackSize.y = 1;
        return 0;
    }
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, m, w, l);
}

void PumpMsgs() {
    MSG m{};
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

// Grey code of the helper window: above the expansion knee, so SDR and HDR values differ.
constexpr int kSmokeCode = 224;

// Independent CPU oracle for a neutral SDR code at level 1000, W=203, P=1207, PQ Quartic
double OracleNeutralScrgbNits(int code, double W = 203.0, double P = 1207.0) {
    double y = std::pow(static_cast<double>(code) / 255.0, 2.2);
    double sdr = W * y;
    double knee = W * std::pow(0.70, 2.2);
    if (sdr <= knee) return sdr;
    auto pqE = [](double n) {
        double x = std::pow(n * 0.0001, 0.1593017578125);
        return std::pow((0.8359375 + 18.8515625 * x) / (1.0 + 18.6875 * x), 78.84375);
    };
    auto pqD = [](double q) {
        double e = std::pow(q, 1.0 / 78.84375);
        return 10000.0 * std::pow(std::max(e - 0.8359375, 0.0) / std::max(18.8515625 - 18.6875 * e, 1e-15), 1.0 / 0.1593017578125);
    };
    double x0 = pqE(knee);
    double span = pqE(W) - x0;
    double rise = pqE(P) - x0;
    double t = std::clamp((pqE(sdr) - x0) / span, 0.0, 1.0);
    double q = t * t * t * (2.0 - t);
    return pqD(x0 + span * t + (rise - span) * q);
}

struct SmokeDda {
    ComPtr<IDXGIOutputDuplication> dupl;
    ComPtr<ID3D11Texture2D> stage;
    uint32_t stageW = 0, stageH = 0;

    bool Init(ID3D11Device* dev, IDXGIOutput6* out6) {
        constexpr DXGI_FORMAT fmts[] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM };
        if (FAILED(out6->DuplicateOutput1(dev, 0, 2, fmts, dupl.GetAddressOf()))) return false;
        DXGI_OUTDUPL_DESC dd{};
        dupl->GetDesc(&dd);
        return dd.ModeDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    }

    bool CaptureRegion(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                       int srcX, int srcY, uint32_t w, uint32_t h,
                       std::vector<HALF>& outHalf) {
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = dupl->AcquireNextFrame(16, &info, res.GetAddressOf());
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;
        if (FAILED(hr)) return false;

        bool got = false;
        if (info.LastPresentTime.QuadPart != 0) {
            ComPtr<ID3D11Texture2D> tex;
            if (SUCCEEDED(res.As(&tex))) {
                D3D11_TEXTURE2D_DESC td{};
                tex->GetDesc(&td);
                if (srcX >= 0 && srcY >= 0 &&
                    static_cast<UINT>(srcX) + w <= td.Width &&
                    static_cast<UINT>(srcY) + h <= td.Height) {
                    if (!stage || stageW != w || stageH != h) {
                        stage.Reset();
                        D3D11_TEXTURE2D_DESC sd{};
                        sd.Width = w; sd.Height = h; sd.MipLevels = 1; sd.ArraySize = 1;
                        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; sd.SampleDesc.Count = 1;
                        sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        dev->CreateTexture2D(&sd, nullptr, stage.GetAddressOf());
                        stageW = w; stageH = h;
                    }
                    if (stage) {
                        D3D11_BOX box{ static_cast<UINT>(srcX), static_cast<UINT>(srcY), 0,
                                       static_cast<UINT>(srcX) + w, static_cast<UINT>(srcY) + h, 1 };
                        ctx->CopySubresourceRegion(stage.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
                        D3D11_MAPPED_SUBRESOURCE mr{};
                        if (SUCCEEDED(ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &mr)) && mr.pData) {
                            outHalf.resize(static_cast<size_t>(w) * h * 4);
                            for (uint32_t y = 0; y < h; ++y) {
                                std::memcpy(outHalf.data() + static_cast<size_t>(y) * w * 4,
                                            static_cast<const uint8_t*>(mr.pData) + static_cast<size_t>(y) * mr.RowPitch,
                                            static_cast<size_t>(w) * 8);
                            }
                            ctx->Unmap(stage.Get(), 0);
                            got = true;
                        }
                    }
                }
            }
        }
        dupl->ReleaseFrame();
        return got;
    }
};

// Blocks of four pixels, moved by whole blocks about fifteen times a second in a slow zigzag, so a sample
// of this tiny window still shows clear movement in both directions.
void DrawPanFrame(double ms, std::vector<uint32_t>& pixels) {
    const auto step = static_cast<int>(ms / 62.0);
    auto zigzag = [](int v, int half) { const int p = v % (2 * half); return p < half ? p : 2 * half - p; };
    const int ox = zigzag(step, 23), oy = zigzag(step, 7);
    const int w = static_cast<int>(g_helperW), h = static_cast<int>(g_helperH);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint32_t v = 0;
            if (x >= 4 && x < 36 && y >= 4 && y < 16) { // the fixed bar: bright, with a dark line around it
                v = (x < 8 || x >= 32 || y < 8 || y >= 12) ? 12u : 240u;
            } else {
                uint32_t n = static_cast<uint32_t>(x / 4 + ox) * 374761393u + static_cast<uint32_t>(y / 4 + oy) * 668265263u;
                n = (n ^ (n >> 13)) * 1274126177u;
                v = 30u + ((n ^ (n >> 16)) & 255u) * 190u / 255u;
            }
            pixels[static_cast<size_t>(y) * g_helperW + x] = 0xFF000000u | (v * 0x010101u);
        }
    }
}

} // namespace

bool ParseSmokeHelperArgs(int argc, const wchar_t* const* argv, SmokeHelperArgs& out) {
    out = {};
    if (!argv || (argc != 8 && argc != 9) || std::wcscmp(argv[1], L"--smoke-helper") != 0) return false;
    long l = 0, t = 0, r = 0, b = 0;
    if (!ParseStrictLong(argv[2], -100000, 100000, l) ||
        !ParseStrictLong(argv[3], -100000, 100000, t) ||
        !ParseStrictLong(argv[4], -100000, 100000, r) ||
        !ParseStrictLong(argv[5], -100000, 100000, b)) {
        return false;
    }
    if (r <= l || b <= t || (r - l) > kHelperMaxOuterW || (b - t) > kHelperMaxOuterH) return false;
    uint32_t parentPid = 0;
    uint64_t token = 0;
    if (!ParseStrictU32(argv[6], parentPid) || !ParseStrictHex64(argv[7], token)) return false;
    if (argc == 9) {
        const std::wstring m = argv[8];
        if (!m.empty() && m != L"noime" && m != L"static" && m != L"pan") return false;
        out.mode = m;
    }
    out.reserved = { l, t, r, b };
    out.parentPid = parentPid;
    out.token = token;
    out.tokenHex = argv[7];
    return true;
}

int RunSmokeHelper() {
    WinrtApartmentGuard apt(winrt::apartment_type::multi_threaded);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    SmokeHelperArgs args{};
    const bool parsed = argv && ParseSmokeHelperArgs(argc, argv, args);
    if (argv) LocalFree(argv);
    if (!parsed) return 2;

    // Bind strictly to a genuine live SmokeHelperProcess parent.
    if (QueryParentPid() != args.parentPid) return 2;
    const std::wstring evtName = HelperEventName(args.parentPid, args.tokenHex);
    HANDLE supEvt = OpenEventW(SYNCHRONIZE, FALSE, evtName.c_str());
    if (!supEvt) return 2;
    CloseHandle(supEvt);

    // Reserved rect must lie completely inside a single non-primary monitor's work area.
    const HMONITOR monitor = MonitorFromRect(&args.reserved, MONITOR_DEFAULTTONULL);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!monitor || !GetMonitorInfoW(monitor, &mi) || (mi.dwFlags & MONITORINFOF_PRIMARY) != 0 ||
        !InsideRect(args.reserved, mi.rcWork)) {
        return 2;
    }

    const int x = args.reserved.left;
    const int y = args.reserved.top;
    const std::wstring& mode = args.mode;

    // "noime": no hidden IME window above the target. "static": stop presenting after a few frames.
    // "pan": scenery that moves as if a camera looked around, behind a bar that stays put.
    if (mode == L"noime") ImmDisableIME(0);
    const bool staticSource = (mode == L"static");
    const bool panSource = (mode == L"pan");
    const double panStartMs = QpcNowMs();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = &HelperWndProc;
    wc.lpszClassName = kSmokeHelperClass;
    RegisterClassExW(&wc);

    // Titled WS_CAPTION window so ContentSize > client exercises real crop + pool resize!
    const DWORD style = WS_POPUP | WS_CAPTION;
    const DWORD exStyle = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    uint32_t dpiX = 96, dpiY = 96;
    DisplayCatalog::QueryOutputDpi(monitor, dpiX, dpiY);
    RECT wr{ 0, 0, static_cast<LONG>(kSmokeW), static_cast<LONG>(kSmokeH) };
    if (!AdjustWindowRectExForDpi(&wr, style, FALSE, exStyle, dpiX) ||
        wr.right - wr.left > kHelperMaxOuterW || wr.bottom - wr.top > kHelperMaxOuterH) {
        return 2;
    }
    // The whole decorated window, not just its origin, must lie inside the reserved corner.
    g_helperReserved = args.reserved;
    if (!InsideHelperReserved({ x, y, x + (wr.right - wr.left), y + (wr.bottom - wr.top) })) return 2;

    HWND h = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kSmokeHelperClass, L"S",
                             style, x, y, wr.right - wr.left, wr.bottom - wr.top,
                             nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!h) return 1;
    RECT actual{}; // checked while still hidden
    if (!GetWindowRect(h, &actual) || !InsideHelperReserved(actual)) {
        DestroyWindow(h);
        return 2;
    }

    ComPtr<IDXGIFactory2> fac;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGISwapChain1> sc;
    ComPtr<ID3D11Texture2D> bb;
    D3D_FEATURE_LEVEL lv = D3D_FEATURE_LEVEL_11_0;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(fac.GetAddressOf()))) &&
        SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                    dev.GetAddressOf(), &lv, ctx.GetAddressOf()))) {
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = kSmokeW; d.Height = kSmokeH; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        if (SUCCEEDED(fac->CreateSwapChainForHwnd(dev.Get(), h, &d, nullptr, nullptr, sc.GetAddressOf())) &&
            SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(bb.GetAddressOf())))) {
            // Topmost then not-topmost: top of the normal band, above the focused window, no activation.
            const UINT zFlags = SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER;
            SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, zFlags);
            SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, zFlags);
            SetWindowPos(h, nullptr, 0, 0, 0, 0, zFlags | SWP_NOZORDER | SWP_SHOWWINDOW);
            // Solid neutral gray kSmokeCode across interior for exact RAW DDA oracle comparison,
            // with changing bottom-right pixel stamp so WGC always sees fresh frames.
            std::vector<uint32_t> pixels;
            uint32_t seq = 0;
            double endMs = QpcNowMs() + 120000.0; // backstop only: the job object ends the helper
            while (!g_helperClose && QpcNowMs() < endMs) {
                PumpMsgs();
                if (g_helperResizePending) {
                    g_helperResizePending = false;
                    bb.Reset();
                    if (SUCCEEDED(sc->ResizeBuffers(2, g_helperW, g_helperH, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
                        sc->GetBuffer(0, IID_PPV_ARGS(bb.GetAddressOf()));
                    }
                }
                if (bb && !(staticSource && seq >= 3)) {
                    pixels.assign(static_cast<size_t>(g_helperW) * g_helperH,
                                  0xFF000000u | (kSmokeCode * 0x010101u));
                    if (panSource) DrawPanFrame(QpcNowMs() - panStartMs, pixels);
                    pixels.back() = 0xFF000000u | ((++seq) & 255u);
                    ctx->UpdateSubresource(bb.Get(), 0, nullptr, pixels.data(), 4u * g_helperW, 0);
                    sc->Present(1, 0);
                }
                Sleep(16);
            }
        }
    }
    DestroyWindow(h);
    return 0;
}

SmokeHelperProcess::SmokeHelperProcess(const RECT& corner, const wchar_t* mode) {
    static std::atomic<uint64_t> sTokenSeq{0};
    job_ = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job_ || !SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) {
        error_ = "job object setup failed";
        return;
    }
    const DWORD parentPid = GetCurrentProcessId();
    const uint64_t seq = sTokenSeq.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t token = (QpcNowTicks() ^ (static_cast<uint64_t>(parentPid) << 32) ^
                            (seq * 0x9E3779B97F4A7C15ull)) | 1ull;
    wchar_t tokenHex[20]{};
    std::swprintf(tokenHex, std::size(tokenHex), L"%016llx", static_cast<unsigned long long>(token));
    const std::wstring evtName = HelperEventName(parentPid, tokenHex);
    supervisionEvent_ = CreateEventW(nullptr, TRUE, FALSE, evtName.c_str());
    if (!supervisionEvent_ || GetLastError() == ERROR_ALREADY_EXISTS) {
        SafeCloseHandle(supervisionEvent_);
        error_ = "supervision event setup failed";
        return;
    }
    wchar_t exePath[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    if (n == 0 || n >= std::size(exePath)) {
        error_ = "executable path unavailable";
        return;
    }
    wchar_t cmdLine[1024]{};
    if (mode && mode[0] != L'\0') {
        std::swprintf(cmdLine, std::size(cmdLine), L"\"%ls\" --smoke-helper %ld %ld %ld %ld %lu %ls %ls",
                      exePath, corner.left, corner.top, corner.right, corner.bottom,
                      static_cast<unsigned long>(parentPid), tokenHex, mode);
    } else {
        std::swprintf(cmdLine, std::size(cmdLine), L"\"%ls\" --smoke-helper %ld %ld %ld %ld %lu %ls",
                      exePath, corner.left, corner.top, corner.right, corner.bottom,
                      static_cast<unsigned long>(parentPid), tokenHex);
    }
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exePath, cmdLine, nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
        error_ = "CreateProcessW failed";
        return;
    }
    if (!AssignProcessToJobObject(job_, pi.hProcess) || ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        error_ = "child could not be supervised";
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return;
    }
    CloseHandle(pi.hThread);
    process_ = pi.hProcess;

    const double deadline = QpcNowMs() + 5000.0;
    while (!hwnd_ && QpcNowMs() < deadline && WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) {
        for (HWND j = nullptr; (j = FindWindowExW(nullptr, j, kSmokeHelperClass, nullptr)) != nullptr;) {
            DWORD pid = 0;
            GetWindowThreadProcessId(j, &pid);
            if (pid == pi.dwProcessId && IsWindowVisible(j)) {
                hwnd_ = j;
                break;
            }
        }
        if (!hwnd_) Sleep(15);
    }
    if (!hwnd_) error_ = "helper window did not appear";
}

SmokeHelperProcess::~SmokeHelperProcess() {
    if (hwnd_ && IsWindow(hwnd_)) PostMessageW(hwnd_, WM_CLOSE, 0, 0);
    if (process_) {
        if (WaitForSingleObject(process_, 2500) != WAIT_OBJECT_0) {
            TerminateProcess(process_, 0);
            WaitForSingleObject(process_, 1000);
        }
        CloseHandle(process_);
    }
    SafeCloseHandle(supervisionEvent_);
    if (job_) CloseHandle(job_);
}

void KeepHelperUnobstructed(HWND helper, HWND overlay) {
    RECT cr{};
    if (!helper || !IsWindow(helper) || !GetClientRect(helper, &cr)) return;
    POINT tl{ cr.left, cr.top }, br{ cr.right, cr.bottom };
    ClientToScreen(helper, &tl);
    ClientToScreen(helper, &br);
    const RECT client{ tl.x, tl.y, br.x, br.y };
    const ObstructionResult o = WindowTracker::CheckObstruction(helper, overlay, nullptr, client, RECT{});
    if (o.clear || !o.obstructingHwnd) return;
    DWORD owner = 0, helperPid = 0;
    GetWindowThreadProcessId(o.obstructingHwnd, &owner);
    GetWindowThreadProcessId(helper, &helperPid);
    if (owner == GetCurrentProcessId() || owner == helperPid) return;
    const UINT flags = SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER;
    SetWindowPos(helper, HWND_TOPMOST, 0, 0, 0, 0, flags);
    SetWindowPos(helper, HWND_NOTOPMOST, 0, 0, 0, 0, flags);
}

bool HelperFootprintOk(HWND helper, const RECT& corner, std::string& outDetail, FootprintMetrics* outMetrics) {
    if (outMetrics) *outMetrics = {};
    RECT r{};
    if (!helper || !GetWindowRect(helper, &r)) {
        outDetail = "outer rect unavailable";
        return false;
    }
    RECT client{};
    GetClientRect(helper, &client);
    const long ow = r.right - r.left;
    const long oh = r.bottom - r.top;
    const bool inCorner = ow >= 1 && ow <= kHelperMaxOuterW && oh >= 1 && oh <= kHelperMaxOuterH &&
                          r.left >= corner.left && r.top >= corner.top && r.right <= corner.right && r.bottom <= corner.bottom;
    if (outMetrics) {
        outMetrics->outerW = ow;
        outMetrics->outerH = oh;
        outMetrics->clientW = client.right;
        outMetrics->clientH = client.bottom;
        outMetrics->inCorner = inCorner;
    }
    char buf[128]{};
    std::snprintf(buf, sizeof(buf), "outer=%ldx%ld client=%ldx%ld", ow, oh,
                  client.right, client.bottom);
    outDetail = buf;
    return inCorner;
}

int RunSmokeTest(uint32_t durationMs) {
    WinrtApartmentGuard apt(winrt::apartment_type::multi_threaded);
    int run = 0, failed = 0, skipped = 0;
    uint64_t realErrors = 0;
    auto check = [&](const std::string& name, bool ok, double actual, double limit,
                     const std::string& det = "", const std::string& metricsJson = "") {
        ++run;
        if (!ok) ++failed;
        EmitJsonCheck(name, ok, actual, limit, det, metricsJson);
    };

    DisplayCatalog cat;
    cat.Refresh();
    OutputInfo d1{}, d2{};
    bool hasD1 = cat.FindPrimaryHdr(d1);
    bool hasD2 = cat.FindSecondarySdr(hasD1 ? d1.monitor : nullptr, d2);
    if (!hasD2) {
        check("smoke_display2_found", false, 0, 1, "No Display 2 SDR output available");
        char sum[256]{};
        std::snprintf(sum, sizeof(sum), "{\"summary\":true,\"run\":%d,\"failed\":%d,\"skipped\":%d,\"errorCount\":%llu}", run, failed, skipped, realErrors);
        WriteStreamLine(STD_OUTPUT_HANDLE, sum);
        return 3;
    }

    RECT corner{};
    if (!DisplayCatalog::PickSafeSmokeCorner(d2, hasD1 ? &d1 : nullptr, kHelperMaxOuterW, kHelperMaxOuterH, corner)) {
        check("smoke_safe_corner", false, 0, 1, "No unobstructed Display 2 corner");
        char sum[256]{};
        std::snprintf(sum, sizeof(sum), "{\"summary\":true,\"run\":%d,\"failed\":%d,\"skipped\":%d,\"errorCount\":%llu}", run, failed, skipped, realErrors);
        WriteStreamLine(STD_OUTPUT_HANDLE, sum);
        return 3;
    }
    bool disjoint = true;
    if (hasD1) {
        RECT inter{};
        disjoint = !IntersectRect(&inter, &corner, &d1.desktopRect);
    }
    check("smoke_disjoint_from_display1", disjoint, disjoint ? 1.0 : 0.0, 1.0);

    std::shared_ptr<AppSharedState> attempted; // the host's state, read after it is destroyed
    SmokeHelperProcess helper(corner, L"");
    const HWND helperHwnd = helper.Window();
    check("smoke_helper_window_ready", helperHwnd != nullptr, helperHwnd ? 1.0 : 0.0, 1.0, helper.Error());
    {
        std::string det;
        FootprintMetrics fm{};
        const bool fits = HelperFootprintOk(helperHwnd, corner, det, &fm);
        char mjson[160]{};
        std::snprintf(mjson, sizeof(mjson),
                      "{\"outerW\":%ld,\"outerH\":%ld,\"clientW\":%ld,\"clientH\":%ld,\"inCorner\":%d}",
                      fm.outerW, fm.outerH, fm.clientW, fm.clientH, fm.inCorner ? 1 : 0);
        check("smoke_helper_footprint", fits, fits ? 1.0 : 0.0, 1.0, det, mjson);
    }

    if (helperHwnd) {
        // Compute client screen rect of titled helper window
        auto getClientScreen = [](HWND h) {
            RECT cr{}; GetClientRect(h, &cr);
            POINT tl{ cr.left, cr.top }, br{ cr.right, cr.bottom };
            ClientToScreen(h, &tl); ClientToScreen(h, &br);
            return RECT{ tl.x, tl.y, br.x, br.y };
        };
        RECT helperClient = getClientScreen(helperHwnd);

        // Create Display 2 D3D11 device strictly for RAW DDA observation
        ComPtr<IDXGIFactory5> fac;
        ComPtr<IDXGIAdapter1> ad;
        ComPtr<IDXGIOutput6> out6;
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        CreateDXGIFactory1(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(fac.GetAddressOf()));
        if (fac->EnumAdapters1(d2.adapterIdx, ad.GetAddressOf()) == S_OK) {
            ComPtr<IDXGIOutput> ro;
            if (ad->EnumOutputs(d2.outputIdx, ro.GetAddressOf()) == S_OK) ro.As(&out6);
        }
        D3D_FEATURE_LEVEL lv = D3D_FEATURE_LEVEL_11_0;
        D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                          nullptr, 0, D3D11_SDK_VERSION, dev.GetAddressOf(), &lv, ctx.GetAddressOf());
        SmokeDda dda;
        bool ddaOk = dev && out6 && dda.Init(dev.Get(), out6.Get());

        // Warm the HLSL shader cache on a dedicated worker thread with a real 5,000 ms deadline
        // BEFORE starting Phase 1's timer; never INFINITE-join a stalled compilation.
        struct WarmState {
            std::atomic<bool> ok{false};
            std::wstring err;
        };
        auto warmState = std::make_shared<WarmState>();
        auto* warmParam = new std::shared_ptr<WarmState>(warmState);
        bool warmOk = false;
        std::wstring warmErr;
        HANDLE warmThread = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
            std::unique_ptr<std::shared_ptr<WarmState>> state(static_cast<std::shared_ptr<WarmState>*>(p));
            std::wstring err;
            const bool ok = GpuPipeline::WarmShaderCache(err);
            (*state)->err = std::move(err);
            (*state)->ok.store(ok, std::memory_order_release);
            return ok ? 0u : 1u;
        }, warmParam, 0, nullptr);
        if (!warmThread) {
            delete warmParam;
            warmErr = L"Could not start shader warm-up thread";
        } else {
            const DWORD waitRes = WaitForSingleObject(warmThread, 5000);
            CloseHandle(warmThread);
            if (waitRes == WAIT_OBJECT_0) {
                warmOk = warmState->ok.load(std::memory_order_acquire);
                warmErr = warmState->err;
            } else {
                warmErr = L"Shader cache warm-up exceeded 5000 ms deadline";
            }
        }

        // Drive the REAL production OverlayHost + RenderLoop via HostCommand mailbox!
        auto shared = std::make_shared<AppSharedState>();
        attempted = shared;
        OverlayHost host(shared);
        bool hostOk = warmOk && host.Init(false);
        check("smoke_prod_host_init", hostOk && ddaOk, (hostOk && ddaOk) ? 1.0 : 0.0, 1.0,
              warmOk ? "" : WideToUtf8(warmErr));

        // The production policy suspends while another app is active on the target monitor. The test
        // never steals focus, so whenever that happens it pins the policy input to its own helper.
        // It also samples that neither it nor its helper ever becomes the foreground window.
        bool pinned = false;
        bool tookForeground = false;
        DWORD helperPid = 0;
        GetWindowThreadProcessId(helperHwnd, &helperPid);
        auto observeDesktop = [&]() {
            HWND fg = GetForegroundWindow();
            DWORD fgPid = 0;
            if (fg) GetWindowThreadProcessId(fg, &fgPid);
            tookForeground = tookForeground || fgPid == GetCurrentProcessId() || (helperPid && fgPid == helperPid);
            RECT fgRect{}, inter{};
            if (!pinned && fg && fg != helperHwnd &&
                (MonitorFromWindow(fg, MONITOR_DEFAULTTONULL) == d2.monitor ||
                 (DisplayCatalog::GetExtendedFrameBounds(fg, fgRect) && IntersectRect(&inter, &fgRect, &d2.desktopRect)))) {
                pinned = true;
                shared->testForegroundOverride.store(helperHwnd);
            }
        };
        observeDesktop();

        if (hostOk) {
            DWORD aff = 99;
            GetWindowDisplayAffinity(host.OverlayHwnd(), &aff);
            check("smoke_overlay_wda_none", aff == WDA_NONE, aff, 0.0);

            // Configure settings via mailbox (filters off for exact oracle pixel verification)
            Settings s{};
            s.rcas = false; s.deband = false; s.preview = DebugMode::Off;
            s.paperWhiteNits = 203.0f; s.displayPeakNits = 1207.0f;
            {
                HostCommand c{}; c.type = HostCommandType::SetSourceAcknowledgedSdr; c.flag = true;
                EnqueueHostCommand(shared, c);
                HostCommand cs{}; cs.type = HostCommandType::ApplySettings; cs.settings = s; cs.flag = false;
                EnqueueHostCommand(shared, cs);
                HostCommand ca{}; ca.type = HostCommandType::AttachTarget; ca.targetHwnd = helperHwnd; ca.allowSdrForSmoke = true;
                EnqueueHostCommand(shared, ca);
            }

            // Expected interior scRGB values: expanded (HDR) and unexpanded paper-white (SDR)
            const float expScrgb = static_cast<float>(OracleNeutralScrgbNits(kSmokeCode) / 80.0);
            const float expSdrScrgb = static_cast<float>(203.0 * std::pow(kSmokeCode / 255.0, 2.2) / 80.0);
            std::string splitDetail = "no split capture";
            std::string splitMetrics = "{\"lr\":0,\"lg\":0,\"lb\":0,\"rr\":0,\"rg\":0,\"rb\":0,\"expSdr\":0,\"expHdr\":0}";
            uint32_t ddaOracleMatches = 0;
            uint32_t ddaIterations = 0;
            uint32_t wgcSeen = 0, presSeen = 0;
            bool splitOracleMatch = false;
            bool suspendStateOk = false, suspendHiddenOk = false, suspendReadyCleared = false;
            bool resumedVisible = false;
            uint64_t resumePresentsDelta = 0;
            bool resizeContinued = false;

            auto pumpHost = [&](DWORD ms) {
                double end = QpcNowMs() + ms;
                while (QpcNowMs() < end) {
                    PumpMsgs();
                    observeDesktop();
                    KeepHelperUnobstructed(helperHwnd, host.OverlayHwnd());
                    host.Tick();
                    Sleep(8);
                }
            };

            // Phase 1: Wait for production pipeline to prime and verify RAW DDA oracle pixels
            const double phase1Start = QpcNowMs();
            const double phase1Ms = static_cast<double>(durationMs) * 0.55;
            const double phase1End = phase1Start + phase1Ms;
            const double minSampleIntervalMs = std::max(0.0, phase1Ms / 180.0);
            double nextSampleMs = phase1Start;
            while (QpcNowMs() < phase1End) {
                PumpMsgs();
                observeDesktop();
                KeepHelperUnobstructed(helperHwnd, host.OverlayHwnd());
                host.Tick();
                const double nowMs = QpcNowMs();
                if (nowMs >= nextSampleMs) {
                    nextSampleMs = (minSampleIntervalMs > 0.0) ? (nowMs + minSampleIntervalMs) : nowMs;
                    ++ddaIterations;
                    if (ddaOk && IsWindowVisible(host.OverlayHwnd())) {
                        helperClient = getClientScreen(helperHwnd);
                        std::vector<HALF> dh;
                        int sx = helperClient.left - d2.desktopRect.left;
                        int sy = helperClient.top - d2.desktopRect.top;
                        uint32_t cw = static_cast<uint32_t>(helperClient.right - helperClient.left);
                        uint32_t ch = static_cast<uint32_t>(helperClient.bottom - helperClient.top);
                        if (dda.CaptureRegion(dev.Get(), ctx.Get(), sx, sy, cw, ch, dh) && !dh.empty()) {
                            size_t midIdx = (static_cast<size_t>(ch / 2) * cw + (cw / 2)) * 4;
                            float r = XMConvertHalfToFloat(dh[midIdx + 0]);
                            float g = XMConvertHalfToFloat(dh[midIdx + 1]);
                            float b = XMConvertHalfToFloat(dh[midIdx + 2]);
                            // Strict oracle match (no permissive gray fallback)
                            if (std::abs(r - expScrgb) < 0.02f &&
                                std::abs(g - expScrgb) < 0.02f &&
                                std::abs(b - expScrgb) < 0.02f) {
                                ++ddaOracleMatches;
                            }
                        }
                    }
                }
                Sleep(8);
            }
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                wgcSeen = static_cast<uint32_t>(shared->telemetry.consumedFrames);
                presSeen = static_cast<uint32_t>(shared->telemetry.presentedFrames);
            }

            // Cross-process hit test
            DWORD_PTR remoteHit = 0;
            SendMessageTimeoutW(helperHwnd, kMsgSmokeHitTest, 0, 0, SMTO_ABORTIFHUNG, 500, &remoteHit);
            POINT centre{ (helperClient.left + helperClient.right) / 2, (helperClient.top + helperClient.bottom) / 2 };
            bool localHit = (WindowFromPoint(centre) == helperHwnd);
            bool nonTopmost = !(GetWindowLongPtrW(host.OverlayHwnd(), GWL_EXSTYLE) & WS_EX_TOPMOST);

            // Phase 2: Split preview toggle via mailbox
            {
                HostCommand csp{}; csp.type = HostCommandType::ToggleSplit;
                EnqueueHostCommand(shared, csp);
            }
            pumpHost(300);
            if (ddaOk) {
                helperClient = getClientScreen(helperHwnd);
                std::vector<HALF> dh;
                int sx = helperClient.left - d2.desktopRect.left;
                int sy = helperClient.top - d2.desktopRect.top;
                uint32_t cw = static_cast<uint32_t>(helperClient.right - helperClient.left);
                uint32_t ch = static_cast<uint32_t>(helperClient.bottom - helperClient.top);
                if (dda.CaptureRegion(dev.Get(), ctx.Get(), sx, sy, cw, ch, dh) && !dh.empty()) {
                    size_t leftIdx = (static_cast<size_t>(ch / 2) * cw + (cw / 4)) * 4;
                    size_t rightIdx = (static_cast<size_t>(ch / 2) * cw + ((cw * 3) / 4)) * 4;
                    float lr = XMConvertHalfToFloat(dh[leftIdx + 0]);
                    float lg = XMConvertHalfToFloat(dh[leftIdx + 1]);
                    float lb = XMConvertHalfToFloat(dh[leftIdx + 2]);
                    float rr = XMConvertHalfToFloat(dh[rightIdx + 0]);
                    float rg = XMConvertHalfToFloat(dh[rightIdx + 1]);
                    float rb = XMConvertHalfToFloat(dh[rightIdx + 2]);
                    // Strict oracle check on BOTH halves of Split SDR/HDR preview
                    bool leftOk = (std::abs(lr - expSdrScrgb) < 0.02f && std::abs(lg - expSdrScrgb) < 0.02f && std::abs(lb - expSdrScrgb) < 0.02f);
                    bool rightOk = (std::abs(rr - expScrgb) < 0.02f && std::abs(rg - expScrgb) < 0.02f && std::abs(rb - expScrgb) < 0.02f);
                    splitOracleMatch = leftOk && rightOk &&
                                       std::abs(expScrgb - expSdrScrgb) > 0.2f && std::abs(rr - lr) > 0.2f;
                    char det[128]{};
                    std::snprintf(det, sizeof(det), "left=%.4f exp=%.4f right=%.4f exp=%.4f", lr, expSdrScrgb, rr, expScrgb);
                    splitDetail = det;
                    char mj[256]{};
                    std::snprintf(mj, sizeof(mj),
                                  "{\"lr\":%.6f,\"lg\":%.6f,\"lb\":%.6f,\"rr\":%.6f,\"rg\":%.6f,\"rb\":%.6f,\"expSdr\":%.6f,\"expHdr\":%.6f}",
                                  lr, lg, lb, rr, rg, rb, expSdrScrgb, expScrgb);
                    splitMetrics = mj;
                }
            }

            // Phase 3: Real Suspend/Resume via overlapping sibling
            WNDCLASSW swc{};
            swc.hInstance = GetModuleHandleW(nullptr);
            swc.lpfnWndProc = DefWindowProcW;
            swc.lpszClassName = kSmokeSiblingClass;
            RegisterClassW(&swc);
            HWND occSib = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kSmokeSiblingClass, L"", WS_POPUP,
                                          helperClient.left, helperClient.top,
                                          helperClient.right - helperClient.left, helperClient.bottom - helperClient.top,
                                          nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            SetWindowPos(occSib, HWND_TOP, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
            pumpHost(120);
            suspendStateOk = (host.State() == OverlayState::Suspended);
            suspendHiddenOk = !IsWindowVisible(host.OverlayHwnd());
            suspendReadyCleared = !host.IsRenderReady();
            DestroyWindow(occSib);
            uint64_t presAtResumeStart = 0;
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                presAtResumeStart = shared->telemetry.presentedFrames;
            }
            pumpHost(650);
            uint64_t presAfterResume = 0;
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                presAfterResume = shared->telemetry.presentedFrames;
            }
            // Strict resume assertion: must return to Visible with new frames presented!
            resumedVisible = (host.State() == OverlayState::Visible);
            resumePresentsDelta = (presAfterResume > presAtResumeStart) ? (presAfterResume - presAtResumeStart) : 0;

            // Phase 4: Titled-window resize (ContentSize > client) must continue presenting without freezing!
            uint64_t presBeforeResize = 0;
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                presBeforeResize = shared->telemetry.presentedFrames;
            }
            SendMessageTimeoutW(helperHwnd, kMsgSmokeResize, kHelperResizedW, kHelperResizedH,
                                SMTO_ABORTIFHUNG, 500, nullptr);
            pumpHost(650);
            std::string resizedDetail;
            FootprintMetrics resizedFm{};
            bool resizedOk = HelperFootprintOk(helperHwnd, corner, resizedDetail, &resizedFm);
            {
                // The resize must actually have happened, not merely been requested.
                RECT cr{};
                GetClientRect(helperHwnd, &cr);
                resizedOk = resizedOk && cr.right == static_cast<LONG>(kHelperResizedW) &&
                            cr.bottom == static_cast<LONG>(kHelperResizedH);
            }
            uint64_t presAfterResize = 0;
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                presAfterResize = shared->telemetry.presentedFrames;
            }
            resizeContinued = (presAfterResize > presBeforeResize);

            // Phase 5: Panic detach via mailbox
            {
                HostCommand cp{}; cp.type = HostCommandType::PanicHideAndDetach;
                EnqueueHostCommand(shared, cp);
            }
            pumpHost(120);
            bool panicOk = (host.State() == OverlayState::Detached) && !IsWindowVisible(host.OverlayHwnd());

            // Errors are sampled only after every worker has been joined.
            host.Shutdown();
            realErrors = shared->errorCount.load();
            const uint64_t injectedErrors = shared->injectedErrorCount.load();
            std::string lastErrUtf8;
            if (realErrors > 0) {
                std::lock_guard<std::mutex> lock(shared->mutex);
                lastErrUtf8 = WideToUtf8(shared->telemetry.lastError);
            }
            observeDesktop();
            const std::string policyMetrics = std::string("{\"policyMode\":\"") +
                (pinned ? "pinned_helper" : "real_foreground") + "\"}";
            check("smoke_foreground_policy_input", true, 1.0, 1.0,
                  pinned ? "pinned to helper: the active window was on Display 2" : "real foreground window",
                  policyMetrics);
            check("smoke_foreground_preserved", !tookForeground, tookForeground ? 0.0 : 1.0, 1.0);
            check("smoke_runtime_errors", realErrors == 0 && injectedErrors == 0,
                  static_cast<double>(realErrors + injectedErrors), 0.0, lastErrUtf8);
            check("smoke_wgc_frames", wgcSeen >= 10, wgcSeen, 10.0);
            check("smoke_presents", presSeen >= 10, presSeen, 10.0);
            {
                char ddaJson[96]{};
                std::snprintf(ddaJson, sizeof(ddaJson),
                              "{\"matches\":%u,\"iterations\":%u}", ddaOracleMatches, ddaIterations);
                check("smoke_dda_oracle_matches",
                      ddaOracleMatches >= 5 && ddaOracleMatches <= ddaIterations &&
                      ddaIterations >= 5 && ddaIterations <= 250,
                      ddaOracleMatches, 5.0, "", ddaJson);
            }
            check("smoke_split_preview", splitOracleMatch, splitOracleMatch ? 1.0 : 0.0, 1.0, splitDetail, splitMetrics);
            {
                char hitJson[64]{};
                std::snprintf(hitJson, sizeof(hitJson), "{\"localHit\":%d,\"remoteHit\":%d}",
                              localHit ? 1 : 0, remoteHit == 1 ? 1 : 0);
                check("smoke_cross_process_hit", localHit && remoteHit == 1, static_cast<double>(remoteHit), 1.0, "", hitJson);
            }
            check("smoke_normal_z_band", nonTopmost, nonTopmost ? 1.0 : 0.0, 1.0);
            {
                const bool suspendVerified = suspendStateOk && suspendHiddenOk && suspendReadyCleared;
                const bool resumedCleanly = resumedVisible && resumePresentsDelta > 0;
                char susJson[160]{};
                std::snprintf(susJson, sizeof(susJson),
                              "{\"suspended\":%d,\"hidden\":%d,\"readyCleared\":%d,\"resumedVisible\":%d,\"resumePresentsDelta\":%llu}",
                              suspendStateOk ? 1 : 0, suspendHiddenOk ? 1 : 0, suspendReadyCleared ? 1 : 0,
                              resumedVisible ? 1 : 0, static_cast<unsigned long long>(resumePresentsDelta));
                check("smoke_suspend_resets_ready", suspendVerified && resumedCleanly,
                      (suspendVerified && resumedCleanly) ? 1.0 : 0.0, 1.0, "", susJson);
            }
            check("smoke_titled_resize_no_freeze", resizeContinued, static_cast<double>(presAfterResize - presBeforeResize), 0.0);
            {
                char rmjson[160]{};
                std::snprintf(rmjson, sizeof(rmjson),
                              "{\"outerW\":%ld,\"outerH\":%ld,\"clientW\":%ld,\"clientH\":%ld,\"inCorner\":%d}",
                              resizedFm.outerW, resizedFm.outerH, resizedFm.clientW, resizedFm.clientH, resizedFm.inCorner ? 1 : 0);
                check("smoke_helper_resized_footprint", resizedOk, resizedOk ? 1.0 : 0.0, 1.0, resizedDetail, rmjson);
            }
            check("smoke_panic_hide_mailbox", panicOk, panicOk ? 1.0 : 0.0, 1.0);
        }
    }


    // Every attempted host, including one that failed to initialize, is counted here: it has
    // been destroyed (all workers joined) by the end of the block above.
    if (attempted) realErrors = attempted->errorCount.load() + attempted->injectedErrorCount.load();

    char sum[256]{};
    std::snprintf(sum, sizeof(sum),
        "{\"summary\":true,\"run\":%d,\"failed\":%d,\"skipped\":%d,\"errorCount\":%llu}",
        run, failed, skipped, realErrors);
    WriteStreamLine(STD_OUTPUT_HANDLE, sum);
    return (failed == 0 && realErrors == 0) ? 0 : 1;
}

} // namespace wgc_itm
