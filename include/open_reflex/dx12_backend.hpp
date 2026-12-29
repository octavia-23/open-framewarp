#pragma once

#include "open_reflex/frame_warp.hpp"

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

namespace open_reflex {

enum Dx12WarpColorFlags : uint32_t {
    Dx12WarpHudlessSrgb = 1u << 0,
    Dx12WarpBackbufferSrgb = 1u << 1,
    Dx12WarpUiSrgb = 1u << 2,
    Dx12WarpOutputSrgb = 1u << 3,
};

struct Dx12WarpCreateInfo {
    ID3D12Device* device = nullptr;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    // Precompiled DXIL blobs:
    //   gatherDxil: SM 6.0+ (works everywhere).
    //   scatter64/resolve64: SM 6.6 int64 fast path (optional if 32-bit fallback supplied).
    //   scatter32Depth/scatter32Coord/resolve32: SM 6.0 universal fallback (Intel UHD, older GPUs).
    const void* gatherDxil = nullptr;
    size_t gatherDxilSize = 0;
    const void* scatterDxil = nullptr;
    size_t scatterDxilSize = 0;
    const void* resolveDxil = nullptr;
    size_t resolveDxilSize = 0;
    const void* scatter32DepthDxil = nullptr;
    size_t scatter32DepthDxilSize = 0;
    const void* scatter32CoordDxil = nullptr;
    size_t scatter32CoordDxilSize = 0;
    const void* resolve32Dxil = nullptr;
    size_t resolve32DxilSize = 0;
    bool forceScatter32 = false;
};

struct Dx12Rect {
    uint32_t x{}, y{}, width{}, height{};
};

struct Dx12WarpResources {
    // Required resources (inputs in NON_PIXEL_SHADER_RESOURCE, output in UNORDERED_ACCESS):
    ID3D12Resource* hudless = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* output = nullptr;
    // Optional resources:
    ID3D12Resource* backbuffer = nullptr;
    ID3D12Resource* ui = nullptr;
    ID3D12Resource* noWarpMask = nullptr;
    // Optional 128-byte GPU buffer holding [targetToRendered, renderedToTarget] row-major float4x4s.
    // Must be in D3D12_RESOURCE_STATE_COPY_SOURCE (or D3D12_RESOURCE_STATE_GENERIC_READ on upload heaps).
    // When non-null on warped frames, copied into the CBV on the GPU timeline at execution time (late-latch).
    // Ignored on WarpPath::Passthrough frames.
    ID3D12Resource* matrixBuffer = nullptr;
    // Typed sRGB inputs are decoded automatically. For typeless RGBA8/BGRA8 inputs,
    // set the matching flags to select sRGB SRVs. OutputSrgb encodes RGB before a
    // typed UNORM UAV store. Alpha stays linear.
    uint32_t colorFlags = 0;
    // Previous-frame HUD-less color and depth, in NON_PIXEL_SHADER_RESOURCE.
    // A missing texture disables temporal hole fill for this recording.
    ID3D12Resource* historyHudless = nullptr;
    ID3D12Resource* historyDepth = nullptr;
    // For a GPU matrix pair computed from jittered projections only. Color and
    // depth are on the stable grid. Both offsets are in signed NDC coordinates.
    ProjectionJitterNdc matrixRenderedJitter{};
    ProjectionJitterNdc matrixTargetJitter{};
    // Optional atlas regions. Plan dimensions match the active output/depth.
    Dx12Rect hudlessRect{}, depthRect{}, outputRect{}, backbufferRect{}, uiRect{}, maskRect{};
};

// Self-contained DirectX 12 compute backend for Open Reflex Frame Warp.
// Works on NVIDIA (GTX/RTX), AMD (RDNA 1-4), and Intel (Arc/Xe) with zero NVIDIA DLLs.
// Note: like nvngx_latewarp.dll, record() binds a private shader-visible descriptor heap;
// callers should re-bind their own heaps and pipeline state after record().
struct Dx12WarpQueryInfo {
    ID3D12QueryHeap* heap = nullptr;
    uint32_t baseIndex = 0; // Needs 5 timestamp slots: [start, afterClear, afterScatter/Depth, afterCoord, end]
};

class Dx12FrameWarp {
public:
    Dx12FrameWarp() = default;
    ~Dx12FrameWarp();

    Dx12FrameWarp(const Dx12FrameWarp&) = delete;
    Dx12FrameWarp& operator=(const Dx12FrameWarp&) = delete;

    bool init(const Dx12WarpCreateInfo& info);
    void shutdown();

    // Records one warp evaluation into `cmd` using a free slot in the frame ring.
    // Returns false (never overwriting live GPU state) if all kFrameRingSize slots are still in use.
    // When recording succeeds, `outToken` receives the required ownership token for late-latching,
    // discardFrame() (if never submitted), or retireFrame() (once the GPU has completed `cmd`).
    // Returns false (without consuming a slot) if `outToken` is null or all slots are in use.
    bool record(ID3D12GraphicsCommandList* cmd, const WarpPlan& plan, const Dx12WarpResources& res,
                const Dx12WarpQueryInfo* profile, WarpFrameToken* outToken);

    // CPU-side late-latch: overwrites the first 128 bytes of the specific slot referenced by `token`.
    // Rejects invalid or already-retired tokens.
    bool updateLateLatchMatrices(const WarpFrameToken& token, const WarpMatrixBuffer& matrices);

    // Marks `token`'s slot as free once the GPU has finished executing its command list.
    void retireFrame(const WarpFrameToken& token);

    // Releases an UNSUBMITTED recording. If that recording carried a scatter buffer clear,
    // forces the next ScatterResolve to re-clear so stale data can never leak into later frames.
    // Callers that discard a clear must also discard or re-record any later unsubmitted scatter frames.
    void discardFrame(const WarpFrameToken& token);

    uint32_t inFlightCount() const;
    static constexpr uint32_t ringSize() { return kFrameRingSize; }

    // Maps typeless/depth/sRGB DXGI formats to shader-readable typed SRV formats.
    static DXGI_FORMAT resolveSrvFormat(DXGI_FORMAT fmt);
    // Maps typeless/sRGB DXGI formats to typed UAV formats.
    static DXGI_FORMAT resolveUavFormat(DXGI_FORMAT fmt);

    bool ready() const { return ready_; }
    bool usingScatter32() const { return useScatter32_; }
    const std::string& lastError() const { return lastError_; }

private:
    bool createRootSignature();
    bool createPipelines(const Dx12WarpCreateInfo& info);
    bool createResources();
    void updateDescriptors(uint32_t slot, const Dx12WarpResources& res, uint32_t outW, uint32_t outH);

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> gatherPso_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> scatterPso_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> resolvePso_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> scatter32DepthPso_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> scatter32CoordPso_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> resolve32Pso_;
    bool useScatter32_ = false;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> gpuHeap_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> cpuClearHeap_;
    uint32_t descStride_ = 0;

    static constexpr uint32_t kFrameRingSize = 8;

    // 256-byte aligned CBV upload ring holding WarpConstants.
    Microsoft::WRL::ComPtr<ID3D12Resource> cbUpload_;
    uint8_t* cbMapped_ = nullptr;
    // Default-heap CBV ring used when caller supplies an external GPU matrixBuffer (late-latch).
    Microsoft::WRL::ComPtr<ID3D12Resource> cbGpu_;
    uint32_t ringSlot_ = 0;
    bool slotInUse_[kFrameRingSize] = {};
    uint64_t slotTokenId_[kFrameRingSize] = {};
    bool slotUsesExtMatrix_[kFrameRingSize] = {};
    bool slotIsPassthrough_[kFrameRingSize] = {};
    uint64_t nextTokenId_ = 1;
    bool scatterDirty_ = true;

    // Device-local 64-bit scatter buffer (maxWidth * maxHeight * 8 bytes).
    Microsoft::WRL::ComPtr<ID3D12Resource> scatterBuf_;
    uint64_t scatterElements_ = 0;
    uint32_t scatterGen_ = 0; // 0 = force clear on next ScatterResolve; 1..63 = active stamp
    uint32_t lastOutW_ = 0;
    uint32_t lastOutH_ = 0;

    uint32_t maxWidth_ = 0;
    uint32_t maxHeight_ = 0;
    bool ready_ = false;
    std::string lastError_;
};

} // namespace open_reflex
