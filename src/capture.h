#pragma once

#include "common.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

namespace wgc_itm {

struct CaptureSignals {
    HANDLE frameEvent = nullptr;
    HANDLE closedEvent = nullptr;
    std::atomic<bool> closed{false};
    std::atomic<bool> revoked{false};
    std::atomic<uint64_t> callbacks{0};
    std::atomic<uint64_t> lastCallbackQpc{0};
    uint64_t generation = 0;

    CaptureSignals() {
        frameEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        closedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~CaptureSignals() {
        SafeCloseHandle(frameEvent);
        SafeCloseHandle(closedEvent);
    }
    CaptureSignals(const CaptureSignals&) = delete;
    CaptureSignals& operator=(const CaptureSignals&) = delete;
};

struct CapturedFrame {
    // [P1-1] Move-only frame guard: keeps WGC pool slot locked until CopySubresourceRegion is queued.
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame{nullptr};
    ComPtr<ID3D11Texture2D> texture;
    uint32_t contentW = 0;
    uint32_t contentH = 0;
    uint32_t texW = 0;
    uint32_t texH = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    int64_t systemRelativeTime100ns = 0;
    uint64_t dequeueQpcTicks = 0;
    uint32_t supersededInDrain = 0;
    bool valid = false;

    CapturedFrame() = default;
    ~CapturedFrame() noexcept { Release(); }
    CapturedFrame(const CapturedFrame&) = delete;
    CapturedFrame& operator=(const CapturedFrame&) = delete;
    CapturedFrame(CapturedFrame&& o) noexcept
        : frame(std::move(o.frame)),
          texture(std::move(o.texture)),
          contentW(o.contentW), contentH(o.contentH),
          texW(o.texW), texH(o.texH),
          format(o.format),
          systemRelativeTime100ns(o.systemRelativeTime100ns),
          dequeueQpcTicks(o.dequeueQpcTicks),
          supersededInDrain(o.supersededInDrain),
          valid(o.valid) {
        o.frame = nullptr;
        o.valid = false;
    }
    CapturedFrame& operator=(CapturedFrame&& o) noexcept {
        if (this != &o) {
            Release();
            frame = std::move(o.frame);
            texture = std::move(o.texture);
            contentW = o.contentW; contentH = o.contentH;
            texW = o.texW; texH = o.texH;
            format = o.format;
            systemRelativeTime100ns = o.systemRelativeTime100ns;
            dequeueQpcTicks = o.dequeueQpcTicks;
            supersededInDrain = o.supersededInDrain;
            valid = o.valid;
            o.frame = nullptr;
            o.valid = false;
        }
        return *this;
    }
    void Release() noexcept {
        texture.Reset();
        if (frame) {
            try { frame.Close(); } catch (...) {}
            frame = nullptr;
        }
        valid = false;
    }
};

class WindowCapture {
public:
    WindowCapture() = default;
    ~WindowCapture();
    WindowCapture(const WindowCapture&) = delete;
    WindowCapture& operator=(const WindowCapture&) = delete;

    static bool IsSupported();
    bool Start(ID3D11Device* device, HWND targetHwnd, uint64_t generation,
               bool requestBorderless, std::wstring& outErr);
    void Stop() noexcept;
    bool IsActive() const { return active_; }
    bool IsClosed() const { return signals_ && signals_->closed.load(std::memory_order_acquire); }
    HANDLE FrameEvent() const { return signals_ ? signals_->frameEvent : nullptr; }
    HANDLE ClosedEvent() const { return signals_ ? signals_->closedEvent : nullptr; }
    std::shared_ptr<CaptureSignals> Signals() const { return signals_; }

    uint32_t CurrentContentW() const { return poolW_; }
    uint32_t CurrentContentH() const { return poolH_; }
    bool BorderlessRequested() const { return borderlessRequested_; }
    bool BorderReadbackFalse() const { return borderReadbackFalse_; }
    bool RateLimited() const { return rateLimited_; }
    bool CursorDisabled() const { return cursorDisabled_; }
    uint64_t SupersededTotal() const { return supersededTotal_; }
    uint64_t DrainFaults() const { return drainFaults_; }
    uint64_t ConsumedTotal() const { return consumedTotal_; }

    bool RecreatePoolIfSizeChanged(uint32_t newW, uint32_t newH, std::wstring& outErr);
    bool DrainLatest(CapturedFrame& outFrame, std::atomic<bool>& cancelFlag, std::wstring& outErr);

private:
    bool TryStartInternal(ID3D11Device* device, HWND targetHwnd, uint64_t generation,
                          bool requestBorderless, std::wstring& outErr);

    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice winrtDevice_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item_{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool pool_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session_{nullptr};
    winrt::event_token frameToken_{};
    winrt::event_token closedToken_{};
    bool hasFrameToken_ = false;
    bool hasClosedToken_ = false;
    std::shared_ptr<CaptureSignals> signals_;

    uint32_t poolW_ = 0;
    uint32_t poolH_ = 0;
    bool active_ = false;
    bool borderlessRequested_ = false;
    bool borderReadbackFalse_ = false;
    bool rateLimited_ = false;
    bool cursorDisabled_ = false;
    uint64_t supersededTotal_ = 0;
    uint64_t drainFaults_ = 0;
    uint64_t consumedTotal_ = 0;
};

} // namespace wgc_itm
