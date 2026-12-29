#include "capture.hpp"

#include "mouse_input.hpp"

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>

namespace rot_overlay {

using Microsoft::WRL::ComPtr;
namespace winrt_wgc = winrt::Windows::Graphics::Capture;
namespace winrt_dx = winrt::Windows::Graphics::DirectX;
namespace winrt_d3d = winrt::Windows::Graphics::DirectX::Direct3D11;

namespace {

BOOL CALLBACK enumWindowsProc(HWND hwnd, LPARAM lParam)
{
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE;
    }
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) {
        return TRUE;
    }
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w < 64 || h < 64) {
        return TRUE;
    }
    const int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) {
        return TRUE;
    }
    std::wstring title(static_cast<size_t>(len), L'\0');
    GetWindowTextW(hwnd, title.data(), len + 1);
    auto* list = reinterpret_cast<std::vector<WindowEntry>*>(lParam);
    list->push_back(WindowEntry{hwnd, std::move(title), w, h});
    return TRUE;
}

} // namespace

std::vector<WindowEntry> listCapturableWindows()
{
    std::vector<WindowEntry> out;
    EnumWindows(enumWindowsProc, reinterpret_cast<LPARAM>(&out));
    return out;
}

struct WgcCapture::Impl {
    ComPtr<ID3D12Device> d3d12Device;
    ComPtr<ID3D11Device> d3d11Device;
    ComPtr<ID3D11Device5> d3d11Device5;
    ComPtr<ID3D11DeviceContext> d3d11Context;
    ComPtr<ID3D11DeviceContext4> d3d11Context4;

    winrt_d3d::IDirect3DDevice winrtDevice{nullptr};
    winrt_wgc::GraphicsCaptureItem item{nullptr};
    winrt_wgc::Direct3D11CaptureFramePool framePool{nullptr};
    winrt_wgc::GraphicsCaptureSession session{nullptr};
    winrt::event_token frameArrivedToken{};

    struct Slot {
        ComPtr<ID3D11Texture2D> texture11;
        ComPtr<ID3D12Resource> texture12;
        uint32_t width = 0;
        uint32_t height = 0;
        uint64_t produced = 0;
        uint64_t consumed = 0;
        uint64_t number = 0;
        double timestamp = 0.0;
    };

    std::mutex mu;
    std::array<Slot, 3> slots;
    Slot* latest = nullptr;
    Slot* acquired = nullptr;
    ComPtr<ID3D11Fence> sharedFence11;
    ComPtr<ID3D12Fence> sharedFence12;
    ComPtr<ID3D12Fence> consumerFence;
    uint64_t producerValue = 0;
    uint64_t consumerValue = 0;
    uint64_t waitedProducerValue = 0;
    bool failed = false;
    bool stopping = false;
    bool dirtyReports = false;
    bool previousPublished = false;
    bool zeroInterval = false;
    winrt_dx::DirectXPixelFormat pixelFormat = winrt_dx::DirectXPixelFormat::B8G8R8A8UIntNormalized;
    std::atomic<uint64_t> supersededFrames{0};
    std::atomic<uint64_t> staticFrames{0};
    winrt::Windows::Graphics::SizeInt32 poolSize{};
    std::atomic<uint64_t> capturedFrames{0};
    std::atomic<double> lastFrameTimeSec{0.0};

    bool ensureSharedTexture(Slot& slot, uint32_t w, uint32_t h)
    {
        if (slot.texture12 && slot.width == w && slot.height == h) {
            return true;
        }

        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = static_cast<DXGI_FORMAT>(pixelFormat);
        td.SampleDesc = {1, 0};
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        Slot replacement;
        ComPtr<IDXGIResource1> resource;
        HANDLE handle = nullptr;
        if (FAILED(d3d11Device->CreateTexture2D(&td, nullptr, &replacement.texture11)) ||
            FAILED(replacement.texture11.As(&resource)) ||
            FAILED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &handle))) {
            return false;
        }
        const HRESULT opened = d3d12Device->OpenSharedHandle(handle, IID_PPV_ARGS(&replacement.texture12));
        CloseHandle(handle);
        if (FAILED(opened)) {
            return false;
        }
        replacement.width = w;
        replacement.height = h;
        slot = std::move(replacement);
        return true;
    }

    void onFrameArrived(winrt_wgc::Direct3D11CaptureFramePool const& sender,
                        winrt::Windows::Foundation::IInspectable const&)
    {
        std::lock_guard lock(mu);
        if (failed || stopping) {
            return;
        }
        winrt_wgc::Direct3D11CaptureFrame frame{nullptr};
        try {
            frame = sender.TryGetNextFrame();
            // Two slots. Drain at most one more while retaining the first so a
            // busy producer cannot starve rendering. Dirty regions on the
            // newer frame are relative to the dropped frame, not our copy.
            if (frame) {
                if (auto newer = sender.TryGetNextFrame()) {
                    previousPublished = false;
                    frame.Close();
                    frame = std::move(newer);
                    ++supersededFrames;
                }
            }
        } catch (...) {
            return;
        }
        if (!frame) {
            return;
        }
        const bool canReuse = previousPublished;
        previousPublished = false;
        const auto sz = frame.ContentSize();
        if (sz.Width <= 0 || sz.Height <= 0) {
            return;
        }
        if (sz.Width != poolSize.Width || sz.Height != poolSize.Height) {
            try {
                frame.Close();
                sender.Recreate(winrtDevice, pixelFormat, 2, sz);
                poolSize = sz;
            } catch (...) {}
            return;
        }
#ifdef NTDDI_WIN11_GE
        // ReportOnly still provides a complete image. After resize or a
        // dropped copy, refresh the baseline even for an empty region list.
        if (dirtyReports && canReuse) {
            try {
                auto details = frame.try_as<winrt_wgc::IDirect3D11CaptureFrame2>();
                if (details && details.DirtyRegionMode() == winrt_wgc::GraphicsCaptureDirtyRegionMode::ReportOnly) {
                    auto regions = details.DirtyRegions();
                    if (regions && regions.Size() == 0) {
                        previousPublished = true;
                        ++staticFrames;
                        return;
                    }
                }
            } catch (const winrt::hresult_error&) { dirtyReports = false; }
        }
#else
        (void)canReuse;
#endif
        ComPtr<ID3D11Texture2D> srcTex;
        try {
            auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            if (FAILED(access->GetInterface(IID_PPV_ARGS(&srcTex))) || !srcTex) {
                return;
            }
        } catch (...) {
            return;
        }

        const uint64_t produced = sharedFence11->GetCompletedValue();
        const uint64_t consumed = consumerFence->GetCompletedValue();
        if (produced == UINT64_MAX || consumed == UINT64_MAX) {
            failed = true;
            return;
        }
        Slot* writable = nullptr;
        for (auto& slot : slots) {
            if (&slot != latest && &slot != acquired && slot.produced <= produced && slot.consumed <= consumed) {
                writable = &slot;
                break;
            }
        }
        if (!writable || !ensureSharedTexture(*writable, static_cast<uint32_t>(sz.Width),
                                              static_cast<uint32_t>(sz.Height))) {
            return;
        }

        const auto captureTime = frame.SystemRelativeTime();
        const double timestamp = static_cast<double>(captureTime.count()) * 1e-7;
        D3D11_BOX box{0, 0, 0, static_cast<UINT>(sz.Width), static_cast<UINT>(sz.Height), 1};
        d3d11Context->CopySubresourceRegion(writable->texture11.Get(), 0, 0, 0, 0, srcTex.Get(), 0, &box);
        if (FAILED(d3d11Context4->Signal(sharedFence11.Get(), ++producerValue))) {
            failed = true;
            return;
        }
        d3d11Context->Flush();
        writable->produced = producerValue;
        writable->timestamp = timestamp;
        writable->number = capturedFrames.fetch_add(1, std::memory_order_relaxed) + 1;
        lastFrameTimeSec.store(timestamp, std::memory_order_relaxed);
        latest = writable;
        previousPublished = true;
    }
};

WgcCapture::~WgcCapture()
{
    stop();
}

bool WgcCapture::start(HWND targetHwnd, ID3D12Device* d3d12Device, LUID d3d12AdapterLuid, bool scRgb)
{
    stop();
    if (!targetHwnd || !d3d12Device) {
        lastError_ = "Invalid capture window or D3D12 device";
        return false;
    }
    if (!winrt_wgc::GraphicsCaptureSession::IsSupported()) {
        lastError_ = "Windows.Graphics.Capture is not supported on this OS";
        return false;
    }

    auto impl = std::make_shared<Impl>();
    if (scRgb) impl->pixelFormat = winrt_dx::DirectXPixelFormat::R16G16B16A16Float;
    impl->d3d12Device = d3d12Device;

    // Pick the exact DXGI adapter matching our D3D12 device LUID (critical on dual-GPU laptops).
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        lastError_ = "CreateDXGIFactory1 failed";
        return false;
    }
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.AdapterLuid.LowPart == d3d12AdapterLuid.LowPart &&
            desc.AdapterLuid.HighPart == d3d12AdapterLuid.HighPart) {
            break;
        }
        adapter.Reset();
    }
    if (!adapter) {
        lastError_ = "Failed to match DXGI adapter for D3D11/D3D12 sharing";
        return false;
    }

    D3D_FEATURE_LEVEL flOut{};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                                 nullptr, 0, D3D11_SDK_VERSION,
                                 &impl->d3d11Device, &flOut, &impl->d3d11Context))) {
        lastError_ = "D3D11CreateDevice failed";
        return false;
    }
    if (FAILED(impl->d3d11Device.As(&impl->d3d11Device5)) ||
        FAILED(impl->d3d11Context.As(&impl->d3d11Context4))) {
        lastError_ = "D3D11.4 fence interfaces unavailable";
        return false;
    }

    HANDLE fenceHandle = nullptr;
    if (FAILED(impl->d3d11Device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&impl->sharedFence11))) ||
        FAILED(impl->sharedFence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceHandle))) {
        lastError_ = "Failed to create shared D3D11 GPU fence";
        return false;
    }
    const HRESULT opened = d3d12Device->OpenSharedHandle(fenceHandle, IID_PPV_ARGS(&impl->sharedFence12));
    CloseHandle(fenceHandle);
    if (FAILED(opened) ||
        FAILED(d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&impl->consumerFence)))) {
        lastError_ = "Failed to create D3D12 capture fences";
        return false;
    }

    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(impl->d3d11Device.As(&dxgiDev))) {
        lastError_ = "Failed to query IDXGIDevice";
        return false;
    }
    try {
        winrt::com_ptr<IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.Get(), inspectable.put()));
        impl->winrtDevice = inspectable.as<winrt_d3d::IDirect3DDevice>();

        auto interop = winrt::get_activation_factory<winrt_wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(interop->CreateForWindow(
            targetHwnd,
            winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
            winrt::put_abi(impl->item)));

        const auto sz = impl->item.Size();
        if (sz.Width <= 0 || sz.Height <= 0) {
            lastError_ = "Captured window has zero size";
            return false;
        }
        impl->framePool = winrt_wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            impl->winrtDevice,
            impl->pixelFormat,
            2,
            sz);
        impl->poolSize = sz;
        impl->frameArrivedToken = impl->framePool.FrameArrived(
            [weak = std::weak_ptr<Impl>(impl)](const auto& sender, const auto& args) {
                if (auto state = weak.lock()) {
                    state->onFrameArrived(sender, args);
                }
            });
        impl->session = impl->framePool.CreateCaptureSession(impl->item);
        // Best-effort borderless/cursor suppression on Windows 11+.
        try { impl->session.IsBorderRequired(false); } catch (...) {}
        try { impl->session.IsCursorCaptureEnabled(false); } catch (...) {}
#ifdef NTDDI_WIN11_GE
        try {
            if (auto fast = impl->session.try_as<winrt_wgc::IGraphicsCaptureSession5>()) {
                fast.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{0});
                impl->zeroInterval = fast.MinUpdateInterval().count() == 0;
            }
        } catch (const winrt::hresult_error&) {}
        try {
            if (auto dirty = impl->session.try_as<winrt_wgc::IGraphicsCaptureSession4>()) {
                dirty.DirtyRegionMode(winrt_wgc::GraphicsCaptureDirtyRegionMode::ReportOnly);
                impl->dirtyReports = true;
            }
        } catch (const winrt::hresult_error&) {}
#endif
        impl->session.StartCapture();
    } catch (const winrt::hresult_error& e) {
        lastError_ = winrt::to_string(e.message());
        return false;
    }

    impl_ = std::move(impl);
    lastError_.clear();
    return true;
}

void WgcCapture::stop()
{
    auto impl = std::move(impl_);
    if (!impl) {
        return;
    }
    {
        std::lock_guard lock(impl->mu);
        impl->stopping = true;
    }
    if (impl->framePool) {
        try { impl->framePool.FrameArrived(impl->frameArrivedToken); } catch (...) {}
    }
    if (impl->session) {
        try { impl->session.Close(); } catch (...) {}
    }
    if (impl->framePool) {
        try { impl->framePool.Close(); } catch (...) {}
    }
    if (impl->consumerFence->GetCompletedValue() < impl->consumerValue) {
        impl->consumerFence->SetEventOnCompletion(impl->consumerValue, nullptr);
    }
}

bool WgcCapture::acquireLatestFrame(ID3D12CommandQueue* queue, ID3D12Resource** resource,
                                    uint32_t* width, uint32_t* height, uint64_t* frameNumber,
                                    double* captureTimeSec)
{
    if (!impl_ || !queue || !resource || !width || !height) {
        return false;
    }
    std::lock_guard lock(impl_->mu);
    auto* slot = impl_->latest;
    if (!slot || impl_->acquired || impl_->failed) {
        return false;
    }
    if (slot->produced != impl_->waitedProducerValue) {
        if (FAILED(queue->Wait(impl_->sharedFence12.Get(), slot->produced))) {
            impl_->failed = true;
            return false;
        }
        impl_->waitedProducerValue = slot->produced;
    }
    impl_->acquired = slot;
    *resource = slot->texture12.Get();
    *width = slot->width;
    *height = slot->height;
    if (frameNumber) {
        *frameNumber = slot->number;
    }
    if (captureTimeSec) {
        *captureTimeSec = slot->timestamp;
    }
    return true;
}

bool WgcCapture::releaseFrame(ID3D12CommandQueue* queue, bool submitted)
{
    if (!impl_) return false;
    std::lock_guard lock(impl_->mu);
    auto* slot = impl_->acquired;
    if (!slot) return false;
    if (submitted) {
        if (!queue) return false;
        const uint64_t value = impl_->consumerValue + 1;
        if (FAILED(queue->Signal(impl_->consumerFence.Get(), value))) {
            impl_->failed = true;
            return false;
        }
        impl_->consumerValue = slot->consumed = value;
    }
    impl_->acquired = nullptr;
    return true;
}

uint32_t WgcCapture::width() const
{
    if (!impl_) return 0;
    std::lock_guard lock(impl_->mu);
    return impl_->latest ? impl_->latest->width : 0;
}

uint32_t WgcCapture::height() const
{
    if (!impl_) return 0;
    std::lock_guard lock(impl_->mu);
    return impl_->latest ? impl_->latest->height : 0;
}

uint64_t WgcCapture::capturedFrames() const { return impl_ ? impl_->capturedFrames.load(std::memory_order_relaxed) : 0ull; }
double WgcCapture::lastFrameTimeSec() const { return impl_ ? impl_->lastFrameTimeSec.load(std::memory_order_relaxed) : 0.0; }

bool WgcCapture::zeroInterval() const { return impl_ && impl_->zeroInterval; }
uint64_t WgcCapture::supersededFrames() const { return impl_ ? impl_->supersededFrames.load() : 0; }
uint64_t WgcCapture::staticFrames() const { return impl_ ? impl_->staticFrames.load() : 0; }

} // namespace rot_overlay
