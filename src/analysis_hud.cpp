#include "analysis_hud.h"

namespace wgc_itm {

const wchar_t* AnalysisHud::ViewLabel(DebugMode view) {
    switch (view) {
    case DebugMode::Split:   return L"Split SDR / HDR";
    case DebugMode::Heatmap: return L"Nit Heatmap";
    case DebugMode::Gate:    return L"Smoothing Map";
    case DebugMode::Gamut:   return L"Gamut / CSP Map";
    case DebugMode::Clip:    return L"Highlight / Clip Map";
    default:                 return L"Normal HDR";
    }
}

std::wstring AnalysisHud::FormatText(const HudData& d) {
    wchar_t buf[640]{};
    const wchar_t* curve = (d.curve == ToneCurve::Rational) ? L"Classic"
                         : (d.curve == ToneCurve::RenoFX) ? L"RenoFX ITM" : L"PQ Quartic";
    const wchar_t* view = d.maskOverlay ? L"Mask Overlay" : ViewLabel(d.view);
    if (!d.hasMetrics) {
        std::swprintf(buf, std::size(buf),
                      L"WGC HDR ANALYSIS\n%ls \u00B7 Peak %.0f \u00B7 Paper %.0f nits\nWaiting for metrics...\n\n\n\nView: %ls",
                      curve, d.peakNits, d.paperNits, view);
        return buf;
    }
    const LiliumMetrics& m = d.metrics;
    const double n = (m.valid > 0u) ? static_cast<double>(m.valid) : 1.0;
    auto pct = [n](uint32_t c) { return 100.0 * static_cast<double>(c) / n; };
    std::swprintf(buf, std::size(buf),
                  L"WGC HDR ANALYSIS\n"
                  L"%ls \u00B7 Peak %.0f \u00B7 Paper %.0f nits\n"
                  L"MaxCLL  %7.1f   Session Max %7.1f\n"
                  L"MaxFALL %7.1f   Avg %6.1f   Min %6.3f\n"
                  L"> Paper %5.1f%%    > 1000 nits %5.2f%%\n"
                  L"709 %5.1f  P3 %4.1f  2020 %4.1f  OOG %4.1f %%\n"
                  L"View: %ls",
                  curve, d.peakNits, d.paperNits,
                  std::max(0.0f, m.maxCll), d.sessionMaxCll,
                  d.sessionMaxFall, std::max(0.0f, m.meanY), std::max(0.0f, m.minY),
                  pct(m.gtPaper), pct(m.gt1000),
                  pct(m.c709), pct(m.cP3), pct(m.c2020), pct(m.cOog),
                  view);
    return buf;
}

bool AnalysisHud::Init(std::wstring& outErr) {
    if (rt_) return true;
    Shutdown();
    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(wic.GetAddressOf()));
    if (SUCCEEDED(hr)) {
        hr = wic->CreateBitmap(kHudWidth, kHudHeight, GUID_WICPixelFormat32bppPRGBA, WICBitmapCacheOnLoad,
                               bitmap_.GetAddressOf());
    }
    if (SUCCEEDED(hr)) hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf());
    if (SUCCEEDED(hr)) {
        const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_R8G8B8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        hr = d2d_->CreateWicBitmapRenderTarget(bitmap_.Get(), props, rt_.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
        hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()));
    }
    if (SUCCEEDED(hr)) {
        hr = dwrite_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                       DWRITE_FONT_STRETCH_NORMAL, 20.0f, L"en-us", titleFmt_.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
        hr = dwrite_->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                       DWRITE_FONT_STRETCH_NORMAL, 17.0f, L"en-us", bodyFmt_.GetAddressOf());
    }
    if (SUCCEEDED(hr)) hr = rt_->CreateSolidColorBrush(D2D1::ColorF(0x5CE1F0), brTitle_.GetAddressOf());
    if (SUCCEEDED(hr)) hr = rt_->CreateSolidColorBrush(D2D1::ColorF(0xF2F5FA), brText_.GetAddressOf());
    if (SUCCEEDED(hr)) hr = rt_->CreateSolidColorBrush(D2D1::ColorF(0xA8B4C6), brMuted_.GetAddressOf());
    if (FAILED(hr)) {
        wchar_t buf[64]{};
        std::swprintf(buf, 64, L"HUD init failed (0x%08X)", static_cast<unsigned>(hr));
        outErr = buf;
        Shutdown();
        return false;
    }
    bodyFmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    titleFmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    // ClearType needs an opaque background; the panel is transparent.
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return true;
}

bool AnalysisHud::Render(const std::wstring& text, std::vector<uint8_t>& outRgba, std::wstring& outErr) {
    if (!Init(outErr)) return false;
    rt_->BeginDraw();
    rt_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    size_t start = 0;
    int line = 0;
    while (start <= text.size() && line < 7) {
        size_t end = text.find(L'\n', start);
        if (end == std::wstring::npos) end = text.size();
        if (end > start) {
            const float y = (line == 0) ? 7.0f : 12.0f + 27.0f * static_cast<float>(line);
            ID2D1Brush* brush = (line == 0) ? static_cast<ID2D1Brush*>(brTitle_.Get())
                              : (line == 1 || line == 6) ? static_cast<ID2D1Brush*>(brMuted_.Get())
                              : static_cast<ID2D1Brush*>(brText_.Get());
            rt_->DrawTextW(text.c_str() + start, static_cast<UINT32>(end - start),
                           (line == 0) ? titleFmt_.Get() : bodyFmt_.Get(),
                           D2D1::RectF(14.0f, y, static_cast<float>(kHudWidth) - 6.0f, y + 27.0f),
                           brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        start = end + 1;
        ++line;
    }
    HRESULT hr = rt_->EndDraw();
    if (SUCCEEDED(hr)) {
        outRgba.resize(static_cast<size_t>(kHudWidth) * kHudHeight * 4);
        hr = bitmap_->CopyPixels(nullptr, kHudWidth * 4u, static_cast<UINT>(outRgba.size()), outRgba.data());
    }
    if (FAILED(hr)) {
        outErr = L"HUD draw failed";
        Shutdown();
        return false;
    }
    return true;
}

void AnalysisHud::Shutdown() noexcept {
    brTitle_.Reset();
    brText_.Reset();
    brMuted_.Reset();
    titleFmt_.Reset();
    bodyFmt_.Reset();
    dwrite_.Reset();
    rt_.Reset();
    d2d_.Reset();
    bitmap_.Reset();
}

} // namespace wgc_itm
