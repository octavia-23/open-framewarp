#pragma once

#include "mouse_input.hpp"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

namespace rot_overlay {

enum class OverlayPreset { Performance, Balanced, Quality };
enum class DebugView { Normal, Split, Hud, Edges, Fill };

struct OverlaySettings {
    OverlayPreset preset = OverlayPreset::Performance;
    DebugView view = DebugView::Normal;
    bool cubic = false;
    bool profileGpu = false;
    double edgeBudget = 0;
    AngleDelta frameMotion{};
    bool temporal() const {
        return preset != OverlayPreset::Performance || view == DebugView::Hud || fill();
    }
    bool fill() const { return preset == OverlayPreset::Quality || view == DebugView::Fill; }
    double fovYDeg = 70.0;
    double overscan = 1.02;         // 1.00 = off, 1.02 = 2% zoom overscan to hide border strips
    double crosshairRadiusPx = 12.0;// 0 = off; keeps center crosshair locked during fast flicks
    uint32_t hudBottomPx = 0;       // optional bottom HUD lock strip in pixels
    bool clampBorder = true;        // true = edge clamp, false = black out-of-bounds
    bool enabled = true;
    bool staticHud = false;
};

struct RotWarpConstants {
    float rotRow0[4];
    float rotRow1[4];
    float rotRow2[4];
    uint32_t size[2];
    float invSize[2];
    float tanHalfFov[2];
    float overscan;
    float crosshairRadius;
    uint32_t flags;
    uint32_t hudBottomPx;
    float pad[2];
    float previous[3][4];

};

// Lightweight DirectX 12 pure-rotation compute pipeline + optional borderless topmost overlay.
class RotOverlayDx12 {
public:
    RotOverlayDx12() = default;
    ~RotOverlayDx12();

    RotOverlayDx12(const RotOverlayDx12&) = delete;
    RotOverlayDx12& operator=(const RotOverlayDx12&) = delete;

    // Initializes D3D12 device, compute pipeline, and (if hwnd != nullptr) flip-model swapchain.
    bool init(HWND hwnd, uint32_t width, uint32_t height, bool preferLowPower = false,
              bool preferDirectRtv = true, bool scRgb = false);
    void shutdown();

    bool resizeSwapchain(uint32_t width, uint32_t height);
    bool waitGpu(DWORD timeoutMs = INFINITE);
    bool waitForFrame();
    // Pre-warms PSOs, descriptors, work/history resources, and luma probe before paced live loop.
    bool warmup(bool staticHud, uint32_t width, uint32_t height);
    // Marks any in-flight async luma probes as stale so pause/menu/resize frames cannot poison DelayEstimator.
    void discardPendingProbes();

    // Renders one pure-rotation warp pass from `src` (in `srcState`) into the swapchain backbuffer
    // and presents immediately (tearing-allowed when supported). Call waitForFrame first.
    // Returns true once commands have been submitted and source retirement is required.
    // When `runLumaProbe` is true, also dispatches the 64x36 box-averaged luma probe into a readback
    // buffer; callers can poll `pollLumaProbe()` asynchronously without stalling.
    bool renderAndPresent(ID3D12Resource* src,
                          D3D12_RESOURCE_STATES srcState,
                          uint32_t srcW,
                          uint32_t srcH,
                          const AngleDelta& delta,
                          const OverlaySettings& cfg,
                          bool passthrough,
                          bool runLumaProbe = false,
                          double captureTimeSec = 0.0);

    // Non-blocking poll for a completed 64x36 luma probe buffer (2,304 floats).
    bool pollLumaProbe(float outLuma[64 * 36], double& outCaptureTimeSec);
    uint64_t droppedProbes() const { return droppedProbes_; }
    static unsigned oldestProbe(const uint64_t* fences, const bool* pending) {
        return pending[1] && (!pending[0] || fences[1] < fences[0]) ? 1u : 0u;
    }
    bool latestPresentId(uint32_t& id) const;
    bool readDisplayTiming(uint32_t& id, double& timeSec) const;

    // Offscreen GPU test entrypoint used by --selftest.
    bool runOffscreenTest(uint32_t width, uint32_t height,
                          const uint8_t* srcBgra,
                          const AngleDelta& delta,
                          const OverlaySettings& cfg,
                          bool passthrough,
                          uint8_t* outBgra,
                          double* outGpuMs = nullptr,
                          bool useGraphics = false, double captureTimeSec = 0);

    ID3D12Device* device() const { return device_.Get(); }
    ID3D12CommandQueue* queue() const { return queue_.Get(); }
    LUID adapterLuid() const { return adapterLuid_; }
    const std::wstring& adapterName() const { return adapterName_; }
    double historyTime() const { return historyCount_ ? historyTime_ : 0; }
    void invalidateHistory() { historyCount_ = 0; auxValid_ = false; }
    struct GpuTimes { double mask, fill, warp, probe; };
    bool pollGpuTimes(GpuTimes& times);
    bool directRtv() const { return directRtv_; }
    bool submissionFailed() const { return submissionFailed_; }
    const std::string& lastError() const { return lastError_; }

private:
    bool createPipeline();
    bool ensureWorkTexture(uint32_t w, uint32_t h);
    bool prepareHistory(ID3D12Resource* source, D3D12_CPU_DESCRIPTOR_HANDLE srv,
                        const D3D12_SHADER_RESOURCE_VIEW_DESC& view, RotWarpConstants& constants,
                        bool enabled, double timestamp);
    void copyHistory(ID3D12Resource* source, D3D12_RESOURCE_STATES state);
    Microsoft::WRL::ComPtr<ID3D12Resource> history_[3];
    unsigned historyCount_ = 0, historySlot_ = 0;
    double historyTime_ = 0;
    RotWarpConstants buildConstants(uint32_t w, uint32_t h, const AngleDelta& delta,
                                    const OverlaySettings& cfg, bool passthrough) const;

    static constexpr uint32_t kFrames = 2;
    static constexpr unsigned levels = 13;
    // Per swapchain slot: five SRVs + warp/probe UAVs, then six descriptors per dispatch.
    static constexpr unsigned page = 7 + 6 * (2 + levels * 2);
    using Texture = Microsoft::WRL::ComPtr<ID3D12Resource>;
    Texture masks_[2], continuity_, pull_[levels], push_[levels];
    Microsoft::WRL::ComPtr<ID3D12PipelineState> auxPso_[5];
    unsigned depth_ = 0, maskIndex_ = 0;
    bool auxValid_ = false;
    bool prepareAux(const OverlaySettings&, RotWarpConstants&, bool update);
    void recordAux(unsigned frame, ID3D12Resource* src, const RotWarpConstants&, bool update,
                   ID3D12PipelineState* restore, bool profile);
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queries_;
    Texture timestamps_;
    uint64_t timerFence_[kFrames]{}, frequency_ = 0;
    void stamp(unsigned frame, unsigned index);


    Microsoft::WRL::ComPtr<IDXGIFactory6> factory_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<IDXGISwapChain4> swapchain_;
    HANDLE waitable_ = nullptr;
    bool hasPresentCredit_ = false;
    bool submissionFailed_ = false;
    bool allowTearing_ = false;
    bool directRtv_ = false;
    DXGI_FORMAT outputFormat_ = DXGI_FORMAT_B8G8R8A8_UNORM;
    LUID adapterLuid_{};
    std::wstring adapterName_;

    Microsoft::WRL::ComPtr<ID3D12Resource> backbuffers_[kFrames];
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocs_[kFrames];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmd_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    HANDLE fenceEvent_ = nullptr;
    uint64_t fenceValue_ = 0;
    uint64_t frameFence_[kFrames] = {};

    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSig_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> gfxRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> gfxPso_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> probePso_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap_;
    uint32_t descStride_ = 0;
    uint32_t rtvStride_ = 0;

    Microsoft::WRL::ComPtr<ID3D12Resource> cb_;
    uint8_t* cbMapped_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> probeCb_;
    uint8_t* probeCbMapped_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> probeBuf_;
    Microsoft::WRL::ComPtr<ID3D12Resource> probeReadback_[kFrames];
    uint64_t probeFence_[kFrames] = {};
    double probeTime_[kFrames] = {};
    bool probePending_[kFrames] = {};
    bool probeDiscarded_[kFrames] = {};
    uint64_t droppedProbes_ = 0;
    uint32_t probeSlot_ = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> workOut_;
    uint32_t workW_ = 0;
    uint32_t workH_ = 0;

    // Cached per-slot descriptor keys to avoid CreateSRV/CreateUAV every frame.
    Microsoft::WRL::ComPtr<ID3D12Resource> cachedSrc_[kFrames];
    DXGI_FORMAT cachedSrcFmt_[kFrames] = {};
    const ID3D12Resource* cachedOut_[kFrames] = {};
    bool cachedProbeUav_[kFrames] = {};

    uint32_t scW_ = 0;
    uint32_t scH_ = 0;
    std::string lastError_;
};

} // namespace rot_overlay
