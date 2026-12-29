#include "overlay_dx12.hpp"

#include "rot_warp_dxil.h"
#include "rot_warp_vs_dxil.h"
#include "overlay_ps_dxil.h"
#include "luma_probe_dxil.h"
#include "rotation_guard.hpp"
#include "continuity_dxil.h"
#include "mask_dxil.h"
#include "seed_dxil.h"
#include "pull_dxil.h"
#include "push_dxil.h"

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

bool RotOverlayDx12::init(HWND hwnd, uint32_t width, uint32_t height, bool preferLowPower,
                          bool preferDirectRtv, bool scRgb)
{
    shutdown();
    outputFormat_ = scRgb ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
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
        scd.Format = outputFormat_;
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
        if (scRgb) {
            constexpr auto space = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
            UINT support = 0;
            if (FAILED(swapchain_->CheckColorSpaceSupport(space, &support)) ||
                !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) ||
                FAILED(swapchain_->SetColorSpace1(space))) {
                lastError_ = "scRGB presentation unavailable";
                return false;
            }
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
    srvRange.NumDescriptors = 5;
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

    const D3D12_SHADER_BYTECODE passes[] = {
        {g_continuity_dxil,sizeof(g_continuity_dxil)}, {g_mask_dxil,sizeof(g_mask_dxil)},
        {g_seed_dxil,sizeof(g_seed_dxil)}, {g_pull_dxil,sizeof(g_pull_dxil)}, {g_push_dxil,sizeof(g_push_dxil)}
    };
    for (unsigned i=0; i<5; ++i) {
        psoDesc.CS = passes[i];
        if (FAILED(device_->CreateComputePipelineState(&psoDesc,IID_PPV_ARGS(&auxPso_[i])))) {
            lastError_ = "Reconstruction pipeline creation failed";
            return false;
        }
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
        gpso.PS = {g_overlay_ps_dxil, sizeof(g_overlay_ps_dxil)};
        gpso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpso.SampleMask = UINT_MAX;
        gpso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpso.NumRenderTargets = 1;
        gpso.RTVFormats[0] = outputFormat_;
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
    hd.NumDescriptors = kFrames * page;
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
    D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,5*kFrames,0};
    auto qbd = pbd;
    qbd.Width = 40*kFrames;
    if (SUCCEEDED(device_->CreateQueryHeap(&qhd,IID_PPV_ARGS(&queries_))) &&
        SUCCEEDED(device_->CreateCommittedResource(&rh,D3D12_HEAP_FLAG_NONE,&qbd,
            D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&timestamps_))))
        queue_->GetTimestampFrequency(&frequency_);
    for (uint32_t i = 0; i < kFrames; ++i) {
        if (FAILED(device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &pbd,
                                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&probeReadback_[i])))) {
            lastError_ = "CreateCommittedResource(probeReadback) failed";
            return false;
        }
    }
    return true;
}

bool RotOverlayDx12::prepareHistory(ID3D12Resource* source, D3D12_CPU_DESCRIPTOR_HANDLE srv,
                                    const D3D12_SHADER_RESOURCE_VIEW_DESC& view, RotWarpConstants& constants,
                                    bool enabled, double timestamp)
{
    auto desc = source->GetDesc();
    enabled = enabled && desc.Width == constants.size[0] && desc.Height == constants.size[1];
    if (enabled && (!history_[0] || !history_[1] || !history_[2] || history_[0]->GetDesc().Width != desc.Width ||
                    history_[0]->GetDesc().Height != desc.Height || history_[0]->GetDesc().Format != desc.Format)) {
        if ((history_[0] || history_[1] || history_[2]) && !waitGpu(1000)) enabled = false;
        if (enabled) {
            historyCount_ = 0;
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
            for (auto& image : history_) {
                image.Reset();
                if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                           D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&image)))) {
                    enabled = false;
                    break;
                }
            }
        }
    }
    if (!enabled || (timestamp > 0 && (timestamp < historyTime_ || timestamp - historyTime_ > 0.25)))
        historyCount_ = 0;
    // An input-only refresh reuses the newest capture. Skip its saved copy
    // so the classifier still sees two distinct earlier images.
    const unsigned repeat = historyCount_ && timestamp > 0 && timestamp == historyTime_ ? 1u : 0u;
    const bool ready = historyCount_ >= 2u + repeat;
    if (ready) constants.flags |= 4u;
    for (unsigned i = 0; i < 2; ++i) {
        auto& image = history_[(historySlot_ + 2u - i - repeat) % 3u];
        srv.ptr += descStride_;
        device_->CreateShaderResourceView(ready ? image.Get() : source, &view, srv);
    }
    return enabled && !repeat;
}

void RotOverlayDx12::copyHistory(ID3D12Resource* source, D3D12_RESOURCE_STATES state)
{
    auto* dst = history_[historySlot_].Get();
    D3D12_RESOURCE_BARRIER barriers[] = {
        transition(source, state, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(dst, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)
    };
    cmd_->ResourceBarrier(2, barriers);
    cmd_->CopyResource(dst, source);
    for (auto& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cmd_->ResourceBarrier(2, barriers);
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
    td.Format = outputFormat_;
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

    const double vfovRad = std::clamp(cfg.fovYDeg, 20.0, 140.0) * (kPi / 180.0);
    const double tanY = std::tan(vfovRad * 0.5);
    const double aspect = (h > 0) ? (static_cast<double>(w) / static_cast<double>(h)) : (16.0 / 9.0);
    const double tanX = tanY * aspect;

    const auto limited = limitExposure(delta,tanX,tanY,cfg.overscan,cfg.edgeBudget);
    const auto m = buildRotationMatrix(limited.yawRad,limited.pitchRad);
    const auto old = buildRotationMatrix(cfg.frameMotion.yawRad,cfg.frameMotion.pitchRad);
    RotWarpConstants c{};
    std::memcpy(c.previous[0],old.row0.data(),16);
    std::memcpy(c.previous[1],old.row1.data(),16);
    std::memcpy(c.previous[2],old.row2.data(),16);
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
    if (width == scW_ && height == scH_ && backbuffers_[0] && backbuffers_[1]) {
        return true;
    }
    if (!waitGpu(1000)) {
        return false;
    }
    for (uint32_t i = 0; i < kFrames; ++i) {
        backbuffers_[i].Reset();
        cachedOut_[i] = nullptr;
    }
    const UINT flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                       (allowTearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
    const bool resized = SUCCEEDED(swapchain_->ResizeBuffers(kFrames, width, height,
                                                             outputFormat_, flags));
    if (!resized) {
        lastError_ = "ResizeBuffers failed";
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
    if (resized) {
        scW_ = width;
        scH_ = height;
    }
    return resized;
}

bool RotOverlayDx12::waitGpu(DWORD timeoutMs)
{
    if (!queue_ || !fence_ || !fenceEvent_) {
        return false;
    }
    const uint64_t value = ++fenceValue_;
    if (FAILED(queue_->Signal(fence_.Get(), value))) {
        return false;
    }
    if (fence_->GetCompletedValue() < value) {
        if (timeoutMs == INFINITE) {
            if (FAILED(fence_->SetEventOnCompletion(value, nullptr))) return false;
        } else if (FAILED(fence_->SetEventOnCompletion(value, fenceEvent_)) ||
                   WaitForSingleObject(fenceEvent_, timeoutMs) != WAIT_OBJECT_0) {
            return false;
        }
    }
    const auto completed = fence_->GetCompletedValue();
    return completed >= value && completed != UINT64_MAX;
}

bool RotOverlayDx12::waitForFrame()
{
    if (!swapchain_ || submissionFailed_) {
        return false;
    }
    if (waitable_ && !hasPresentCredit_) {
        if (WaitForSingleObject(waitable_, 100) != WAIT_OBJECT_0) {
            return false;
        }
        hasPresentCredit_ = true;
    }
    const auto value = frameFence_[swapchain_->GetCurrentBackBufferIndex()];
    if (fence_->GetCompletedValue() < value &&
        (FAILED(fence_->SetEventOnCompletion(value, fenceEvent_)) ||
         WaitForSingleObject(fenceEvent_, 1000) != WAIT_OBJECT_0)) {
        return false;
    }
    const auto completed = fence_->GetCompletedValue();
    if (completed == UINT64_MAX) {
        lastError_ = "D3D12 device removed";
        submissionFailed_ = true;
    }
    return completed >= value && completed != UINT64_MAX;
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
    const UINT fi = swapchain_->GetCurrentBackBufferIndex();
    if (!backbuffers_[fi]) {
        return false;
    }
    if (!directRtv_ && !ensureWorkTexture(scW_, scH_)) {
        return false;
    }

    auto c = buildConstants(scW_, scH_, delta, cfg, passthrough);

    const DXGI_FORMAT srcFmt = src->GetDesc().Format;

    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = heap_->GetCPUDescriptorHandleForHeapStart();
    srvCpu.ptr += static_cast<SIZE_T>(fi * page) * descStride_;
    D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = srvCpu;
    uavCpu.ptr += 5u * descStride_;

    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = srcFmt;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    if (cachedSrc_[fi].Get() != src || cachedSrcFmt_[fi] != srcFmt) {
        device_->CreateShaderResourceView(src, &srvd, srvCpu);
        cachedSrc_[fi] = src;
        cachedSrcFmt_[fi] = srcFmt;
    }

    const bool updateHistory = prepareHistory(src, srvCpu, srvd, c, (cfg.staticHud || cfg.temporal()) && !passthrough, captureTimeSec);
    // During a resize WGC and DXGI can briefly disagree. Avoid sampling
    // mismatched history until the first corresponding capture arrives.
    if (srcW != scW_ || srcH != scH_) {
        invalidateHistory();
        if (cfg.cubic) c.flags |= 8;
    } else if (!prepareAux(cfg,c,updateHistory)) {
        lastError_ = "Cannot allocate matching reconstruction textures";
        submissionFailed_ = true;
        return false;
    }
    std::memcpy(cbMapped_ + static_cast<size_t>(fi) * kCbStride, &c, sizeof(c));
    if (!directRtv_ && cachedOut_[fi] != workOut_.Get()) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavd{};
        uavd.Format = outputFormat_;
        uavd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(workOut_.Get(), nullptr, &uavd, uavCpu);
        cachedOut_[fi] = workOut_.Get();
    }

    uint32_t ps = 0;
    const bool doProbe = runLumaProbe && probePso_ && probeBuf_;
    if (doProbe) {
        ps = probeSlot_;
        if (!probePending_[ps]) {
            const uint32_t pConsts[4] = {srcW, srcH, 64u, 36u};
            std::memcpy(probeCbMapped_ + static_cast<size_t>(ps) * kCbStride, pConsts, sizeof(pConsts));
            D3D12_CPU_DESCRIPTOR_HANDLE pUavCpu = uavCpu;
            pUavCpu.ptr += descStride_;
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

    if (FAILED(allocs_[fi]->Reset()) ||
        FAILED(cmd_->Reset(allocs_[fi].Get(), directRtv_ ? gfxPso_.Get() : pso_.Get()))) {
        return false;
    }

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
    srvGpu.ptr += static_cast<SIZE_T>(fi * page) * descStride_;
    const D3D12_GPU_VIRTUAL_ADDRESS cbAddr = cb_->GetGPUVirtualAddress() + static_cast<size_t>(fi) * kCbStride;

    const bool profile = cfg.profileGpu && frequency_ && !timerFence_[fi];
    recordAux(fi,src,c,updateHistory,directRtv_ ? gfxPso_.Get() : pso_.Get(),profile);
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
        uavGpu.ptr += 5u * descStride_;
        cmd_->SetComputeRootDescriptorTable(1, srvGpu);
        cmd_->SetComputeRootDescriptorTable(2, uavGpu);
        cmd_->Dispatch((scW_ + 7u) / 8u, (scH_ + 7u) / 8u, 1);
    }

    if (profile) stamp(fi,3);
    const bool submitProbe = doProbe && (!probePending_[ps]);
    if (doProbe && !submitProbe) ++droppedProbes_;
    if (submitProbe) {
        D3D12_GPU_DESCRIPTOR_HANDLE pSrvGpu = srvGpu;
        D3D12_GPU_DESCRIPTOR_HANDLE pUavGpu = pSrvGpu;
        pUavGpu.ptr += 6u * descStride_;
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

    if (profile) {
        stamp(fi,4);
        cmd_->ResolveQueryData(queries_.Get(),D3D12_QUERY_TYPE_TIMESTAMP,fi*5,5,timestamps_.Get(),fi*40);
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

    if (updateHistory) copyHistory(src, targetSrcState);
    if (srcState != targetSrcState) {
        auto b = transition(src, targetSrcState, srcState);
        cmd_->ResourceBarrier(1, &b);
    }

    if (FAILED(cmd_->Close())) {
        return false;
    }
    ID3D12CommandList* lists[] = {cmd_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    if (updateHistory) {
        historySlot_ = (historySlot_ + 1u) % 3u;
        historyCount_ = std::min(3u, historyCount_ + 1);
    }
    if (updateHistory) historyTime_ = captureTimeSec;
    if (FAILED(swapchain_->Present(0, allowTearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0u))) {
        lastError_ = "DXGI Present failed";
        submissionFailed_ = true;
    }
    hasPresentCredit_ = false;
    frameFence_[fi] = ++fenceValue_;
    if (FAILED(queue_->Signal(fence_.Get(), frameFence_[fi]))) {
        lastError_ = "D3D12 submission fence signal failed";
        submissionFailed_ = true;
        return true; // Commands were submitted. The capture slot still needs a retirement fence.
    }
    if (profile) timerFence_[fi] = frameFence_[fi];
    if (submitProbe) {
        probeFence_[ps] = frameFence_[fi];
        probeTime_[ps] = captureTimeSec;
        probePending_[ps] = true;
        probeDiscarded_[ps] = false;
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
    for (unsigned attempt = 0; attempt < kFrames; ++attempt) {
        const unsigned i = oldestProbe(probeFence_, probePending_);
        if (probePending_[i] && completed >= probeFence_[i]) {
            if (probeDiscarded_[i]) {
                probePending_[i] = false;
                probeDiscarded_[i] = false;
                continue;
            }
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

void RotOverlayDx12::discardPendingProbes()
{
    for (uint32_t i = 0; i < kFrames; ++i) {
        if (probePending_[i]) {
            probeDiscarded_[i] = true;
        }
    }
}

bool RotOverlayDx12::warmup(bool staticHud, uint32_t width, uint32_t height)
{
    if (!device_ || !queue_ || !cmd_ || !heap_ || !cbMapped_ || !probeCbMapped_) {
        return false;
    }
    waitGpu(2000);

    const uint32_t w = (width > 0) ? width : (scW_ > 0 ? scW_ : 64u);
    const uint32_t h = (height > 0) ? height : (scH_ > 0 ? scH_ : 64u);
    if (!directRtv_) {
        ensureWorkTexture(w, h);
    }

    if (staticHud && (!history_[0] || !history_[1] || !history_[2])) {
        D3D12_RESOURCE_DESC hd{};
        hd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        hd.Width = w;
        hd.Height = h;
        hd.DepthOrArraySize = 1;
        hd.MipLevels = 1;
        hd.Format = outputFormat_;
        hd.SampleDesc = {1, 0};
        const D3D12_HEAP_PROPERTIES dh{D3D12_HEAP_TYPE_DEFAULT};
        for (auto& img : history_) {
            img.Reset();
            device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &hd,
                                             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
                                             nullptr, IID_PPV_ARGS(&img));
        }
        historyCount_ = 0;
        historySlot_ = 0;
        historyTime_ = 0.0;
    }

    D3D12_HEAP_PROPERTIES dh{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = 64;
    td.Height = 64;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = outputFormat_;
    td.SampleDesc = {1, 0};
    ComPtr<ID3D12Resource> dummySrc;
    if (FAILED(device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &td,
                                                D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                IID_PPV_ARGS(&dummySrc)))) {
        return false;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = outputFormat_;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    for (uint32_t s = 0; s < 5; ++s) {
        D3D12_CPU_DESCRIPTOR_HANDLE dst = srvCpu;
        dst.ptr += static_cast<SIZE_T>(s) * descStride_;
        device_->CreateShaderResourceView(dummySrc.Get(), &srvd, dst);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = srvCpu;
    uavCpu.ptr += 5u * descStride_;
    if (workOut_) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavd{};
        uavd.Format = outputFormat_;
        uavd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(workOut_.Get(), nullptr, &uavd, uavCpu);
    }
    if (probeBuf_) {
        D3D12_CPU_DESCRIPTOR_HANDLE pUavCpu = uavCpu;
        pUavCpu.ptr += descStride_;
        D3D12_UNORDERED_ACCESS_VIEW_DESC pUavd{};
        pUavd.Format = DXGI_FORMAT_UNKNOWN;
        pUavd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        pUavd.Buffer.NumElements = 64u * 36u;
        pUavd.Buffer.StructureByteStride = sizeof(float);
        device_->CreateUnorderedAccessView(probeBuf_.Get(), nullptr, &pUavd, pUavCpu);
    }

    OverlaySettings warmCfg{};
    warmCfg.staticHud = staticHud;
    const auto c = buildConstants(w, h, AngleDelta{0.005, 0.005}, warmCfg, false);
    std::memcpy(cbMapped_, &c, sizeof(c));
    const uint32_t pConsts[4] = {64u, 64u, 64u, 36u};
    std::memcpy(probeCbMapped_, pConsts, sizeof(pConsts));

    if (FAILED(allocs_[0]->Reset()) ||
        FAILED(cmd_->Reset(allocs_[0].Get(), directRtv_ ? gfxPso_.Get() : pso_.Get()))) {
        return false;
    }

    const D3D12_RESOURCE_STATES srcSrvState = directRtv_
        ? (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto toSrv = transition(dummySrc.Get(), D3D12_RESOURCE_STATE_COMMON, srcSrvState);
    cmd_->ResourceBarrier(1, &toSrv);

    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    cmd_->SetDescriptorHeaps(1, heaps);
    const D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = heap_->GetGPUDescriptorHandleForHeapStart();

    if (directRtv_ && swapchain_ && rtvHeap_ && gfxPso_) {
        const UINT fi = swapchain_->GetCurrentBackBufferIndex();
        if (backbuffers_[fi]) {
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
            cmd_->SetGraphicsRootConstantBufferView(0, cb_->GetGPUVirtualAddress());
            cmd_->SetGraphicsRootDescriptorTable(1, srvGpu);
            cmd_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            cmd_->DrawInstanced(3, 1, 0, 0);
            auto toPres = transition(backbuffers_[fi].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
            cmd_->ResourceBarrier(1, &toPres);
        }
    } else if (pso_ && workOut_) {
        cmd_->SetComputeRootSignature(rootSig_.Get());
        cmd_->SetComputeRootConstantBufferView(0, cb_->GetGPUVirtualAddress());
        D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = srvGpu;
        uavGpu.ptr += 5u * descStride_;
        cmd_->SetComputeRootDescriptorTable(1, srvGpu);
        cmd_->SetComputeRootDescriptorTable(2, uavGpu);
        cmd_->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1);
    }

    if (probePso_ && probeBuf_) {
        D3D12_GPU_DESCRIPTOR_HANDLE pUavGpu = srvGpu;
        pUavGpu.ptr += 6u * descStride_;
        cmd_->SetComputeRootSignature(rootSig_.Get());
        cmd_->SetPipelineState(probePso_.Get());
        cmd_->SetComputeRootConstantBufferView(0, probeCb_->GetGPUVirtualAddress());
        cmd_->SetComputeRootDescriptorTable(1, srvGpu);
        cmd_->SetComputeRootDescriptorTable(2, pUavGpu);
        cmd_->Dispatch(8, 5, 1);
        auto toCopy = transition(probeBuf_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd_->ResourceBarrier(1, &toCopy);
        cmd_->CopyBufferRegion(probeReadback_[0].Get(), 0, probeBuf_.Get(), 0, 64ull * 36ull * sizeof(float));
        auto backUav = transition(probeBuf_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd_->ResourceBarrier(1, &backUav);
    }

    if (FAILED(cmd_->Close())) {
        return false;
    }
    ID3D12CommandList* lists[] = {cmd_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    const bool ok = waitGpu(2000);

    // Clear descriptor caches so the first live WGC frame binds the real source cleanly.
    for (uint32_t i = 0; i < kFrames; ++i) {
        cachedSrc_[i] = nullptr;
        cachedSrcFmt_[i] = DXGI_FORMAT_UNKNOWN;
        cachedOut_[i] = nullptr;
        cachedProbeUav_[i] = false;
        probePending_[i] = false;
        probeDiscarded_[i] = false;
        probeFence_[i] = 0;
    }
    probeSlot_ = 0;
    return ok;
}

bool RotOverlayDx12::latestPresentId(uint32_t& id) const
{
    return swapchain_ && SUCCEEDED(swapchain_->GetLastPresentCount(&id));
}

bool RotOverlayDx12::readDisplayTiming(uint32_t& id, double& timeSec) const
{
    DXGI_FRAME_STATISTICS stats{};
    if (!swapchain_ || FAILED(swapchain_->GetFrameStatistics(&stats)) ||
        stats.PresentRefreshCount != stats.SyncRefreshCount || stats.SyncQPCTime.QuadPart <= 0) {
        return false;
    }
    static const double qpcToSeconds = [] {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return frequency.QuadPart > 0 ? 1.0 / static_cast<double>(frequency.QuadPart) : 0.0;
    }();
    id = stats.PresentCount;
    timeSec = static_cast<double>(stats.SyncQPCTime.QuadPart) * qpcToSeconds;
    return qpcToSeconds > 0.0;
}

bool RotOverlayDx12::runOffscreenTest(uint32_t width, uint32_t height,
                                      const uint8_t* srcBgra,
                                      const AngleDelta& delta,
                                      const OverlaySettings& cfg,
                                      bool passthrough,
                                      uint8_t* outBgra,
                                      double* outGpuMs, bool useGraphics, double captureTimeSec)
{
    if (!device_ || !srcBgra || !outBgra || width == 0 || height == 0) {
        return false;
    }
    waitGpu();
    if (useGraphics ? (!gfxPso_ || !rtvHeap_) : !ensureWorkTexture(width, height)) {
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

    ComPtr<ID3D12Resource> renderTarget;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    if (useGraphics) {
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &td,
                                                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                     IID_PPV_ARGS(&renderTarget)))) return false;
        rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
        device_->CreateRenderTargetView(renderTarget.Get(), nullptr, rtv);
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
    uavCpu.ptr += 5u * descStride_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(srcTex.Get(), &srvd, srvCpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavd{};
    uavd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    uavd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    if (!useGraphics) device_->CreateUnorderedAccessView(workOut_.Get(), nullptr, &uavd, uavCpu);

    auto c = buildConstants(width, height, delta, cfg, passthrough);
    const bool updateHistory = prepareHistory(srcTex.Get(), srvCpu, srvd, c, (cfg.staticHud || cfg.temporal()) && !passthrough, captureTimeSec);
    if (!prepareAux(cfg,c,updateHistory)) {
        lastError_ = "Cannot allocate matching reconstruction textures";
        submissionFailed_ = true;
        return false;
    }
    std::memcpy(cbMapped_, &c, sizeof(c));

    ComPtr<ID3D12QueryHeap> qh;
    ComPtr<ID3D12Resource> qrb;
    if (outGpuMs && !useGraphics) {
        D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
        device_->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qh));
        D3D12_RESOURCE_DESC qbd = bd;
        qbd.Width = 16;
        device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &qbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&qrb));
    }

    if (FAILED(allocs_[0]->Reset()) ||
        FAILED(cmd_->Reset(allocs_[0].Get(), useGraphics ? gfxPso_.Get() : pso_.Get()))) return false;

    D3D12_TEXTURE_COPY_LOCATION us{upBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    us.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, width, height, 1, pitch};
    D3D12_TEXTURE_COPY_LOCATION ud{srcTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    cmd_->CopyTextureRegion(&ud, 0, 0, 0, &us, nullptr);
    auto toSrv = transition(srcTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, useGraphics
        ? D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    cmd_->ResourceBarrier(1, &toSrv);

    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    cmd_->SetDescriptorHeaps(1, heaps);
    const auto srvGpu = heap_->GetGPUDescriptorHandleForHeapStart();
    recordAux(0,srcTex.Get(),c,updateHistory,useGraphics ? gfxPso_.Get() : pso_.Get(),false);
    if (useGraphics) {
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, LONG(width), LONG(height)};
        cmd_->RSSetViewports(1, &viewport);
        cmd_->RSSetScissorRects(1, &scissor);
        cmd_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cmd_->SetGraphicsRootSignature(gfxRootSig_.Get());
        cmd_->SetGraphicsRootConstantBufferView(0, cb_->GetGPUVirtualAddress());
        cmd_->SetGraphicsRootDescriptorTable(1, srvGpu);
        cmd_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmd_->DrawInstanced(3, 1, 0, 0);
    } else {
        cmd_->SetComputeRootSignature(rootSig_.Get());
        cmd_->SetComputeRootConstantBufferView(0, cb_->GetGPUVirtualAddress());
        D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = srvGpu;
        uavGpu.ptr += 5u * descStride_;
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
    }

    if (updateHistory) copyHistory(srcTex.Get(), useGraphics
        ? D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    auto* output = useGraphics ? renderTarget.Get() : workOut_.Get();
    const auto outputState = useGraphics ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    auto toCopy = transition(output, outputState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmd_->ResourceBarrier(1, &toCopy);
    D3D12_TEXTURE_COPY_LOCATION rs{output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    D3D12_TEXTURE_COPY_LOCATION rd{rdBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rd.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, width, height, 1, pitch};
    cmd_->CopyTextureRegion(&rd, 0, 0, 0, &rs, nullptr);
    if (!useGraphics) {
        auto restore = transition(output, D3D12_RESOURCE_STATE_COPY_SOURCE, outputState);
        cmd_->ResourceBarrier(1, &restore);
    }
    if (FAILED(cmd_->Close())) return false;

    ID3D12CommandList* lists[] = {cmd_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    if (updateHistory) {
        historySlot_ = (historySlot_ + 1u) % 3u;
        historyCount_ = std::min(3u, historyCount_ + 1);
        historyTime_ = captureTimeSec;
    }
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
        probeDiscarded_[i] = false;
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
        frameFence_[i] = 0;
        cachedSrc_[i] = nullptr;
        cachedSrcFmt_[i] = DXGI_FORMAT_UNKNOWN;
        cachedOut_[i] = nullptr;
        cachedProbeUav_[i] = false;
    }
    directRtv_ = false;
    for (auto& image : history_) image.Reset();
    for (auto& image : masks_) image.Reset();
    for (auto& image : pull_) image.Reset();
    for (auto& image : push_) image.Reset();
    for (auto& pass : auxPso_) pass.Reset();
    continuity_.Reset();
    queries_.Reset();
    timestamps_.Reset();
    timerFence_[0] = timerFence_[1] = frequency_ = droppedProbes_ = 0;
    depth_ = maskIndex_ = 0;
    auxValid_ = false;
    historyCount_ = historySlot_ = 0;
    historyTime_ = 0;
    probeSlot_ = 0;
    fenceValue_ = 0;
    cmd_.Reset();
    if (waitable_) {
        CloseHandle(waitable_);
        waitable_ = nullptr;
    }
    hasPresentCredit_ = false;
    submissionFailed_ = false;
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
