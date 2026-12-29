#include "open_reflex/dx12_backend.hpp"

#include <cstdio>
#include <cstring>

namespace open_reflex {

namespace {

// Layout of shader-visible descriptor heap (9 descriptors total):
//   0..4: t0..t4 (Hudless, Depth, Backbuffer, UI, NoWarpMask)
//   5:    t5     (ScatterBuffer SRV)
//   6:    u0     (Output UAV)
//   7:    u1     (ScatterBuffer structured uint64 UAV)
//   8:    clear  (ScatterBuffer raw R32_TYPELESS UAV — permanent, never overwritten mid-list)
constexpr uint32_t kSlotHudless      = 0;
constexpr uint32_t kSlotDepth        = 1;
constexpr uint32_t kSlotBackbuffer   = 2;
constexpr uint32_t kSlotUi           = 3;
constexpr uint32_t kSlotMask         = 4;
constexpr uint32_t kSlotScatterSrv   = 5;
constexpr uint32_t kSlotHistoryColor = 6;
constexpr uint32_t kSlotHistoryDepth = 7;
constexpr uint32_t kSlotOutputUav    = 8;
constexpr uint32_t kSlotScatterUav   = 9;
constexpr uint32_t kSlotScatterClear = 10;
constexpr uint32_t kDescsPerSlot     = 11;
// Keep the shared 256-byte constants intact. DX12-only data follows at c16.
constexpr uint32_t kCbStrideBytes    = 512;
constexpr uint32_t kMatrixJitter = 128u;
constexpr uint32_t kAtlas = 256u;
struct Dx12ConstantsTail {
    float jitter[4];
    Dx12Rect hudless, depth, output, backbuffer, ui, mask;
};
static_assert(sizeof(Dx12ConstantsTail) == 112);
static_assert(sizeof(WarpConstants) + sizeof(Dx12ConstantsTail) <= kCbStrideBytes);

} // namespace

Dx12FrameWarp::~Dx12FrameWarp()
{
    shutdown();
}

static DXGI_FORMAT srgbSrvFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT Dx12FrameWarp::resolveSrvFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R11G11B10_FLOAT:
    default:
        return fmt;
    }
}

DXGI_FORMAT Dx12FrameWarp::resolveUavFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return fmt;
    }
}

bool Dx12FrameWarp::createRootSignature()
{
    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 8; // t0..t7
    srvRange.BaseShaderRegister = 0;
    srvRange.OffsetInDescriptorsFromTableStart = 0;

    D3D12_DESCRIPTOR_RANGE uavRange{};
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors = 2; // u0..u1
    uavRange.BaseShaderRegister = 0;
    uavRange.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER params[3] = {};
    // Slot 0: Root CBV b0
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // Slot 1: SRV table t0..t5
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srvRange;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // Slot 2: UAV table u0..u1
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &uavRange;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC samplers[2] = {};
    // s0: Point clamp
    samplers[0].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    samplers[0].AddressU = samplers[0].AddressV = samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samplers[0].ShaderRegister = 0;
    samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // s1: Linear clamp
    samplers[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samplers[1].AddressU = samplers[1].AddressV = samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samplers[1].ShaderRegister = 1;
    samplers[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 3;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 2;
    rsDesc.pStaticSamplers = samplers;

    Microsoft::WRL::ComPtr<ID3DBlob> sigBlob, errBlob;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
    if (FAILED(hr)) {
        lastError_ = "D3D12SerializeRootSignature failed";
        return false;
    }
    hr = device_->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                                      IID_PPV_ARGS(&rootSig_));
    if (FAILED(hr)) {
        lastError_ = "CreateRootSignature failed";
        return false;
    }
    return true;
}

bool Dx12FrameWarp::createPipelines(const Dx12WarpCreateInfo& info)
{
    if (!info.gatherDxil || info.gatherDxilSize == 0) {
        lastError_ = "gather DXIL shader binary must be provided";
        return false;
    }

    auto makePso = [&](const void* data, size_t size, Microsoft::WRL::ComPtr<ID3D12PipelineState>& outPso, const char* label) -> bool {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rootSig_.Get();
        desc.CS = {data, size};
        const HRESULT hr = device_->CreateComputePipelineState(&desc, IID_PPV_ARGS(&outPso));
        if (FAILED(hr)) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "CreateComputePipelineState (%s) failed: 0x%08X", label, static_cast<unsigned>(hr));
            lastError_ = buf;
            return false;
        }
        return true;
    };

    if (!makePso(info.gatherDxil, info.gatherDxilSize, gatherPso_, "gather")) {
        return false;
    }

    // Try 64-bit SM 6.6 fast path first unless forced to 32-bit fallback.
    useScatter32_ = true;
    const bool have64 = info.scatterDxil && info.scatterDxilSize > 0 &&
                        info.resolveDxil && info.resolveDxilSize > 0;
    if (!info.forceScatter32 && have64) {
        D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
        const bool sm66Ok = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
                            sm.HighestShaderModel >= D3D_SHADER_MODEL_6_6;
        if (sm66Ok &&
            makePso(info.scatterDxil, info.scatterDxilSize, scatterPso_, "scatter64") &&
            makePso(info.resolveDxil, info.resolveDxilSize, resolvePso_, "resolve64")) {
            useScatter32_ = false;
            return true;
        }
        scatterPso_.Reset();
        resolvePso_.Reset();
    }

    // Automatic universal 32-bit SM 6.0 fallback (works on Intel UHD, older AMD/NVIDIA GPUs).
    if (!info.scatter32DepthDxil || info.scatter32DepthDxilSize == 0 ||
        !info.scatter32CoordDxil || info.scatter32CoordDxilSize == 0 ||
        !info.resolve32Dxil || info.resolve32DxilSize == 0) {
        if (lastError_.empty()) {
            lastError_ = "64-bit scatter unsupported and no 32-bit fallback DXIL supplied";
        }
        return false;
    }

    return makePso(info.scatter32DepthDxil, info.scatter32DepthDxilSize, scatter32DepthPso_, "scatter32_depth") &&
           makePso(info.scatter32CoordDxil, info.scatter32CoordDxilSize, scatter32CoordPso_, "scatter32_coord") &&
           makePso(info.resolve32Dxil, info.resolve32DxilSize, resolve32Pso_, "resolve32");
}

bool Dx12FrameWarp::createResources()
{
    descStride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_DESCRIPTOR_HEAP_DESC gpuHeapDesc{};
    gpuHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    gpuHeapDesc.NumDescriptors = kDescsPerSlot * kFrameRingSize;
    gpuHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device_->CreateDescriptorHeap(&gpuHeapDesc, IID_PPV_ARGS(&gpuHeap_)))) {
        lastError_ = "CreateDescriptorHeap (GPU) failed";
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC cpuHeapDesc{};
    cpuHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    cpuHeapDesc.NumDescriptors = 1;
    cpuHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(device_->CreateDescriptorHeap(&cpuHeapDesc, IID_PPV_ARGS(&cpuClearHeap_)))) {
        lastError_ = "CreateDescriptorHeap (CPU clear) failed";
        return false;
    }

    // Ring of kFrameRingSize 256-byte aligned CBV upload slots (safe for multi-frame-in-flight).
    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC cbDesc{};
    cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    cbDesc.Width = static_cast<UINT64>(kCbStrideBytes) * kFrameRingSize;
    cbDesc.Height = 1;
    cbDesc.DepthOrArraySize = 1;
    cbDesc.MipLevels = 1;
    cbDesc.Format = DXGI_FORMAT_UNKNOWN;
    cbDesc.SampleDesc.Count = 1;
    cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device_->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
                                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                IID_PPV_ARGS(&cbUpload_)))) {
        lastError_ = "CreateCommittedResource (CBV upload) failed";
        return false;
    }
    D3D12_RANGE noRead{0, 0};
    void* mapped = nullptr;
    if (FAILED(cbUpload_->Map(0, &noRead, &mapped)) || !mapped) {
        lastError_ = "Map (CBV upload) failed";
        return false;
    }
    cbMapped_ = static_cast<uint8_t*>(mapped);

    // Matching default-heap CBV ring for GPU-timeline external matrixBuffer late-latch copies.
    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (FAILED(device_->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
                                                D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, nullptr,
                                                IID_PPV_ARGS(&cbGpu_)))) {
        lastError_ = "CreateCommittedResource (CBV GPU) failed";
        return false;
    }

    // Device-local 64-bit scatter buffer.
    scatterElements_ = static_cast<uint64_t>(maxWidth_) * maxHeight_;
    D3D12_RESOURCE_DESC sDesc{};
    sDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    sDesc.Width = scatterElements_ * sizeof(uint64_t);
    sDesc.Height = 1;
    sDesc.DepthOrArraySize = 1;
    sDesc.MipLevels = 1;
    sDesc.Format = DXGI_FORMAT_UNKNOWN;
    sDesc.SampleDesc.Count = 1;
    sDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    sDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device_->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &sDesc,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                IID_PPV_ARGS(&scatterBuf_)))) {
        lastError_ = "CreateCommittedResource (scatter buffer) failed";
        return false;
    }

    // Static CPU + GPU clear UAVs (raw R32_TYPELESS, 2x element count) for ClearUnorderedAccessViewUint.
    D3D12_UNORDERED_ACCESS_VIEW_DESC clearDesc{};
    clearDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    clearDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    clearDesc.Buffer.FirstElement = 0;
    clearDesc.Buffer.NumElements = static_cast<UINT>(scatterElements_ * 2u);
    clearDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device_->CreateUnorderedAccessView(scatterBuf_.Get(), nullptr, &clearDesc,
                                       cpuClearHeap_->GetCPUDescriptorHandleForHeapStart());
    for (uint32_t s = 0; s < kFrameRingSize; ++s) {
        D3D12_CPU_DESCRIPTOR_HANDLE gpuClearCpu = gpuHeap_->GetCPUDescriptorHandleForHeapStart();
        gpuClearCpu.ptr += static_cast<SIZE_T>(s * kDescsPerSlot + kSlotScatterClear) * descStride_;
        device_->CreateUnorderedAccessView(scatterBuf_.Get(), nullptr, &clearDesc, gpuClearCpu);
    }

    return true;
}

bool Dx12FrameWarp::init(const Dx12WarpCreateInfo& info)
{
    shutdown();
    if (!info.device || info.maxWidth == 0 || info.maxHeight == 0 || info.maxWidth > 8192 || info.maxHeight > 8192) {
        lastError_ = "Invalid Dx12WarpCreateInfo arguments (max supported 8192x8192)";
        return false;
    }
    device_ = info.device;
    maxWidth_ = info.maxWidth;
    maxHeight_ = info.maxHeight;

    if (!createRootSignature() || !createPipelines(info) || !createResources()) {
        shutdown();
        return false;
    }
    ready_ = true;
    lastError_.clear();
    return true;
}

void Dx12FrameWarp::shutdown()
{
    if (cbUpload_ && cbMapped_) {
        cbUpload_->Unmap(0, nullptr);
        cbMapped_ = nullptr;
    }
    scatterBuf_.Reset();
    cbGpu_.Reset();
    cbUpload_.Reset();
    cpuClearHeap_.Reset();
    gpuHeap_.Reset();
    resolve32Pso_.Reset();
    scatter32CoordPso_.Reset();
    scatter32DepthPso_.Reset();
    resolvePso_.Reset();
    scatterPso_.Reset();
    gatherPso_.Reset();
    useScatter32_ = false;
    rootSig_.Reset();
    device_.Reset();
    scatterElements_ = 0;
    scatterGen_ = 0;
    scatterDirty_ = true;
    ringSlot_ = 0;
    nextTokenId_ = 1;
    for (uint32_t i = 0; i < kFrameRingSize; ++i) {
        slotInUse_[i] = false;
        slotTokenId_[i] = 0;
        slotUsesExtMatrix_[i] = false;
        slotIsPassthrough_[i] = false;
    }
    lastOutW_ = 0;
    lastOutH_ = 0;
    maxWidth_ = 0;
    maxHeight_ = 0;
    ready_ = false;
}

void Dx12FrameWarp::updateDescriptors(uint32_t slot, const Dx12WarpResources& res, uint32_t outW, uint32_t outH)
{
    D3D12_CPU_DESCRIPTOR_HANDLE base = gpuHeap_->GetCPUDescriptorHandleForHeapStart();
    base.ptr += static_cast<SIZE_T>(slot * kDescsPerSlot) * descStride_;
    auto cpuAt = [&](uint32_t descIdx) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = base;
        h.ptr += static_cast<SIZE_T>(descIdx) * descStride_;
        return h;
    };

    auto writeTexSrv = [&](uint32_t slot, ID3D12Resource* r, uint32_t srgbFlag = 0) {
        const D3D12_RESOURCE_DESC rd = r->GetDesc();
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = (res.colorFlags & srgbFlag) ? srgbSrvFormat(rd.Format) : resolveSrvFormat(rd.Format);
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(r, &srv, cpuAt(slot));
    };

    writeTexSrv(kSlotHudless, res.hudless, Dx12WarpHudlessSrgb);
    writeTexSrv(kSlotDepth, res.depth);
    writeTexSrv(kSlotBackbuffer, res.backbuffer ? res.backbuffer : res.hudless,
                res.backbuffer ? Dx12WarpBackbufferSrgb : Dx12WarpHudlessSrgb);
    writeTexSrv(kSlotUi, res.ui ? res.ui : res.hudless, res.ui ? Dx12WarpUiSrgb : Dx12WarpHudlessSrgb);
    writeTexSrv(kSlotMask, res.noWarpMask ? res.noWarpMask : res.hudless);
    writeTexSrv(kSlotHistoryColor, res.historyHudless ? res.historyHudless : res.hudless);
    writeTexSrv(kSlotHistoryDepth, res.historyDepth ? res.historyDepth : res.depth);

    const UINT activeElems = outW * outH;
    D3D12_SHADER_RESOURCE_VIEW_DESC sSrv{};
    sSrv.Format = DXGI_FORMAT_UNKNOWN;
    sSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sSrv.Buffer.FirstElement = 0;
    sSrv.Buffer.NumElements = useScatter32_ ? (activeElems * 2u) : activeElems;
    sSrv.Buffer.StructureByteStride = useScatter32_ ? sizeof(uint32_t) : sizeof(uint64_t);
    device_->CreateShaderResourceView(scatterBuf_.Get(), &sSrv, cpuAt(kSlotScatterSrv));

    const D3D12_RESOURCE_DESC outDesc = res.output->GetDesc();
    D3D12_UNORDERED_ACCESS_VIEW_DESC outUav{};
    outUav.Format = resolveUavFormat(outDesc.Format);
    outUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device_->CreateUnorderedAccessView(res.output, nullptr, &outUav, cpuAt(kSlotOutputUav));

    D3D12_UNORDERED_ACCESS_VIEW_DESC sUav{};
    sUav.Format = DXGI_FORMAT_UNKNOWN;
    sUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    sUav.Buffer.FirstElement = 0;
    sUav.Buffer.NumElements = useScatter32_ ? (activeElems * 2u) : activeElems;
    sUav.Buffer.StructureByteStride = useScatter32_ ? sizeof(uint32_t) : sizeof(uint64_t);
    device_->CreateUnorderedAccessView(scatterBuf_.Get(), nullptr, &sUav, cpuAt(kSlotScatterUav));
}

bool Dx12FrameWarp::updateLateLatchMatrices(const WarpFrameToken& token, const WarpMatrixBuffer& matrices)
{
    if (!cbMapped_ || !token.valid || token.tokenId == 0 ||
        token.slot >= kFrameRingSize || !slotInUse_[token.slot] ||
        slotTokenId_[token.slot] != token.tokenId) {
        lastError_ = "Invalid, stale, or retired WarpFrameToken passed to updateLateLatchMatrices";
        return false;
    }
    if (slotUsesExtMatrix_[token.slot]) {
        lastError_ = "Cannot CPU late-latch a slot bound to an external GPU matrixBuffer";
        return false;
    }
    if (slotIsPassthrough_[token.slot]) {
        lastError_ = "Cannot CPU late-latch a Passthrough slot";
        return false;
    }
    const size_t offset = static_cast<size_t>(token.slot) * kCbStrideBytes;
    std::memcpy(cbMapped_ + offset, &matrices, sizeof(WarpMatrixBuffer));
    return true;
}

void Dx12FrameWarp::retireFrame(const WarpFrameToken& token)
{
    if (!token.valid || token.tokenId == 0 || token.slot >= kFrameRingSize ||
        !slotInUse_[token.slot] || slotTokenId_[token.slot] != token.tokenId) {
        return;
    }
    slotInUse_[token.slot] = false;
    slotTokenId_[token.slot] = 0;
    slotUsesExtMatrix_[token.slot] = false;
    slotIsPassthrough_[token.slot] = false;
}

void Dx12FrameWarp::discardFrame(const WarpFrameToken& token)
{
    if (!token.valid || token.tokenId == 0 || token.slot >= kFrameRingSize ||
        !slotInUse_[token.slot] || slotTokenId_[token.slot] != token.tokenId) {
        return;
    }
    if (token.clearedScatter) {
        // The clear was never executed on the GPU; force the next ScatterResolve to re-clear.
        scatterDirty_ = true;
        scatterGen_ = 0;
    }
    slotInUse_[token.slot] = false;
    slotTokenId_[token.slot] = 0;
    slotUsesExtMatrix_[token.slot] = false;
    slotIsPassthrough_[token.slot] = false;
}

uint32_t Dx12FrameWarp::inFlightCount() const
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < kFrameRingSize; ++i) {
        if (slotInUse_[i]) ++n;
    }
    return n;
}

bool Dx12FrameWarp::record(ID3D12GraphicsCommandList* cmd, const WarpPlan& plan, const Dx12WarpResources& res,
                           const Dx12WarpQueryInfo* profile, WarpFrameToken* outToken)
{
    if (!outToken) {
        lastError_ = "outToken is required; call retireFrame() or discardFrame() on the returned token";
        return false;
    }
    *outToken = {};
    if (!ready_ || !cmd || !plan.valid || !res.hudless || !res.depth || !res.output) {
        lastError_ = "Invalid record() state or null resources";
        return false;
    }
    const uint32_t outW = plan.constants.outputSize[0];
    const uint32_t outH = plan.constants.outputSize[1];
    const uint32_t depW = plan.constants.depthSize[0];
    const uint32_t depH = plan.constants.depthSize[1];
    if (outW == 0 || outH == 0 || outW > maxWidth_ || outH > maxHeight_ || depW == 0 || depH == 0) {
        lastError_ = "Warp dimensions must be non-zero and within initialized maxWidth/maxHeight";
        return false;
    }

    Dx12ConstantsTail tail{{res.matrixRenderedJitter.x, res.matrixRenderedJitter.y,
                            res.matrixTargetJitter.x, res.matrixTargetJitter.y},
                           res.hudlessRect, res.depthRect, res.outputRect, res.backbufferRect,
                           res.uiRect, res.maskRect};
    bool atlas = false;
    const auto checkRect = [&](ID3D12Resource* resource, Dx12Rect& r, uint32_t w, uint32_t h, bool fixed) {
        if (!(r.x || r.y || r.width || r.height)) {
            r = {0, 0, w, h};
            return true;
        }
        if (!resource || !r.width || !r.height || (fixed && (r.width != w || r.height != h))) return false;
        const auto desc = resource->GetDesc();
        if (uint64_t(r.x) + r.width > desc.Width || uint64_t(r.y) + r.height > desc.Height) return false;
        atlas |= r.x || r.y || r.width != w || r.height != h || desc.Width != w || desc.Height != h;
        return true;
    };
    if (!checkRect(res.hudless, tail.hudless, outW, outH, false) ||
        !checkRect(res.depth, tail.depth, depW, depH, true) ||
        !checkRect(res.output, tail.output, outW, outH, true) ||
        !checkRect(res.backbuffer, tail.backbuffer, outW, outH, false) ||
        !checkRect(res.ui, tail.ui, outW, outH, false) ||
        !checkRect(res.noWarpMask, tail.mask, outW, outH, false)) {
        lastError_ = "Invalid texture rectangle or inconsistent dispatch extent";
        return false;
    }
    const auto validSrgbInput = [&](ID3D12Resource* resource, uint32_t flag) {
        return (res.colorFlags & flag) == 0 ||
               (resource && srgbSrvFormat(resource->GetDesc().Format) != DXGI_FORMAT_UNKNOWN);
    };
    if (!validSrgbInput(res.hudless, Dx12WarpHudlessSrgb) ||
        !validSrgbInput(res.backbuffer, Dx12WarpBackbufferSrgb) ||
        !validSrgbInput(res.ui, Dx12WarpUiSrgb)) {
        lastError_ = "DX12 sRGB input flags require matching typed sRGB or typeless RGBA8/BGRA8 textures";
        return false;
    }
    const auto outputFormat = res.output->GetDesc().Format;
    if (outputFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || outputFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        lastError_ = "DX12 sRGB output requires a UAV-compatible resource and the sRGB output flag";
        return false;
    }
    constexpr uint32_t hdrOutput = 8u; // FLAG_HDR_OUTPUT
    constexpr uint32_t srgbOutput = 16u; // FLAG_SRGB_OUTPUT
    if ((res.colorFlags & Dx12WarpOutputSrgb) != 0u) {
        const auto uavFormat = resolveUavFormat(outputFormat);
        if ((plan.constants.flags & hdrOutput) != 0u ||
            (uavFormat != DXGI_FORMAT_R8G8B8A8_UNORM && uavFormat != DXGI_FORMAT_B8G8R8A8_UNORM)) {
            lastError_ = "DX12 sRGB output requires an SDR RGBA8/BGRA8 UNORM UAV";
            return false;
        }
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{uavFormat};
        if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
            (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0) {
            lastError_ = "DX12 device lacks typed UAV stores for the requested sRGB output format";
            return false;
        }
    }

    // Acquire a free slot — refuse to wrap onto a slot still owned by live/pending GPU work.
    uint32_t slot = kFrameRingSize;
    for (uint32_t probe = 0; probe < kFrameRingSize; ++probe) {
        const uint32_t cand = (ringSlot_ + probe) % kFrameRingSize;
        if (!slotInUse_[cand]) {
            slot = cand;
            break;
        }
    }
    if (slot == kFrameRingSize) {
        lastError_ = "All 8 frame ring slots are in use; call retireFrame() or discardFrame() first";
        return false;
    }
    ringSlot_ = (slot + 1u) % kFrameRingSize;

    WarpConstants c = plan.constants;
    if (!res.historyHudless || !res.historyDepth) c.flags &= ~(kWarpHasHistory | kWarpHistoryConfidence);
    if ((res.colorFlags & Dx12WarpOutputSrgb) != 0u) {
        c.flags |= srgbOutput;
    }
    if (plan.path == WarpPath::Passthrough) {
        c.targetToRendered = Mat4::identity();
        c.renderedToTarget = Mat4::identity();
    }
    const bool isScatter = (plan.path == WarpPath::ScatterResolve);
    bool needClear = false;
    if (isScatter) {
        if (scatterDirty_ || scatterGen_ == 0 || scatterGen_ >= 63 || outW != lastOutW_ || outH != lastOutH_) {
            scatterGen_ = 1;
            lastOutW_ = outW;
            lastOutH_ = outH;
            scatterDirty_ = false;
            needClear = true;
        } else {
            ++scatterGen_;
        }
        c.scatterGen = scatterGen_;
    }
    const uint64_t tokId = nextTokenId_++;
    if (nextTokenId_ == 0) nextTokenId_ = 1;
    const bool isPassthrough = (plan.path == WarpPath::Passthrough);
    const bool usesExtMatrix = (!isPassthrough && res.matrixBuffer != nullptr);
    slotInUse_[slot] = true;
    slotTokenId_[slot] = tokId;
    slotUsesExtMatrix_[slot] = usesExtMatrix;
    slotIsPassthrough_[slot] = isPassthrough;
    if (outToken) {
        outToken->tokenId = tokId;
        outToken->slot = slot;
        outToken->scatterGen = isScatter ? scatterGen_ : 0u;
        outToken->isScatter = isScatter;
        outToken->isPassthrough = isPassthrough;
        outToken->usesExternalMatrix = usesExtMatrix;
        outToken->clearedScatter = needClear;
        outToken->valid = true;
    }
    const size_t cbOffset = static_cast<size_t>(slot) * kCbStrideBytes;
    c.flags &= ~(kMatrixJitter | kAtlas);
    if (atlas) c.flags |= kAtlas;
    if (usesExtMatrix && (tail.jitter[0] || tail.jitter[1] || tail.jitter[2] || tail.jitter[3]))
        c.flags |= kMatrixJitter;
    std::memcpy(cbMapped_ + cbOffset, &c, sizeof(WarpConstants));
    std::memcpy(cbMapped_ + cbOffset + sizeof(c), &tail, sizeof(tail));

    D3D12_GPU_VIRTUAL_ADDRESS cbAddr = cbUpload_->GetGPUVirtualAddress() + cbOffset;
    // GPU-timeline late-latch: when an external 128-byte matrixBuffer is supplied on a warped frame,
    // merge its live [M, inv(M)] with our constants into this slot's cbGpu_ slice on the GPU timeline.
    if (usesExtMatrix) {
        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition = {cbGpu_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                             D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST};
        cmd->ResourceBarrier(1, &toCopy);
        cmd->CopyBufferRegion(cbGpu_.Get(), cbOffset, res.matrixBuffer, 0, sizeof(WarpMatrixBuffer));
        cmd->CopyBufferRegion(cbGpu_.Get(), cbOffset + sizeof(WarpMatrixBuffer), cbUpload_.Get(),
                              cbOffset + sizeof(WarpMatrixBuffer), sizeof(c) + sizeof(tail) - sizeof(WarpMatrixBuffer));
        D3D12_RESOURCE_BARRIER toCbv{};
        toCbv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCbv.Transition = {cbGpu_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
        cmd->ResourceBarrier(1, &toCbv);
        cbAddr = cbGpu_->GetGPUVirtualAddress() + cbOffset;
    }

    updateDescriptors(slot, res, outW, outH);

    ID3D12DescriptorHeap* heaps[] = {gpuHeap_.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetComputeRootSignature(rootSig_.Get());
    cmd->SetComputeRootConstantBufferView(0, cbAddr);

    D3D12_GPU_DESCRIPTOR_HANDLE srvTable = gpuHeap_->GetGPUDescriptorHandleForHeapStart();
    srvTable.ptr += static_cast<SIZE_T>(slot * kDescsPerSlot) * descStride_;
    D3D12_GPU_DESCRIPTOR_HANDLE uavTable = srvTable;
    uavTable.ptr += static_cast<SIZE_T>(kSlotOutputUav) * descStride_;
    cmd->SetComputeRootDescriptorTable(1, srvTable);
    cmd->SetComputeRootDescriptorTable(2, uavTable);

    const uint32_t outGX = (outW + 7u) / 8u;
    const uint32_t outGY = (outH + 7u) / 8u;

    if (plan.path == WarpPath::Passthrough || plan.path == WarpPath::Gather) {
        if (profile && profile->heap) {
            cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 0);
            cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 1);
            cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 2);
            cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 3);
        }
        cmd->SetPipelineState(gatherPso_.Get());
        cmd->Dispatch(outGX, outGY, 1);
        if (profile && profile->heap) {
            cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 4);
        }
        return true;
    }

    // Clear scatter buffer only on first frame, resolution change, or every 63rd frame wraparound.
    if (profile && profile->heap) cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 0);
    if (needClear) {
        D3D12_GPU_DESCRIPTOR_HANDLE clearGpu = gpuHeap_->GetGPUDescriptorHandleForHeapStart();
        clearGpu.ptr += static_cast<SIZE_T>(slot * kDescsPerSlot + kSlotScatterClear) * descStride_;
        const UINT zeros[4] = {0, 0, 0, 0};
        cmd->ClearUnorderedAccessViewUint(clearGpu, cpuClearHeap_->GetCPUDescriptorHandleForHeapStart(),
                                          scatterBuf_.Get(), zeros, 0, nullptr);

        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = scatterBuf_.Get();
        cmd->ResourceBarrier(1, &uavBarrier);
    }
    if (profile && profile->heap) cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 1);

    if (useScatter32_) {
        const uint32_t depGX = (depW + 7u) / 8u;
        const uint32_t depGY = (depH + 7u) / 8u;
        cmd->SetPipelineState(scatter32DepthPso_.Get());
        cmd->Dispatch(depGX, depGY, 1);

        D3D12_RESOURCE_BARRIER depthDone{};
        depthDone.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        depthDone.UAV.pResource = scatterBuf_.Get();
        cmd->ResourceBarrier(1, &depthDone);
        if (profile && profile->heap) cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 2);

        cmd->SetPipelineState(scatter32CoordPso_.Get());
        cmd->Dispatch(depGX, depGY, 1);

        D3D12_RESOURCE_BARRIER toSrv{};
        toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrv.Transition = {scatterBuf_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        cmd->ResourceBarrier(1, &toSrv);
        if (profile && profile->heap) cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 3);

        cmd->SetPipelineState(resolve32Pso_.Get());
        cmd->Dispatch(outGX, outGY, 1);
    } else {
        cmd->SetPipelineState(scatterPso_.Get());
        cmd->Dispatch((depW + 7u) / 8u, (depH + 7u) / 8u, 1);

        D3D12_RESOURCE_BARRIER toSrv{};
        toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrv.Transition = {scatterBuf_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        cmd->ResourceBarrier(1, &toSrv);
        if (profile && profile->heap) {
            cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 2);
            cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 3);
        }

        cmd->SetPipelineState(resolvePso_.Get());
        cmd->Dispatch(outGX, outGY, 1);
    }

    D3D12_RESOURCE_BARRIER backToUav{};
    backToUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    backToUav.Transition = {scatterBuf_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    cmd->ResourceBarrier(1, &backToUav);
    if (profile && profile->heap) cmd->EndQuery(profile->heap, D3D12_QUERY_TYPE_TIMESTAMP, profile->baseIndex + 4);
    return true;
}

} // namespace open_reflex
