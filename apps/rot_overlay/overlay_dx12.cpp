#include "overlay_dx12.hpp"

#include "rot_warp_dxil.h"
#include "rot_warp_vs_dxil.h"
#include "rot_warp_ps_dxil.h"
#include "luma_probe_dxil.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace rot_overlay {

using Microsoft::WRL::ComPtr;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kCbStride = 256;

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return b;
}

} // namespace

RotOverlayDx12::~RotOverlayDx12()
{
    shutdown();
}

bool RotOverlayDx12::init(HWND hwnd, uint32_t width, uint32_t height, bool preferLowPower, bool preferDirectRtv)
{
    shutdown();
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory_)))) {
        lastError_ = "CreateDXGIFactory1 failed";
        return false;
    }

    BOOL tearing = FALSE;
    ComPtr<IDXGIFactory5> f5;
    if (SUCCEEDED(factory_.As(&f5)) &&
        SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) {
        allowTearing_ = (tearing == TRUE);
    }

    const DXGI_GPU_PREFERENCE pref = preferLowPower
        ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
        : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    for (UINT i = 0; factory_->EnumAdapterByGpuPreference(i, pref, IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND; ++i) {
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
            adapter.Reset();
            continue;
        }
        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device_)))) {
            adapterLuid_ = desc.AdapterLuid;
            adapterName_ = desc.Description;
            break;
        }
        adapter.Reset();
    }
    if (!device_) {
        lastError_ = "No DX12 hardware adapter found";
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)))) {
        lastError_ = "CreateCommandQueue failed";
        return false;
    }

    for (uint32_t i = 0; i < kFrames; ++i) {
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs_[i])))) {
            lastError_ = "CreateCommandAllocator failed";
            return false;
        }
    }
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs_[0].Get(), nullptr, IID_PPV_ARGS(&cmd_)))) {
        lastError_ = "CreateCommandList failed";
        return false;
    }
    cmd_->Close();

    if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
        lastError_ = "CreateFence failed";
        return false;
    }
    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvent_) {
        lastError_ = "CreateEventW failed";
        return false;
    }

    if (!createPipeline()) {
        return false;
    }

    if (hwnd && width > 0 && height > 0) {
        // D3D12 flip-model swapchains forbid DXGI_USAGE_UNORDERED_ACCESS (0x887A0001 across all formats).
        // Use a fullscreen-triangle graphics PSO writing straight to the swapchain RTV instead of
        // compute -> workOut_ -> CopyResource, eliminating the intermediate texture and full-screen copy.
        directRtv_ = preferDirectRtv && (gfxPso_ != nullptr) && (rtvHeap_ != nullptr);

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = width;
        scd.Height = height;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc = {1, 0};
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = kFrames;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                    (allowTearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
        ComPtr<IDXGISwapChain1> sc1;
        if (FAILED(factory_->CreateSwapChainForHwnd(queue_.Get(), hwnd, &scd, nullptr, nullptr, &sc1)) ||
            FAILED(sc1.As(&swapchain_))) {
            lastError_ = "CreateSwapChainForHwnd failed";
            return false;
        }
        factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        swapchain_->SetMaximumFrameLatency(1);
        waitable_ = swapchain_->GetFrameLatencyWaitableObject();
        scW_ = width;
        scH_ = height;
        for (uint32_t i = 0; i < kFrames; ++i) {
            if (FAILED(swapchain_->GetBuffer(i, IID_PPV_ARGS(&backbuffers_[i])))) {
                lastError_ = "GetBuffer failed";
                return false;
            }
            if (rtvHeap_) {
                D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
                rtvCpu.ptr += static_cast<SIZE_T>(i) * rtvStride_;
                device_->CreateRenderTargetView(backbuffers_[i].Get(), nullptr, rtvCpu);
            }
        }
    }

    lastError_.clear();
    return true;
}

bool RotOverlayDx12::createPipeline()
{
    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 1;
    srvRange.BaseShaderRegister = 0;

    D3D12_DESCRIPTOR_RANGE uavRange{};
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors = 1;
    uavRange.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor = {0, 0};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &srvRange};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &uavRange};

    D3D12_STATIC_SAMPLER_DESC samp{};
    samp.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.ShaderRegister = 0;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 3;
    rsd.pParameters = params;
    rsd.NumStaticSamplers = 1;
    rsd.pStaticSamplers = &samp;

    ComPtr<ID3DBlob> sigBlob, errBlob;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob))) {
        lastError_ = "D3D12SerializeRootSignature failed";
        return false;
    }
    if (FAILED(device_->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&rootSig_)))) {
        lastError_ = "CreateRootSignature failed";
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = rootSig_.Get();
    psoDesc.CS = {g_rot_warp_dxil, sizeof(g_rot_warp_dxil)};
    if (FAILED(device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso_)))) {
        lastError_ = "CreateComputePipelineState failed";
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC probeDesc{};
    probeDesc.pRootSignature = rootSig_.Get();
    probeDesc.CS = {g_luma_probe_dxil, sizeof(g_luma_probe_dxil)};
    if (FAILED(device_->CreateComputePipelineState(&probeDesc, IID_PPV_ARGS(&probePso_)))) {
        lastError_ = "CreateComputePipelineState(luma_probe) failed";
        return false;
    }

    // Minimal graphics root signature (b0 + t0 + s0) & fullscreen-triangle PSO for direct RTV output.
    D3D12_ROOT_SIGNATURE_DESC gfxRsd{};
    gfxRsd.NumParameters = 2;
    gfxRsd.pParameters = params;
    gfxRsd.NumStaticSamplers = 1;
    gfxRsd.pStaticSamplers = &samp;
    ComPtr<ID3DBlob> gfxSigBlob, gfxErrBlob;
    if (SUCCEEDED(D3D12SerializeRootSignature(&gfxRsd, D3D_ROOT_SIGNATURE_VERSION_1, &gfxSigBlob, &gfxErrBlob)) &&
        SUCCEEDED(device_->CreateRootSignature(0, gfxSigBlob->GetBufferPointer(), gfxSigBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRootSig_)))) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso{};
        gpso.pRootSignature = gfxRootSig_.Get();
        gpso.VS = {g_rot_warp_vs_dxil, sizeof(g_rot_warp_vs_dxil)};
        gpso.PS = {g_rot_warp_ps_dxil, sizeof(g_rot_warp_ps_dxil)};
        gpso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpso.SampleMask = UINT_MAX;
        gpso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpso.NumRenderTargets = 1;
        gpso.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
        gpso.SampleDesc = {1, 0};
        if (SUCCEEDED(device_->CreateGraphicsPipelineState(&gpso, IID_PPV_ARGS(&gfxPso_)))) {
            D3D12_DESCRIPTOR_HEAP_DESC rhd{};
            rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            rhd.NumDescriptors = kFrames;
            if (SUCCEEDED(device_->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtvHeap_)))) {
                rtvStride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            } else {
                gfxPso_.Reset();
            }
        }
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kFrames * 4; // per-frame: warp SRV, warp UAV, probe SRV, probe UAV
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)))) {
        lastError_ = "CreateDescriptorHeap failed";
        return false;
    }
    descStride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_HEAP_PROPERTIES uh{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC cbd{};
    cbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    cbd.Width = kCbStride * kFrames;
    cbd.Height = 1;
    cbd.DepthOrArraySize = 1;
    cbd.MipLevels = 1;
    cbd.SampleDesc = {1, 0};
    cbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device_->CreateCommittedResource(&uh, D3D12_HEAP_FLAG_NONE, &cbd,
                                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cb_))) ||
        FAILED(device_->CreateCommittedResource(&uh, D3D12_HEAP_FLAG_NONE, &cbd,
                                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&probeCb_)))) {
        lastError_ = "CreateCommittedResource(CB) failed";
        return false;
    }
    D3D12_RANGE none{0, 0};
    if (FAILED(cb_->Map(0, &none, reinterpret_cast<void**>(&cbMapped_))) ||
        FAILED(probeCb_->Map(0, &none, reinterpret_cast<void**>(&probeCbMapped_)))) {
        lastError_ = "CB Map failed";
        return false;
    }

    constexpr UINT64 kProbeBytes = 64ull * 36ull * sizeof(float);
    D3D12_HEAP_PROPERTIES dh{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_HEAP_PROPERTIES rh{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC pbd = cbd;
    pbd.Width = kProbeBytes;
    pbd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &pbd,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&probeBuf_)))) {
        lastError_ = "CreateCommittedResource(probeBuf) failed";
        return false;
    }
    pbd.Flags = D3D12_RESOURCE_FLAG_NONE;
    for (uint32_t i = 0; i < kFrames; ++i) {
        if (FAILED(device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &pbd,
                                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&probeReadback_[i])))) {
            lastError_ = "CreateCommittedResource(probeReadback) failed";
            return false;
        }
    }
    return true;
}

bool RotOverlayDx12::ensureWorkTexture(uint32_t w, uint32_t h)
{
    if (workOut_ && workW_ == w && workH_ == h) {
        return true;
    }
    workOut_.Reset();
    D3D12_HEAP_PROPERTIES dh{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc = {1, 0};
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &td,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&workOut_)))) {
        lastError_ = "CreateCommittedResource(workOut) failed";
        return false;
    }
    workW_ = w;
    workH_ = h;
    return true;
}

RotWarpConstants RotOverlayDx12::buildConstants(uint32_t w, uint32_t h, const AngleDelta& delta,
                                                const OverlaySettings& cfg, bool passthrough) const
{
    const RotMatrix3x3 m = buildRotationMatrix(delta.yawRad, delta.pitchRad);
    const double vfovRad = std::clamp(cfg.fovYDeg, 20.0, 140.0) * (kPi / 180.0);
    const double tanY = std::tan(vfovRad * 0.5);
    const double aspect = (h > 0) ? (static_cast<double>(w) / static_cast<double>(h)) : (16.0 / 9.0);
    const double tanX = tanY * aspect;

    RotWarpConstants c{};
    std::memcpy(c.rotRow0, m.row0.data(), sizeof(c.rotRow0));
    std::memcpy(c.rotRow1, m.row1.data(), sizeof(c.rotRow1));
    std::memcpy(c.rotRow2, m.row2.data(), sizeof(c.rotRow2));
    c.size[0] = w;
    c.size[1] = h;
    c.invSize[0] = (w > 0) ? (1.0f / static_cast<float>(w)) : 0.0f;
    c.invSize[1] = (h > 0) ? (1.0f / static_cast<float>(h)) : 0.0f;
    c.tanHalfFov[0] = static_cast<float>(tanX);
    c.tanHalfFov[1] = static_cast<float>(tanY);
    c.overscan = static_cast<float>(std::max(1.0, cfg.overscan));
    c.crosshairRadius = static_cast<float>(std::max(0.0, cfg.crosshairRadiusPx));
    c.flags = (passthrough ? 1u : 0u) | (cfg.clampBorder ? 2u : 0u);
    c.hudBottomPx = cfg.hudBottomPx;
    return c;
}

bool RotOverlayDx12::resizeSwapchain(uint32_t width, uint32_t height)
{
    if (!swapchain_ || width == 0 || height == 0) {
        return false;
    }
    if (width == scW_ && height == scH_) {
        return true;
    }
    waitGpu();
    for (uint32_t i = 0; i < kFrames; ++i) {
        backbuffers_[i].Reset();
        cachedOut_[i] = nullptr;
    }
    const UINT flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                       (allowTearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
    if (FAILED(swapchain_->ResizeBuffers(kFrames, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, flags))) {
        lastError_ = "ResizeBuffers failed";
        return false;
    }
    for (uint32_t i = 0; i < kFrames; ++i) {
        if (FAILED(swapchain_->GetBuffer(i, IID_PPV_ARGS(&backbuffers_[i])))) {
            return false;
        }
        if (rtvHeap_) {
            D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
            rtvCpu.ptr += static_cast<SIZE_T>(i) * rtvStride_;
            device_->CreateRenderTargetView(backbuffers_[i].Get(), nullptr, rtvCpu);
        }
    }
    scW_ = width;
    scH_ = height;
    return true;
}

void RotOverlayDx12::waitGpu()
{
    if (!queue_ || !fence_ || !fenceEvent_) {
        return;
    }
    const uint64_t sig = ++fenceValue_;
    if (SUCCEEDED(queue_->Signal(fence_.Get(), sig))) {
        if (fence_->GetCompletedValue() < sig) {
            fence_->SetEventOnCompletion(sig, fenceEvent_);
            WaitForSingleObject(fenceEvent_, 5000);
        }
    }
}

bool RotOverlayDx12::renderAndPresent(ID3D12Resource* src,
                                      D3D12_RESOURCE_STATES srcState,
                                      uint32_t srcW,
                                      uint32_t srcH,
                                      const AngleDelta& delta,
                                      const OverlaySettings& cfg,
                                      bool passthrough,
                                      bool runLumaProbe,
                                      double captureTimeSec)
{
    if (!swapchain_ || !src || srcW == 0 || srcH == 0) {
        return false;
    }
    if (waitable_) {
        WaitForSingleObjectEx(waitable_, 100, TRUE);
    }

    const UINT fi = swapchain_->GetCurrentBackBufferIndex();
    if (fence_->GetCompletedValue() < frameFence_[fi]) {
        fence_->SetEventOnCompletion(frameFence_[fi], fenceEvent_);
        WaitForSingleObject(fenceEvent_, 1000);
    }
    if (!directRtv_ && !ensureWorkTexture(scW_, scH_)) {
        return false;
    }

    const RotWarpConstants c = buildConstants(scW_, scH_, delta, cfg, passthrough);
    std::memcpy(cbMapped_ + static_cast<size_t>(fi) * kCbStride, &c, sizeof(c));

    const DXGI_FORMAT srcFmt = src->GetDesc().Format;

    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = heap_->GetCPUDescriptorHandleForHeapStart();
    srvCpu.ptr += static_cast<SIZE_T>(fi * 4u) * descStride_;
    D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = srvCpu;
    uavCpu.ptr += descStride_;

    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = srcFmt;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    if (cachedSrc_[fi] != src || cachedSrcFmt_[fi] != srcFmt) {
        device_->CreateShaderResourceView(src, &srvd, srvCpu);
        cachedSrc_[fi] = src;
        cachedSrcFmt_[fi] = srcFmt;
    }

    if (!directRtv_ && cachedOut_[fi] != workOut_.Get()) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavd{};
        uavd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        uavd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(workOut_.Get(), nullptr, &uavd, uavCpu);
        cachedOut_[fi] = workOut_.Get();
    }

    uint32_t ps = 0;
    const bool doProbe = runLumaProbe && probePso_ && probeBuf_;
    if (doProbe) {
        ps = probeSlot_;
        if (!probePending_[ps] || fence_->GetCompletedValue() >= probeFence_[ps]) {
            const uint32_t pConsts[4] = {srcW, srcH, 64u, 36u};
            std::memcpy(probeCbMapped_ + static_cast<size_t>(ps) * kCbStride, pConsts, sizeof(pConsts));
            D3D12_CPU_DESCRIPTOR_HANDLE pSrvCpu = srvCpu;
            pSrvCpu.ptr += static_cast<SIZE_T>(2) * descStride_;
            D3D12_CPU_DESCRIPTOR_HANDLE pUavCpu = pSrvCpu;
            pUavCpu.ptr += descStride_;
            if (cachedProbeSrc_[fi] != src || cachedProbeFmt_[fi] != srcFmt) {
                device_->CreateShaderResourceView(src, &srvd, pSrvCpu);
                cachedProbeSrc_[fi] = src;
                cachedProbeFmt_[fi] = srcFmt;
            }
            if (!cachedProbeUav_[fi]) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC pUavd{};
                pUavd.Format = DXGI_FORMAT_UNKNOWN;
                pUavd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                pUavd.Buffer.NumElements = 64u * 36u;
                pUavd.Buffer.StructureByteStride = sizeof(float);
                device_->CreateUnorderedAccessView(probeBuf_.Get(), nullptr, &pUavd, pUavCpu);
                cachedProbeUav_[fi] = true;
            }
        }
    }

    allocs_[fi]->Reset();
    cmd_->Reset(allocs_[fi].Get(), directRtv_ ? gfxPso_.Get() : pso_.Get());

    const D3D12_RESOURCE_STATES targetSrcState = directRtv_
        ? (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (srcState != targetSrcState) {
        auto b = transition(src, srcState, targetSrcState);
        cmd_->ResourceBarrier(1, &b);
    }

    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    cmd_->SetDescriptorHeaps(1, heaps);
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = heap_->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<SIZE_T>(fi * 4u) * descStride_;
    const D3D12_GPU_VIRTUAL_ADDRESS cbAddr = cb_->GetGPUVirtualAddress() + static_cast<size_t>(fi) * kCbStride;

    if (directRtv_) {
        auto toRt = transition(backbuffers_[fi].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cmd_->ResourceBarrier(1, &toRt);
        D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
        rtvCpu.ptr += static_cast<SIZE_T>(fi) * rtvStride_;
        D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(scW_), static_cast<float>(scH_), 0.0f, 1.0f};
        D3D12_RECT sc{0, 0, static_cast<LONG>(scW_), static_cast<LONG>(scH_)};
        cmd_->RSSetViewports(1, &vp);
        cmd_->RSSetScissorRects(1, &sc);
        cmd_->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
        cmd_->SetGraphicsRootSignature(gfxRootSig_.Get());
        cmd_->SetGraphicsRootConstantBufferView(0, cbAddr);
        cmd_->SetGraphicsRootDescriptorTable(1, srvGpu);
        cmd_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmd_->DrawInstanced(3, 1, 0, 0);
    } else {
        cmd_->SetComputeRootSignature(rootSig_.Get());
        cmd_->SetComputeRootConstantBufferView(0, cbAddr);
        D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = srvGpu;
        uavGpu.ptr += descStride_;
        cmd_->SetComputeRootDescriptorTable(1, srvGpu);
        cmd_->SetComputeRootDescriptorTable(2, uavGpu);
        cmd_->Dispatch((scW_ + 7u) / 8u, (scH_ + 7u) / 8u, 1);
    }

    const bool submitProbe = doProbe && (!probePending_[ps] || fence_->GetCompletedValue() >= probeFence_[ps]);
    if (submitProbe) {
        D3D12_GPU_DESCRIPTOR_HANDLE pSrvGpu = srvGpu;
        pSrvGpu.ptr += static_cast<SIZE_T>(2) * descStride_;
        D3D12_GPU_DESCRIPTOR_HANDLE pUavGpu = pSrvGpu;
        pUavGpu.ptr += descStride_;
        cmd_->SetComputeRootSignature(rootSig_.Get());
        cmd_->SetPipelineState(probePso_.Get());
        cmd_->SetComputeRootConstantBufferView(0, probeCb_->GetGPUVirtualAddress() + static_cast<size_t>(ps) * kCbStride);
        cmd_->SetComputeRootDescriptorTable(1, pSrvGpu);
        cmd_->SetComputeRootDescriptorTable(2, pUavGpu);
        cmd_->Dispatch(8, 5, 1);

        auto toCopy = transition(probeBuf_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd_->ResourceBarrier(1, &toCopy);
        cmd_->CopyBufferRegion(probeReadback_[ps].Get(), 0, probeBuf_.Get(), 0, 64ull * 36ull * sizeof(float));
        auto backUav = transition(probeBuf_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd_->ResourceBarrier(1, &backUav);
    }

    if (directRtv_) {
        auto toPresent = transition(backbuffers_[fi].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        cmd_->ResourceBarrier(1, &toPresent);
    } else {
        D3D12_RESOURCE_BARRIER barriers[2] = {
            transition(workOut_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
            transition(backbuffers_[fi].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST),
        };
        cmd_->ResourceBarrier(2, barriers);
        cmd_->CopyResource(backbuffers_[fi].Get(), workOut_.Get());

        D3D12_RESOURCE_BARRIER back[2] = {
            transition(workOut_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            transition(backbuffers_[fi].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT),
        };
        cmd_->ResourceBarrier(2, back);
    }

    if (srcState != targetSrcState) {
        auto b = transition(src, targetSrcState, srcState);
        cmd_->ResourceBarrier(1, &b);
    }

    cmd_->Close();
    ID3D12CommandList* lists[] = {cmd_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    swapchain_->Present(0, allowTearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0u);
    frameFence_[fi] = ++fenceValue_;
    queue_->Signal(fence_.Get(), frameFence_[fi]);
    if (submitProbe) {
        probeFence_[ps] = frameFence_[fi];
        probeTime_[ps] = captureTimeSec;
        probePending_[ps] = true;
        probeSlot_ = (ps + 1u) % kFrames;
    }
    return true;
}

bool RotOverlayDx12::pollLumaProbe(float outLuma[64 * 36], double& outCaptureTimeSec)
{
    if (!fence_ || !outLuma) {
        return false;
    }
    const uint64_t completed = fence_->GetCompletedValue();
    for (uint32_t i = 0; i < kFrames; ++i) {
        if (probePending_[i] && completed >= probeFence_[i]) {
            void* p = nullptr;
            D3D12_RANGE rd{0, 64ull * 36ull * sizeof(float)};
            if (SUCCEEDED(probeReadback_[i]->Map(0, &rd, &p)) && p) {
                std::memcpy(outLuma, p, 64ull * 36ull * sizeof(float));
                D3D12_RANGE none{0, 0};
                probeReadback_[i]->Unmap(0, &none);
                outCaptureTimeSec = probeTime_[i];
                probePending_[i] = false;
                return true;
            }
            probePending_[i] = false;
        }
    }
    return false;
}

bool RotOverlayDx12::runOffscreenTest(uint32_t width, uint32_t height,
                                      const uint8_t* srcBgra,
                                      const AngleDelta& delta,
                                      const OverlaySettings& cfg,
                                      bool passthrough,
                                      uint8_t* outBgra,
                                      double* outGpuMs)
{
    if (!device_ || !srcBgra || !outBgra || width == 0 || height == 0) {
        return false;
    }
    waitGpu();
    if (!ensureWorkTexture(width, height)) {
        return false;
    }

    const UINT pitch = (width * 4u + 255u) & ~255u;
    const UINT64 bytes = static_cast<UINT64>(pitch) * height;

    D3D12_HEAP_PROPERTIES dh{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_HEAP_PROPERTIES uh{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_HEAP_PROPERTIES rh{D3D12_HEAP_TYPE_READBACK};

    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = width;
    td.Height = height;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc = {1, 0};

    ComPtr<ID3D12Resource> srcTex, upBuf, rdBuf;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc = {1, 0};
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if (FAILED(device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&srcTex))) ||
        FAILED(device_->CreateCommittedResource(&uh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBuf))) ||
        FAILED(device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rdBuf)))) {
        return false;
    }

    uint8_t* mp = nullptr;
    D3D12_RANGE none{0, 0};
    upBuf->Map(0, &none, reinterpret_cast<void**>(&mp));
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(mp + static_cast<size_t>(y) * pitch, srcBgra + static_cast<size_t>(y) * width * 4u, width * 4u);
    }
    upBuf->Unmap(0, nullptr);

    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = srvCpu;
    uavCpu.ptr += descStride_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(srcTex.Get(), &srvd, srvCpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavd{};
    uavd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    uavd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device_->CreateUnorderedAccessView(workOut_.Get(), nullptr, &uavd, uavCpu);

    const RotWarpConstants c = buildConstants(width, height, delta, cfg, passthrough);
    std::memcpy(cbMapped_, &c, sizeof(c));

    ComPtr<ID3D12QueryHeap> qh;
    ComPtr<ID3D12Resource> qrb;
    if (outGpuMs) {
        D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
        device_->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qh));
        D3D12_RESOURCE_DESC qbd = bd;
        qbd.Width = 16;
        device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &qbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&qrb));
    }

    allocs_[0]->Reset();
    cmd_->Reset(allocs_[0].Get(), pso_.Get());

    D3D12_TEXTURE_COPY_LOCATION us{upBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    us.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, width, height, 1, pitch};
    D3D12_TEXTURE_COPY_LOCATION ud{srcTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    cmd_->CopyTextureRegion(&ud, 0, 0, 0, &us, nullptr);
    auto toSrv = transition(srcTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    cmd_->ResourceBarrier(1, &toSrv);

    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    cmd_->SetDescriptorHeaps(1, heaps);
    cmd_->SetComputeRootSignature(rootSig_.Get());
    cmd_->SetComputeRootConstantBufferView(0, cb_->GetGPUVirtualAddress());
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = heap_->GetGPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = srvGpu;
    uavGpu.ptr += descStride_;
    cmd_->SetComputeRootDescriptorTable(1, srvGpu);
    cmd_->SetComputeRootDescriptorTable(2, uavGpu);

    if (qh) {
        for (int w = 0; w < 5; ++w) {
            cmd_->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
            D3D12_RESOURCE_BARRIER ub{};
            ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            ub.UAV.pResource = workOut_.Get();
            cmd_->ResourceBarrier(1, &ub);
        }
        cmd_->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        for (int i = 0; i < 40; ++i) {
            cmd_->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
            D3D12_RESOURCE_BARRIER ub{};
            ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            ub.UAV.pResource = workOut_.Get();
            cmd_->ResourceBarrier(1, &ub);
        }
        cmd_->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        cmd_->ResolveQueryData(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, qrb.Get(), 0);
    } else {
        cmd_->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
    }

    auto toCopy = transition(workOut_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmd_->ResourceBarrier(1, &toCopy);
    D3D12_TEXTURE_COPY_LOCATION rs{workOut_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    D3D12_TEXTURE_COPY_LOCATION rd{rdBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rd.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, width, height, 1, pitch};
    cmd_->CopyTextureRegion(&rd, 0, 0, 0, &rs, nullptr);
    auto toUav = transition(workOut_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cmd_->ResourceBarrier(1, &toUav);
    cmd_->Close();

    ID3D12CommandList* lists[] = {cmd_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    waitGpu();

    uint8_t* rp = nullptr;
    D3D12_RANGE rr{0, static_cast<SIZE_T>(bytes)};
    rdBuf->Map(0, &rr, reinterpret_cast<void**>(&rp));
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(outBgra + static_cast<size_t>(y) * width * 4u, rp + static_cast<size_t>(y) * pitch, width * 4u);
    }
    rdBuf->Unmap(0, &none);

    if (outGpuMs && qrb) {
        uint64_t freq = 0;
        queue_->GetTimestampFrequency(&freq);
        uint64_t* ts = nullptr;
        D3D12_RANGE qr{0, 16};
        qrb->Map(0, &qr, reinterpret_cast<void**>(&ts));
        *outGpuMs = (freq > 0) ? ((static_cast<double>(ts[1] - ts[0]) * 1000.0 / static_cast<double>(freq)) / 40.0) : 0.0;
        qrb->Unmap(0, &none);
    }
    return true;
}

void RotOverlayDx12::shutdown()
{
    waitGpu();
    workOut_.Reset();
    workW_ = workH_ = 0;
    if (cbMapped_ && cb_) {
        cb_->Unmap(0, nullptr);
        cbMapped_ = nullptr;
    }
    cb_.Reset();
    if (probeCbMapped_ && probeCb_) {
        probeCb_->Unmap(0, nullptr);
        probeCbMapped_ = nullptr;
    }
    probeCb_.Reset();
    probeBuf_.Reset();
    for (uint32_t i = 0; i < kFrames; ++i) {
        probeReadback_[i].Reset();
        probePending_[i] = false;
        probeFence_[i] = 0;
    }
    rtvHeap_.Reset();
    heap_.Reset();
    probePso_.Reset();
    gfxPso_.Reset();
    pso_.Reset();
    gfxRootSig_.Reset();
    rootSig_.Reset();
    for (uint32_t i = 0; i < kFrames; ++i) {
        backbuffers_[i].Reset();
        allocs_[i].Reset();
        cachedSrc_[i] = nullptr;
        cachedSrcFmt_[i] = DXGI_FORMAT_UNKNOWN;
        cachedOut_[i] = nullptr;
        cachedProbeSrc_[i] = nullptr;
        cachedProbeFmt_[i] = DXGI_FORMAT_UNKNOWN;
        cachedProbeUav_[i] = false;
    }
    directRtv_ = false;
    cmd_.Reset();
    if (waitable_) {
        CloseHandle(waitable_);
        waitable_ = nullptr;
    }
    swapchain_.Reset();
    fence_.Reset();
    if (fenceEvent_) {
        CloseHandle(fenceEvent_);
        fenceEvent_ = nullptr;
    }
    queue_.Reset();
    device_.Reset();
    factory_.Reset();
}

} // namespace rot_overlay
