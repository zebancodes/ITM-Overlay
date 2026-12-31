#include "capture.h"

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

namespace wgc_itm {

namespace wc = winrt::Windows::Graphics::Capture;
namespace dx = winrt::Windows::Graphics::DirectX;

WindowCapture::~WindowCapture() {
    Stop();
}

bool WindowCapture::IsSupported() {
    try {
        return wc::GraphicsCaptureSession::IsSupported();
    } catch (...) {
        return false;
    }
}

bool WindowCapture::TryStartInternal(ID3D11Device* device, HWND targetHwnd, uint64_t generation,
                                     bool requestBorderless, std::wstring& outErr) {
    Stop();
    if (!device || !targetHwnd || !IsWindow(targetHwnd)) {
        outErr = L"Invalid capture device or target window";
        return false;
    }
    if (!IsSupported()) {
        outErr = L"WGC GraphicsCaptureSession not supported";
        return false;
    }

    try {
        auto interop = winrt::get_activation_factory<wc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wc::GraphicsCaptureItem item{nullptr};
        HRESULT hr = interop->CreateForWindow(
            targetHwnd,
            winrt::guid_of<wc::GraphicsCaptureItem>(),
            winrt::put_abi(item));
        if (FAILED(hr) || !item) {
            wchar_t buf[64]{};
            std::swprintf(buf, 64, L"CreateForWindow failed (0x%08X)", static_cast<unsigned>(hr));
            outErr = buf;
            return false;
        }

        auto sz = item.Size();
        if (sz.Width <= 0 || sz.Height <= 0) {
            outErr = L"WGC item has empty ContentSize";
            return false;
        }

        ComPtr<IDXGIDevice> dxgiDev;
        hr = device->QueryInterface(IID_PPV_ARGS(dxgiDev.GetAddressOf()));
        if (FAILED(hr)) {
            outErr = L"QueryInterface IDXGIDevice failed";
            return false;
        }

        dx::Direct3D11::IDirect3DDevice winrtDev{nullptr};
        hr = CreateDirect3D11DeviceFromDXGIDevice(
            dxgiDev.Get(),
            reinterpret_cast<::IInspectable**>(winrt::put_abi(winrtDev)));
        if (FAILED(hr) || !winrtDev) {
            outErr = L"CreateDirect3D11DeviceFromDXGIDevice failed";
            return false;
        }

        auto signals = std::make_shared<CaptureSignals>();
        signals->generation = generation;
        if (!signals->frameEvent || !signals->closedEvent) {
            outErr = L"Failed to create capture signal events";
            return false;
        }

        auto pool = wc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrtDev,
            dx::DirectXPixelFormat::R16G16B16A16Float,
            3,
            sz);

        auto frameToken = pool.FrameArrived(
            [sig = signals](auto const&, auto const&) noexcept {
                if (sig->revoked.load(std::memory_order_acquire)) return;
                sig->lastCallbackQpc.store(QpcNowTicks(), std::memory_order_release);
                sig->callbacks.fetch_add(1, std::memory_order_relaxed);
                SetEvent(sig->frameEvent);
            });

        auto closedToken = item.Closed(
            [sig = signals](auto const&, auto const&) noexcept {
                if (sig->revoked.load(std::memory_order_acquire)) return;
                sig->closed.store(true, std::memory_order_release);
                SetEvent(sig->closedEvent);
                SetEvent(sig->frameEvent);
            });

        auto session = pool.CreateCaptureSession(item);

        // Require cursor capture disabled to avoid duplicate pointers
        bool cursorOff = false;
        try {
            session.IsCursorCaptureEnabled(false);
            cursorOff = !session.IsCursorCaptureEnabled();
        } catch (...) {
            cursorOff = false;
        }
        if (!cursorOff) {
            pool.FrameArrived(frameToken);
            item.Closed(closedToken);
            session.Close();
            pool.Close();
            outErr = L"Unable to disable WGC cursor capture";
            return false;
        }

        // Best-effort IncludeSecondaryWindows(false)
        try {
            if (auto s6 = session.try_as<wc::IGraphicsCaptureSession6>()) {
                s6.IncludeSecondaryWindows(false);
            }
        } catch (...) {
            // Optional interface; ignore
        }

        // Best-effort Session5 MinUpdateInterval(0)
        bool rateLimited = true;
        try {
            if (auto s5 = session.try_as<wc::IGraphicsCaptureSession5>()) {
                s5.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{0});
                rateLimited = (s5.MinUpdateInterval().count() != 0);
            }
        } catch (...) {
            rateLimited = true;
        }

        // Best-effort Session3 IsBorderRequired(false) without prompting
        bool borderReq = false;
        bool borderFalse = false;
        if (requestBorderless) {
            try {
                using winrt::Windows::Security::Authorization::AppCapabilityAccess::AppCapability;
                using winrt::Windows::Security::Authorization::AppCapabilityAccess::AppCapabilityAccessStatus;
                auto status = AppCapability::Create(L"graphicsCaptureWithoutBorder").CheckAccess();
                if (status == AppCapabilityAccessStatus::Allowed) {
                    if (auto s3 = session.try_as<wc::IGraphicsCaptureSession3>()) {
                        borderReq = true;
                        s3.IsBorderRequired(false);
                        borderFalse = !s3.IsBorderRequired();
                    }
                }
            } catch (...) {
                borderFalse = false;
            }
        }

        session.StartCapture();

        signals_ = std::move(signals);
        winrtDevice_ = std::move(winrtDev);
        item_ = std::move(item);
        pool_ = std::move(pool);
        session_ = std::move(session);
        frameToken_ = frameToken;
        closedToken_ = closedToken;
        hasFrameToken_ = true;
        hasClosedToken_ = true;
        poolW_ = static_cast<uint32_t>(sz.Width);
        poolH_ = static_cast<uint32_t>(sz.Height);
        borderlessRequested_ = borderReq;
        borderReadbackFalse_ = borderFalse;
        rateLimited_ = rateLimited;
        cursorDisabled_ = true;
        supersededTotal_ = 0;
        drainFaults_ = 0;
        consumedTotal_ = 0;
        active_ = true;
        return true;
    } catch (const winrt::hresult_error& e) {
        wchar_t buf[128]{};
        std::swprintf(buf, 128, L"WGC error 0x%08X", static_cast<unsigned>(e.code().value));
        outErr = buf;
        return false;
    } catch (...) {
        outErr = L"WGC unexpected exception";
        return false;
    }
}

bool WindowCapture::Start(ID3D11Device* device, HWND targetHwnd, uint64_t generation,
                          bool requestBorderless, std::wstring& outErr) {
    if (TryStartInternal(device, targetHwnd, generation, requestBorderless, outErr)) {
        return true;
    }
    // Retry once with default border if the optional borderless call invalidated session
    if (requestBorderless) {
        std::wstring retryErr;
        if (TryStartInternal(device, targetHwnd, generation, false, retryErr)) {
            return true;
        }
        outErr = retryErr;
    }
    return false;
}

void WindowCapture::Stop() noexcept {
    active_ = false;
    if (signals_) {
        signals_->revoked.store(true, std::memory_order_release);
    }
    try {
        if (pool_ && hasFrameToken_) {
            pool_.FrameArrived(frameToken_);
        }
    } catch (...) {}
    hasFrameToken_ = false;

    try {
        if (item_ && hasClosedToken_) {
            item_.Closed(closedToken_);
        }
    } catch (...) {}
    hasClosedToken_ = false;

    try {
        if (session_) session_.Close();
    } catch (...) {}
    try {
        if (pool_) pool_.Close();
    } catch (...) {}

    session_ = nullptr;
    pool_ = nullptr;
    item_ = nullptr;
    winrtDevice_ = nullptr;
    signals_.reset();
    poolW_ = 0;
    poolH_ = 0;
}

bool WindowCapture::RecreatePoolIfSizeChanged(uint32_t newW, uint32_t newH, std::wstring& outErr) {
    if (!active_ || !pool_ || !winrtDevice_) return false;
    if (newW == 0 || newH == 0) {
        outErr = L"Zero WGC pool size";
        return false;
    }
    if (newW == poolW_ && newH == poolH_) return true;
    try {
        winrt::Windows::Graphics::SizeInt32 sz{ static_cast<int32_t>(newW), static_cast<int32_t>(newH) };
        pool_.Recreate(winrtDevice_, dx::DirectXPixelFormat::R16G16B16A16Float, 3, sz);
        poolW_ = newW;
        poolH_ = newH;
        return true;
    } catch (const winrt::hresult_error& e) {
        wchar_t buf[96]{};
        std::swprintf(buf, 96, L"Pool Recreate failed (0x%08X)", static_cast<unsigned>(e.code().value));
        outErr = buf;
        return false;
    }
}

bool WindowCapture::DrainLatest(CapturedFrame& outFrame, std::atomic<bool>& cancelFlag, std::wstring& outErr) {
    outFrame = {};
    if (!active_ || !pool_) return false;

    try {
        wc::Direct3D11CaptureFrame best{nullptr};
        int64_t bestRel = INT64_MIN;
        uint32_t drained = 0;
        uint32_t superseded = 0;

        while (true) {
            if (cancelFlag.load(std::memory_order_acquire)) {
                if (best) best.Close();
                return false;
            }
            auto f = pool_.TryGetNextFrame();
            if (!f) break;
            ++drained;
            int64_t rel = f.SystemRelativeTime().count();
            if (!best) {
                best = std::move(f);
                bestRel = rel;
            } else if (rel >= bestRel) {
                best.Close();
                ++superseded;
                best = std::move(f);
                bestRel = rel;
            } else {
                f.Close();
                ++superseded;
            }
            if (drained >= 32u) {
                ++drainFaults_;
                if (signals_ && signals_->frameEvent) SetEvent(signals_->frameEvent);
                break;
            }
        }

        if (!best) return false;

        auto csz = best.ContentSize();
        if (csz.Width <= 0 || csz.Height <= 0) {
            best.Close();
            outErr = L"Empty frame ContentSize";
            return false;
        }

        auto access = best.Surface().try_as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        if (!access) {
            best.Close();
            outErr = L"IDirect3DDxgiInterfaceAccess unavailable";
            return false;
        }

        ComPtr<ID3D11Texture2D> tex;
        HRESULT hr = access->GetInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex.GetAddressOf()));
        if (FAILED(hr) || !tex) {
            best.Close();
            outErr = L"GetInterface ID3D11Texture2D failed";
            return false;
        }

        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        if (td.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
            best.Close();
            outErr = L"Unexpected WGC texture format";
            return false;
        }

        // [P1-1] Transfer frame ownership into move-only guard; caller closes strictly AFTER CopySubresourceRegion.
        outFrame.frame = std::move(best);
        outFrame.texture = std::move(tex);
        outFrame.contentW = static_cast<uint32_t>(csz.Width);
        outFrame.contentH = static_cast<uint32_t>(csz.Height);
        outFrame.texW = td.Width;
        outFrame.texH = td.Height;
        outFrame.format = td.Format;
        outFrame.systemRelativeTime100ns = bestRel;
        outFrame.dequeueQpcTicks = QpcNowTicks();
        outFrame.supersededInDrain = superseded;
        outFrame.valid = true;

        supersededTotal_ += superseded;
        ++consumedTotal_;
        return true;
    } catch (const winrt::hresult_error& e) {
        wchar_t buf[96]{};
        std::swprintf(buf, 96, L"DrainLatest failed (0x%08X)", static_cast<unsigned>(e.code().value));
        outErr = buf;
        return false;
    } catch (...) {
        outErr = L"DrainLatest unexpected exception";
        return false;
    }
}

} // namespace wgc_itm
