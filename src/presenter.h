#pragma once

#include "common.h"

namespace wgc_itm {

// Option A presenter ONLY (CreateSwapChainForHwnd, FLIP_DISCARD, FP16 G10 P709,
// waitable object, optional ALLOW_TEARING with synchronized fallback).
// No DirectComposition in v1.
class HdrPresenter {
public:
    HdrPresenter() = default;
    ~HdrPresenter();
    HdrPresenter(const HdrPresenter&) = delete;
    HdrPresenter& operator=(const HdrPresenter&) = delete;

    bool Create(ID3D11Device* device, IDXGIFactory5* factory, HWND overlayHwnd,
                uint32_t width, uint32_t height, bool requestTearing,
                HRESULT& outHr, std::wstring& outErr);
    bool Resize(ID3D11Device* device, uint32_t width, uint32_t height,
                HRESULT& outHr, std::wstring& outErr);
    HRESULT Present(bool& outOccluded);
    void Shutdown(ID3D11DeviceContext* ctx) noexcept;

    bool IsValid() const { return valid_ && swapChain_ && backRtv_; }
    HANDLE WaitableHandle() const { return waitable_; }
    ID3D11RenderTargetView* BackRtv() const { return backRtv_.Get(); }
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    bool TearingRequested() const { return tearingRequested_; }
    bool TearingActive() const { return tearingActive_; }
    uint32_t ColorSpaceSupport() const { return colorSpaceSupport_; }

    // [P1-2] Permit state management:
    // Clear hasPermit ONLY when Present() returns S_OK.
    // Retain hasPermit on skip, DXGI_STATUS_OCCLUDED, and across ResizeBuffers.
    bool HasPermit() const { return hasPermit_; }
    void SetPermitAcquired() { hasPermit_ = true; }
    void ResetPermitOnRecreate() { hasPermit_ = false; }

    bool QueryMediaStats(int& outMode);

private:
    bool BuildRtvAndColorSpace(ID3D11Device* device, HRESULT& outHr, std::wstring& outErr);

    ComPtr<IDXGISwapChain3> swapChain_;
    ComPtr<ID3D11RenderTargetView> backRtv_;
    HANDLE waitable_ = nullptr; // Duplicated handle returned by DXGI; closed in Shutdown()
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    UINT flags_ = 0;
    bool tearingRequested_ = false;
    bool tearingActive_ = false;
    bool hasPermit_ = false;
    bool valid_ = false;
    uint32_t colorSpaceSupport_ = 0;
};

} // namespace wgc_itm
