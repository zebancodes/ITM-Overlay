#include "presenter.h"

namespace wgc_itm {

namespace {
constexpr DXGI_FORMAT kSwapFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_COLOR_SPACE_TYPE kScRgbSpace = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
constexpr uint64_t kMaxSwapBytes = 256ull * 1024ull * 1024ull;
} // namespace

HdrPresenter::~HdrPresenter() {
    Shutdown(nullptr);
}

bool HdrPresenter::BuildRtvAndColorSpace(ID3D11Device* device, HRESULT& outHr, std::wstring& outErr) {
    backRtv_.Reset();
    UINT support = 0;
    outHr = swapChain_->CheckColorSpaceSupport(kScRgbSpace, &support);
    if (FAILED(outHr) || (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) == 0) {
        outErr = L"G10_NONE_P709 color space unsupported";
        if (SUCCEEDED(outHr)) outHr = DXGI_ERROR_UNSUPPORTED;
        return false;
    }
    colorSpaceSupport_ = support;

    outHr = swapChain_->SetColorSpace1(kScRgbSpace);
    if (FAILED(outHr)) {
        outErr = L"SetColorSpace1(G10_NONE_P709) failed";
        return false;
    }

    ComPtr<ID3D11Texture2D> backBuf;
    outHr = swapChain_->GetBuffer(0, IID_PPV_ARGS(backBuf.GetAddressOf()));
    if (FAILED(outHr) || !backBuf) {
        outErr = L"SwapChain GetBuffer(0) failed";
        return false;
    }

    outHr = device->CreateRenderTargetView(backBuf.Get(), nullptr, backRtv_.GetAddressOf());
    if (FAILED(outHr) || !backRtv_) {
        outErr = L"CreateRenderTargetView failed";
        return false;
    }
    valid_ = true;
    return true;
}

bool HdrPresenter::Create(ID3D11Device* device, IDXGIFactory5* factory, HWND overlayHwnd,
                          uint32_t width, uint32_t height, bool requestTearing,
                          HRESULT& outHr, std::wstring& outErr) {
    Shutdown(nullptr);
    outHr = E_FAIL;
    if (!device || !factory || !overlayHwnd) {
        outErr = L"Invalid presenter arguments";
        return false;
    }
    uint64_t bytes = 0;
    if (!CheckedAllocSize(width, height, 8, kMaxSwapBytes, bytes)) {
        outErr = L"Swap chain dimensions out of budget";
        outHr = E_INVALIDARG;
        return false;
    }

    BOOL allowTear = FALSE;
    if (requestTearing) {
        factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTear, sizeof(allowTear));
    }

    auto tryCreate = [&](bool useTear) -> bool {
        tearingRequested_ = requestTearing;
        tearingActive_ = useTear;
        flags_ = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                 (useTear ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);

        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = width;
        d.Height = height;
        d.Format = kSwapFormat;
        d.Stereo = FALSE;
        d.SampleDesc.Count = 1;
        d.SampleDesc.Quality = 0;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.Scaling = DXGI_SCALING_STRETCH;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        d.Flags = flags_;

        ComPtr<IDXGISwapChain1> sc1;
        outHr = factory->CreateSwapChainForHwnd(device, overlayHwnd, &d, nullptr, nullptr, sc1.GetAddressOf());
        if (FAILED(outHr) || !sc1) {
            outErr = L"CreateSwapChainForHwnd failed";
            return false;
        }
        factory->MakeWindowAssociation(overlayHwnd, DXGI_MWA_NO_ALT_ENTER);

        outHr = sc1.As(&swapChain_);
        if (FAILED(outHr) || !swapChain_) {
            outErr = L"QueryInterface IDXGISwapChain3 failed";
            return false;
        }
        outHr = swapChain_->SetMaximumFrameLatency(1);
        if (FAILED(outHr)) {
            outErr = L"SetMaximumFrameLatency(1) failed";
            return false;
        }
        waitable_ = swapChain_->GetFrameLatencyWaitableObject();
        if (!waitable_) {
            outHr = E_HANDLE;
            outErr = L"GetFrameLatencyWaitableObject returned null";
            return false;
        }

        hasPermit_ = false; // [P1-2] fresh swap chain starts without a consumed permit
        if (!BuildRtvAndColorSpace(device, outHr, outErr)) return false;
        width_ = width;  // committed only once the RTV and color space succeeded
        height_ = height;
        return true;
    };

    if (tryCreate(requestTearing && allowTear != FALSE)) {
        return true;
    }

    // If tearing create failed with a non-device-loss error, retry once in synchronized mode.
    if (requestTearing && allowTear != FALSE && !IsDeviceLostHr(outHr)) {
        Shutdown(nullptr);
        if (tryCreate(false)) {
            return true;
        }
    }

    Shutdown(nullptr);
    return false;
}

bool HdrPresenter::Resize(ID3D11Device* device, uint32_t width, uint32_t height,
                          HRESULT& outHr, std::wstring& outErr) {
    outHr = E_FAIL;
    if (!device || !swapChain_) {
        outErr = L"Presenter not initialized";
        return false;
    }
    uint64_t bytes = 0;
    if (!CheckedAllocSize(width, height, 8, kMaxSwapBytes, bytes)) {
        valid_ = false;
        outErr = L"Resize dimensions out of budget";
        outHr = E_INVALIDARG;
        return false;
    }

    valid_ = false;
    backRtv_.Reset();

    // [P1-2] Preserve hasPermit_ across ResizeBuffers!
    outHr = swapChain_->ResizeBuffers(2, width, height, kSwapFormat, flags_);
    if (FAILED(outHr)) {
        outErr = L"ResizeBuffers failed";
        return false;
    }
    if (!BuildRtvAndColorSpace(device, outHr, outErr)) return false;
    width_ = width;  // committed only once the RTV and color space succeeded
    height_ = height;
    return true;
}

HRESULT HdrPresenter::Present(bool& outOccluded) {
    outOccluded = false;
    if (!valid_ || !swapChain_) return E_FAIL;

    HRESULT hr = tearingActive_
        ? swapChain_->Present(0, DXGI_PRESENT_ALLOW_TEARING)
        : swapChain_->Present(1, 0);

    // [P1-2] Clear hasPermit_ ONLY when Present() returns S_OK!
    if (hr == S_OK) {
        hasPermit_ = false;
    } else if (hr == DXGI_STATUS_OCCLUDED) {
        outOccluded = true;
        // Retain hasPermit_ = true
    } else if (hr == DXGI_ERROR_INVALID_CALL && tearingActive_) {
        // Leave caller to rebuild synchronized A if needed
    }
    return hr;
}

bool HdrPresenter::QueryMediaStats(int& outMode) {
    outMode = -1;
    if (!swapChain_) return false;
    ComPtr<IDXGISwapChainMedia> media;
    if (FAILED(swapChain_.As(&media)) || !media) return false;
    DXGI_FRAME_STATISTICS_MEDIA stats{};
    if (FAILED(media->GetFrameStatisticsMedia(&stats))) return false;
    outMode = static_cast<int>(stats.CompositionMode);
    return true;
}

void HdrPresenter::Shutdown(ID3D11DeviceContext* ctx) noexcept {
    valid_ = false;
    if (ctx) {
        ID3D11RenderTargetView* nullRtv[1] = { nullptr };
        ctx->OMSetRenderTargets(1, nullRtv, nullptr);
    }
    backRtv_.Reset();
    SafeCloseHandle(waitable_);
    swapChain_.Reset();
    width_ = 0;
    height_ = 0;
    hasPermit_ = false;
    tearingActive_ = false;
    tearingRequested_ = false;
    colorSpaceSupport_ = 0;
}

} // namespace wgc_itm
