#pragma once

#include <d3d12.h>
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace rot_overlay {

struct WindowEntry {
    HWND hwnd = nullptr;
    std::wstring title;
    int width = 0;
    int height = 0;
};

// Enumerates visible top-level windows suitable for WGC capture.
std::vector<WindowEntry> listCapturableWindows();

// Zero-injection Windows.Graphics.Capture session bridging D3D11 frames into D3D12
// via a shared NT texture handle + shared GPU fence (zero CPU copy, race-free).
class WgcCapture {
public:
    WgcCapture() = default;
    ~WgcCapture();

    WgcCapture(const WgcCapture&) = delete;
    WgcCapture& operator=(const WgcCapture&) = delete;

    // Captures `targetHwnd` on the GPU matching `d3d12AdapterLuid`.
    bool start(HWND targetHwnd, ID3D12Device* d3d12Device, LUID d3d12AdapterLuid);
    void stop();

    // If a new frame arrived since last call, updates `outResource` / `outWidth` / `outHeight`
    // and returns true. Also returns the GPU fence value to Wait() on the D3D12 command queue
    // before reading `outResource`.
    bool acquireLatestFrame(ID3D12CommandQueue* d3d12Queue,
                            ID3D12Resource** outResource,
                            uint32_t* outWidth,
                            uint32_t* outHeight,
                            uint64_t* outFrameNumber);

    uint32_t width() const;
    uint32_t height() const;
    uint64_t capturedFrames() const;
    double lastFrameTimeSec() const;
    const std::string& lastError() const { return lastError_; }

private:
    struct Impl;
    Impl* impl_ = nullptr;
    std::string lastError_;
};

} // namespace rot_overlay
