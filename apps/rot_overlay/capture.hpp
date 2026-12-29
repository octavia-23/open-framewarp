#pragma once

#include <d3d12.h>
#include <windows.h>

#include <cstdint>
#include <memory>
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
    bool start(HWND targetHwnd, ID3D12Device* d3d12Device, LUID d3d12AdapterLuid, bool scRgb = false);
    void stop();

    // Pins the latest texture until releaseFrame. Use the same queue for acquire,
    // rendering, and release. The capture timestamp belongs to the pinned frame.
    bool acquireLatestFrame(ID3D12CommandQueue* queue, ID3D12Resource** resource,
                            uint32_t* width, uint32_t* height, uint64_t* frameNumber,
                            double* captureTimeSec);
    bool releaseFrame(ID3D12CommandQueue* queue, bool submitted);

    uint32_t width() const;
    uint32_t height() const;
    uint64_t capturedFrames() const;
    uint64_t supersededFrames() const;
    uint64_t staticFrames() const;
    bool zeroInterval() const;
    double lastFrameTimeSec() const;
    const std::string& lastError() const { return lastError_; }

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
    std::string lastError_;
};

} // namespace rot_overlay
