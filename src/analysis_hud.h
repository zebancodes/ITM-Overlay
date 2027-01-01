#pragma once

#include "common.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>

namespace wgc_itm {

struct HudData {
    ToneCurve curve = ToneCurve::SmoothPQ;
    DebugMode view = DebugMode::Off;
    bool maskOverlay = false; // temporary cyan mask view on top of `view`
    float peakNits = 1207.0f;
    float paperNits = 203.0f;
    float sessionMaxCll = 0.0f;
    float sessionMaxFall = 0.0f;
    bool hasMetrics = false;
    LiliumMetrics metrics{};
};

// Renders the corner metrics panel offscreen into a premultiplied R8G8B8A8 bitmap
// (IWICBitmap + Direct2D WIC render target + DirectWrite; no D2D/FP16 swapchain interop).
class AnalysisHud {
public:
    static std::wstring FormatText(const HudData& d);
    static const wchar_t* ViewLabel(DebugMode view);

    bool Render(const std::wstring& text, std::vector<uint8_t>& outRgba, std::wstring& outErr);
    void Shutdown() noexcept;

private:
    bool Init(std::wstring& outErr);

    ComPtr<IWICBitmap> bitmap_;
    ComPtr<ID2D1Factory> d2d_;
    ComPtr<ID2D1RenderTarget> rt_;
    ComPtr<IDWriteFactory> dwrite_;
    ComPtr<IDWriteTextFormat> titleFmt_;
    ComPtr<IDWriteTextFormat> bodyFmt_;
    ComPtr<ID2D1SolidColorBrush> brTitle_;
    ComPtr<ID2D1SolidColorBrush> brText_;
    ComPtr<ID2D1SolidColorBrush> brMuted_;
};

} // namespace wgc_itm
