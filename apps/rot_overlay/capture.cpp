#include "capture.hpp"

#include "mouse_input.hpp"

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <wrl/client.h>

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

    // Shared GPU texture + fence (D3D11 producer -> D3D12 consumer, zero CPU copy).
    std::mutex mu;
    ComPtr<ID3D11Texture2D> sharedTex11;
    ComPtr<ID3D12Resource> sharedTex12;
    HANDLE sharedTexHandle = nullptr;
    ComPtr<ID3D11Fence> sharedFence11;
    ComPtr<ID3D12Fence> sharedFence12;
    HANDLE sharedFenceHandle = nullptr;
    uint64_t fenceValue = 0;

    uint32_t texW = 0;
    uint32_t texH = 0;
    std::atomic<uint64_t> capturedFrames{0};
    uint64_t lastConsumedFrame = 0;
    uint64_t lastWaitedFence = 0;
    std::atomic<double> lastFrameTimeSec{0.0};

    void releaseShared()
    {
        sharedTex12.Reset();
        sharedTex11.Reset();
        if (sharedTexHandle) {
            CloseHandle(sharedTexHandle);
            sharedTexHandle = nullptr;
        }
        texW = texH = 0;
    }

    bool ensureSharedTexture(uint32_t w, uint32_t h)
    {
        if (sharedTex11 && sharedTex12 && texW == w && texH == h) {
            return true;
        }
        releaseShared();

        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc = {1, 0};
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        if (FAILED(d3d11Device->CreateTexture2D(&td, nullptr, &sharedTex11))) {
            return false;
        }
        ComPtr<IDXGIResource1> res1;
        if (FAILED(sharedTex11.As(&res1))) {
            releaseShared();
            return false;
        }
        if (FAILED(res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &sharedTexHandle))) {
            releaseShared();
            return false;
        }
        if (FAILED(d3d12Device->OpenSharedHandle(sharedTexHandle, IID_PPV_ARGS(&sharedTex12)))) {
            releaseShared();
            return false;
        }
        texW = w;
        texH = h;
        return true;
    }

    void onFrameArrived(winrt_wgc::Direct3D11CaptureFramePool const& sender,
                        winrt::Windows::Foundation::IInspectable const&)
    {
        winrt_wgc::Direct3D11CaptureFrame frame{nullptr};
        try {
            frame = sender.TryGetNextFrame();
        } catch (...) {
            return;
        }
        if (!frame) {
            return;
        }
        const auto sz = frame.ContentSize();
        if (sz.Width <= 0 || sz.Height <= 0) {
            return;
        }
        ComPtr<ID3D11Texture2D> srcTex;
        try {
            auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            if (FAILED(access->GetInterface(IID_PPV_ARGS(&srcTex))) || !srcTex) {
                return;
            }
        } catch (...) {
            return;
        }

        std::lock_guard<std::mutex> lock(mu);
        if (!ensureSharedTexture(static_cast<uint32_t>(sz.Width), static_cast<uint32_t>(sz.Height))) {
            return;
        }
        D3D11_BOX box{0, 0, 0, static_cast<UINT>(sz.Width), static_cast<UINT>(sz.Height), 1};
        d3d11Context->CopySubresourceRegion(sharedTex11.Get(), 0, 0, 0, 0, srcTex.Get(), 0, &box);
        const uint64_t nextFence = ++fenceValue;
        d3d11Context4->Signal(sharedFence11.Get(), nextFence);
        d3d11Context->Flush();
        lastFrameTimeSec.store(MouseTracker::nowSeconds(), std::memory_order_relaxed);
        capturedFrames.fetch_add(1, std::memory_order_release);
    }
};

WgcCapture::~WgcCapture()
{
    stop();
}

bool WgcCapture::start(HWND targetHwnd, ID3D12Device* d3d12Device, LUID d3d12AdapterLuid)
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

    auto impl = std::make_unique<Impl>();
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

    if (FAILED(impl->d3d11Device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&impl->sharedFence11))) ||
        FAILED(impl->sharedFence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &impl->sharedFenceHandle)) ||
        FAILED(impl->d3d12Device->OpenSharedHandle(impl->sharedFenceHandle, IID_PPV_ARGS(&impl->sharedFence12)))) {
        lastError_ = "Failed to create shared D3D11/D3D12 GPU fence";
        if (impl->sharedFenceHandle) CloseHandle(impl->sharedFenceHandle);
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
            winrt_dx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            2,
            sz);
        impl->frameArrivedToken = impl->framePool.FrameArrived({impl.get(), &Impl::onFrameArrived});
        impl->session = impl->framePool.CreateCaptureSession(impl->item);
        // Best-effort borderless/cursor suppression on Windows 11+.
        try { impl->session.IsBorderRequired(false); } catch (...) {}
        try { impl->session.IsCursorCaptureEnabled(false); } catch (...) {}
        impl->session.StartCapture();
    } catch (const winrt::hresult_error& e) {
        lastError_ = winrt::to_string(e.message());
        if (impl->sharedFenceHandle) CloseHandle(impl->sharedFenceHandle);
        return false;
    }

    impl_ = impl.release();
    lastError_.clear();
    return true;
}

void WgcCapture::stop()
{
    if (!impl_) {
        return;
    }
    if (impl_->framePool) {
        try { impl_->framePool.FrameArrived(impl_->frameArrivedToken); } catch (...) {}
    }
    if (impl_->session) {
        try { impl_->session.Close(); } catch (...) {}
        impl_->session = nullptr;
    }
    if (impl_->framePool) {
        try { impl_->framePool.Close(); } catch (...) {}
        impl_->framePool = nullptr;
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->releaseShared();
    impl_->sharedFence12.Reset();
    impl_->sharedFence11.Reset();
    if (impl_->sharedFenceHandle) {
        CloseHandle(impl_->sharedFenceHandle);
        impl_->sharedFenceHandle = nullptr;
    }
    delete impl_;
    impl_ = nullptr;
}

bool WgcCapture::acquireLatestFrame(ID3D12CommandQueue* d3d12Queue,
                                    ID3D12Resource** outResource,
                                    uint32_t* outWidth,
                                    uint32_t* outHeight,
                                    uint64_t* outFrameNumber)
{
    if (!impl_ || !d3d12Queue || !outResource || !outWidth || !outHeight) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->sharedTex12 || impl_->fenceValue == 0) {
        return false;
    }
    if (impl_->fenceValue != impl_->lastWaitedFence) {
        d3d12Queue->Wait(impl_->sharedFence12.Get(), impl_->fenceValue);
        impl_->lastWaitedFence = impl_->fenceValue;
    }
    *outResource = impl_->sharedTex12.Get();
    *outWidth = impl_->texW;
    *outHeight = impl_->texH;
    if (outFrameNumber) {
        *outFrameNumber = impl_->capturedFrames.load(std::memory_order_acquire);
    }
    impl_->lastConsumedFrame = *outFrameNumber;
    return true;
}

uint32_t WgcCapture::width() const { return impl_ ? impl_->texW : 0u; }
uint32_t WgcCapture::height() const { return impl_ ? impl_->texH : 0u; }
uint64_t WgcCapture::capturedFrames() const { return impl_ ? impl_->capturedFrames.load(std::memory_order_relaxed) : 0ull; }
double WgcCapture::lastFrameTimeSec() const { return impl_ ? impl_->lastFrameTimeSec.load(std::memory_order_relaxed) : 0.0; }

} // namespace rot_overlay
