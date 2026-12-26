// Headless real-D3D12 GPU regression test for apps/reshade_addon/generic_depth_warp.hlsl.
// Verifies:
//   1. Background warps cleanly on both D32_FLOAT and dual-plane D24_UNORM_S8_UINT depth-plane SRVs.
//   2. Near-field foreground/weapon pixels stay locked on both Reverse-Z and Standard-Z.
//   3. Sharp depth cliffs prevent foreground color from bleeding onto background pixels.
//   4. NaN / out-of-range depth safely falls back to the unwarped destination pixel.
//   5. Conflicting/unknown polarity flags cleanly fall back to pure rotation.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const char* msg)
{
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::fprintf(stderr, "FAIL: %s\n", msg);
    }
}

struct WarpConstants {
    float row0[4];
    float row1[4];
    float row2[4];
    uint32_t width;
    uint32_t height;
    float invWidth;
    float invHeight;
    float tanHalfFovX;
    float tanHalfFovY;
    float overscan;
    float crosshairRadius;
    uint32_t flags;
    uint32_t hudBottomPx;
    float nearProtectDepth;
    float edgeDelta;
};
static_assert(sizeof(WarpConstants) == 96);

constexpr uint32_t kFlagDepthRevZ = 8u;
constexpr uint32_t kFlagDepthStdZ = 16u;

std::vector<uint8_t> readBinary(const std::string& path)
{
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};
    const auto sz = f.tellg();
    if (sz <= 0) return {};
    std::vector<uint8_t> data(static_cast<size_t>(sz));
    f.seekg(0, std::ios::beg);
    f.read(reinterpret_cast<char*>(data.data()), sz);
    return data;
}

D3D12_RESOURCE_BARRIER barrier(ID3D12Resource* res, D3D12_RESOURCE_STATES before,
                               D3D12_RESOURCE_STATES after,
                               UINT sub = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {res, sub, before, after};
    return b;
}

bool uploadAndRun(ID3D12Device* dev, ID3D12CommandQueue* queue,
                  ID3D12RootSignature* root, ID3D12PipelineState* pso,
                  uint32_t w, uint32_t h,
                  const std::vector<uint8_t>& colorRgba,
                  const std::vector<float>& depthFloats,
                  bool useD24S8,
                  const WarpConstants& cb,
                  std::vector<uint8_t>& outRgba)
{
    const UINT colorPitch = (w * 4u + 255u) & ~255u;
    const UINT depthRowBytes = w * 4u;
    const UINT depthPitch = (depthRowBytes + 255u) & ~255u;

    D3D12_HEAP_PROPERTIES defHeap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_HEAP_PROPERTIES upHeap{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_HEAP_PROPERTIES rdHeap{D3D12_HEAP_TYPE_READBACK};

    D3D12_RESOURCE_DESC colorDesc{};
    colorDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    colorDesc.Width = w;
    colorDesc.Height = h;
    colorDesc.DepthOrArraySize = 1;
    colorDesc.MipLevels = 1;
    colorDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    colorDesc.SampleDesc = {1, 0};

    D3D12_RESOURCE_DESC rtDesc = colorDesc;
    rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_RESOURCE_DESC depthDesc = colorDesc;
    // D3D12 forbids CopyTextureRegion from an upload buffer directly into a typeless
    // dual-plane D24S8 resource; upload to R32_TYPELESS/R32_FLOAT for D32 and use a
    // D24_UNORM_S8_UINT texture + ClearDepthStencilView or R24G8 copy-from-depth-tex.
    depthDesc.Format = useD24S8 ? DXGI_FORMAT_R24G8_TYPELESS : DXGI_FORMAT_R32_TYPELESS;
    if (useD24S8) depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    const DXGI_FORMAT depthSrvFmt = useD24S8 ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : DXGI_FORMAT_R32_FLOAT;
    const DXGI_FORMAT depthCopyFmt = DXGI_FORMAT_R32_FLOAT;

    ComPtr<ID3D12Resource> srcColor, dstColor, depthTex;
    if (FAILED(dev->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &colorDesc,
                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&srcColor))) ||
        FAILED(dev->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&dstColor))) ||
        FAILED(dev->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                                            useD24S8 ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, IID_PPV_ARGS(&depthTex)))) {
        return false;
    }

    // Upload buffers
    D3D12_RESOURCE_DESC upDesc{};
    upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    upDesc.Width = UINT64(colorPitch) * h;
    upDesc.Height = 1;
    upDesc.DepthOrArraySize = 1;
    upDesc.MipLevels = 1;
    upDesc.SampleDesc = {1, 0};
    upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    D3D12_RESOURCE_DESC depthUpDesc = upDesc;
    depthUpDesc.Width = UINT64(depthPitch) * h;

    ComPtr<ID3D12Resource> colorUp, depthUp, readback;
    if (FAILED(dev->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
                                            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&colorUp))) ||
        FAILED(dev->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &depthUpDesc,
                                            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&depthUp))) ||
        FAILED(dev->CreateCommittedResource(&rdHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)))) {
        return false;
    }

    uint8_t* ptr = nullptr;
    if (FAILED(colorUp->Map(0, nullptr, reinterpret_cast<void**>(&ptr)))) return false;
    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(ptr + size_t(y) * colorPitch, colorRgba.data() + size_t(y) * w * 4u, w * 4u);
    }
    colorUp->Unmap(0, nullptr);

    if (!useD24S8) {
        if (FAILED(depthUp->Map(0, nullptr, reinterpret_cast<void**>(&ptr)))) return false;
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(ptr + size_t(y) * depthPitch, depthFloats.data() + size_t(y) * w, w * sizeof(float));
        }
        depthUp->Unmap(0, nullptr);
    }

    // Descriptor heaps
    D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap, dsvHeap;
    if (FAILED(dev->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap))) ||
        FAILED(dev->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap))) ||
        (useD24S8 && FAILED(dev->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap))))) {
        return false;
    }

    // For dual-plane D24S8, also create a typeless non-DSV copy target and test plane-0
    // CopyTextureRegion exactly like addon_main.cpp does on real DX12 games.
    ComPtr<ID3D12Resource> depthCopyTex;
    if (useD24S8) {
        D3D12_RESOURCE_DESC copyDesc = colorDesc;
        copyDesc.Format = DXGI_FORMAT_R24G8_TYPELESS;
        if (FAILED(dev->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &copyDesc,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&depthCopyTex)))) {
            return false;
        }
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
        dsv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dev->CreateDepthStencilView(depthTex.Get(), &dsv, dsvHeap->GetCPUDescriptorHandleForHeapStart());
    }

    const UINT stride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto hSrv = srvHeap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateShaderResourceView(srcColor.Get(), nullptr, hSrv);
    hSrv.ptr += stride;
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = depthSrvFmt;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MipLevels = 1;
    srvDesc.Texture2D.PlaneSlice = 0;
    dev->CreateShaderResourceView(useD24S8 ? depthCopyTex.Get() : depthTex.Get(), &srvDesc, hSrv);
    hSrv.ptr += stride;
    dev->CreateShaderResourceView(srcColor.Get(), nullptr, hSrv);

    dev->CreateRenderTargetView(dstColor.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso, IID_PPV_ARGS(&cmd))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return false;
    }

    D3D12_TEXTURE_COPY_LOCATION cDst{srcColor.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    D3D12_TEXTURE_COPY_LOCATION cSrc{colorUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    cSrc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, colorPitch};
    cmd->CopyTextureRegion(&cDst, 0, 0, 0, &cSrc, nullptr);

    if (useD24S8) {
        // Populate background depth with ClearDepthStencilView, then punch the foreground
        // pillar rect using a second ClearDepthStencilView rect, and transition ONLY plane 0
        // to COPY_SOURCE while leaving plane 1 (stencil) untouched in DEPTH_WRITE.
        const auto dsvHandle = dsvHeap->GetCPUDescriptorHandleForHeapStart();
        const float farD = depthFloats[0];
        const float nearD = depthFloats[size_t(64) * w + 125];
        cmd->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, farD, 0, 0, nullptr);
        D3D12_RECT fgRect{110, 24, 140, 104};
        cmd->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, nearD, 0, 1, &fgRect);

        D3D12_RESOURCE_BARRIER toCopy = barrier(depthTex.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                D3D12_RESOURCE_STATE_COPY_SOURCE, 0);
        cmd->ResourceBarrier(1, &toCopy);
        D3D12_TEXTURE_COPY_LOCATION dDst{depthCopyTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION dSrc{depthTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cmd->CopyTextureRegion(&dDst, 0, 0, 0, &dSrc, nullptr);
        D3D12_RESOURCE_BARRIER toSrv[] = {
            barrier(srcColor.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            barrier(depthCopyTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, 0),
            barrier(depthTex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_READ, 0)
        };
        cmd->ResourceBarrier(3, toSrv);
    } else {
        D3D12_TEXTURE_COPY_LOCATION dDst{depthTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION dSrc{depthUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dSrc.PlacedFootprint.Footprint = {depthCopyFmt, w, h, 1, depthPitch};
        cmd->CopyTextureRegion(&dDst, 0, 0, 0, &dSrc, nullptr);
        D3D12_RESOURCE_BARRIER toSrv[] = {
            barrier(srcColor.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            barrier(depthTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
        };
        cmd->ResourceBarrier(2, toSrv);
    }

    ID3D12DescriptorHeap* heaps[] = {srvHeap.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetGraphicsRootSignature(root);
    cmd->SetGraphicsRoot32BitConstants(0, sizeof(cb) / sizeof(uint32_t), &cb, 0);
    cmd->SetGraphicsRootDescriptorTable(1, srvHeap->GetGPUDescriptorHandleForHeapStart());
    const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_VIEWPORT vp{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    cmd->RSSetViewports(1, &vp);
    cmd->RSSetScissorRects(1, &sc);
    cmd->DrawInstanced(3, 1, 0, 0);

    D3D12_RESOURCE_BARRIER toCopy = barrier(dstColor.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmd->ResourceBarrier(1, &toCopy);
    D3D12_TEXTURE_COPY_LOCATION rbDst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rbDst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, colorPitch};
    D3D12_TEXTURE_COPY_LOCATION rbSrc{dstColor.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    cmd->CopyTextureRegion(&rbDst, 0, 0, 0, &rbSrc, nullptr);
    if (FAILED(cmd->Close())) return false;

    ID3D12CommandList* lists[] = {cmd.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(queue->Signal(fence.Get(), 1))) return false;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) return false;
    fence->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 5000);
    CloseHandle(ev);

    if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(&ptr)))) return false;
    outRgba.resize(size_t(w) * h * 4u);
    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(outRgba.data() + size_t(y) * w * 4u, ptr + size_t(y) * colorPitch, w * 4u);
    }
    readback->Unmap(0, nullptr);
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    std::string dxilDir = ".";
#ifdef OPEN_REFLEX_OVERLAY_DXIL_DIR
    dxilDir = OPEN_REFLEX_OVERLAY_DXIL_DIR;
#endif
    if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
        dxilDir = argv[1];
    }

    const auto vs = readBinary(dxilDir + "/rot_warp_vs.dxil");
    const auto ps = readBinary(dxilDir + "/generic_depth_warp_ps.dxil");
    if (vs.empty() || ps.empty()) {
        std::fprintf(stderr, "Missing DXIL shaders in %s (need rot_warp_vs.dxil and generic_depth_warp_ps.dxil)\n",
                     dxilDir.c_str());
        return 1;
    }

    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 77;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> dev;
    for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                         IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) break;
    }
    if (!dev) return 77;

    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return 1;

    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, sizeof(WarpConstants) / sizeof(uint32_t)};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &range};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rootDesc{2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, nullptr)) ||
        FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root)))) {
        return 1;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.VS = {vs.data(), vs.size()};
    psoDesc.PS = {ps.data(), ps.size()};
    psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.RasterizerState.DepthClipEnable = TRUE;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    psoDesc.SampleDesc = {1, 0};
    if (FAILED(dev->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)))) return 1;

    constexpr uint32_t W = 256, H = 128;
    // Yaw right by 4 degrees so srcUv shifts right (+x) by ~14 px for background pixels.
    const float yaw = 4.0f * 3.14159265f / 180.0f;
    const float cy = std::cos(yaw), sy = std::sin(yaw);
    const float tanY = std::tan(35.0f * 3.14159265f / 180.0f);
    const float tanX = tanY * (float(W) / float(H));

    auto runCase = [&](bool revZ, bool useD24S8, const char* label) {
        std::vector<uint8_t> src(size_t(W) * H * 4u);
        std::vector<float> depth(size_t(W) * H);
        const float farD = revZ ? 0.1f : 0.9f;
        const float nearD = revZ ? 0.95f : 0.05f;
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const size_t i = size_t(y) * W + x;
                const bool fg = (x >= 110 && x < 140 && y >= 24 && y < 104);
                const bool bgStripe = (x >= 40 && x < 56);
                if (fg) {
                    // Bright red foreground pillar at near depth
                    src[i * 4 + 0] = 255;
                    src[i * 4 + 1] = 0;
                    src[i * 4 + 2] = 0;
                    src[i * 4 + 3] = 255;
                    depth[i] = nearD;
                } else if (bgStripe) {
                    // Green vertical stripe in background (shifts left on screen when yawing right)
                    src[i * 4 + 0] = 0;
                    src[i * 4 + 1] = 255;
                    src[i * 4 + 2] = 0;
                    src[i * 4 + 3] = 255;
                    depth[i] = farD;
                } else {
                    // Dark blue background
                    src[i * 4 + 0] = 0;
                    src[i * 4 + 1] = 0;
                    src[i * 4 + 2] = 128;
                    src[i * 4 + 3] = 255;
                    depth[i] = farD;
                }
            }
        }
        // Place a NaN pixel on D32_FLOAT only (D24_UNORM clamps to [0,1]).
        if (!useD24S8) {
            depth[size_t(64) * W + 20] = std::numeric_limits<float>::quiet_NaN();
            src[(size_t(64) * W + 20) * 4 + 0] = 200;
            src[(size_t(64) * W + 20) * 4 + 1] = 200;
            src[(size_t(64) * W + 20) * 4 + 2] = 0;
        }

        WarpConstants cb{};
        cb.row0[0] = cy; cb.row0[2] = -sy;
        cb.row1[1] = 1.0f;
        cb.row2[0] = sy; cb.row2[2] = cy;
        cb.width = W; cb.height = H;
        cb.invWidth = 1.0f / float(W); cb.invHeight = 1.0f / float(H);
        cb.tanHalfFovX = tanX; cb.tanHalfFovY = tanY;
        cb.overscan = 1.0f;
        cb.flags = revZ ? kFlagDepthRevZ : kFlagDepthStdZ;
        cb.nearProtectDepth = revZ ? 0.85f : 0.15f;
        cb.edgeDelta = 0.10f;

        std::vector<uint8_t> out;
        if (!uploadAndRun(dev.Get(), queue.Get(), root.Get(), pso.Get(), W, H, src, depth, useD24S8, cb, out)) {
            check(false, label);
            return;
        }
        check(true, label);

        // 1. Background stripe must warp left (x=36 samples around x~46, which is green).
        const size_t bgWarpIdx = (size_t(64) * W + 36) * 4u;
        check(out[bgWarpIdx + 1] > 200 && out[bgWarpIdx + 0] < 20, "background warped cleanly");

        // 2. Near-field foreground pillar center (x=125, y=64) must remain locked red.
        const size_t fgIdx = (size_t(64) * W + 125) * 4u;
        check(out[fgIdx + 0] > 240 && out[fgIdx + 2] < 20, "near-field foreground locked");

        // 3. Disocclusion guard: background just left of foreground pillar (x=104..109)
        //    must NOT bleed red from the foreground pillar.
        int maxRedBleed = 0;
        for (uint32_t x = 104; x < 110; ++x) {
            const size_t idx = (size_t(64) * W + x) * 4u;
            maxRedBleed = std::max(maxRedBleed, int(out[idx + 0]));
        }
        check(maxRedBleed == 0, "zero foreground bleed across sharp depth cliff");

        // 4. NaN depth pixel (D32F) must fall back to its yellow source color.
        if (!useD24S8) {
            const size_t nanIdx = (size_t(64) * W + 20) * 4u;
            check(out[nanIdx + 0] == 200 && out[nanIdx + 1] == 200 && out[nanIdx + 2] == 0,
                  "NaN depth safely falls back to destination");
        }
    };

    runCase(true, false, "RevZ D32_FLOAT");
    runCase(false, false, "StdZ D32_FLOAT");
    runCase(true, true, "RevZ D24_UNORM_S8_UINT plane 0");
    runCase(false, true, "StdZ D24_UNORM_S8_UINT plane 0");

    // 5. Unknown/conflicting polarity flags fall back cleanly to pure rotation.
    {
        std::vector<uint8_t> src(size_t(W) * H * 4u, 0);
        std::vector<float> depth(size_t(W) * H, 0.99f);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 40; x < 56; ++x) {
                const size_t i = (size_t(y) * W + x) * 4u;
                src[i + 1] = 255;
                src[i + 3] = 255;
            }
        }
        WarpConstants cb{};
        cb.row0[0] = cy; cb.row0[2] = -sy;
        cb.row1[1] = 1.0f;
        cb.row2[0] = sy; cb.row2[2] = cy;
        cb.width = W; cb.height = H;
        cb.invWidth = 1.0f / float(W); cb.invHeight = 1.0f / float(H);
        cb.tanHalfFovX = tanX; cb.tanHalfFovY = tanY;
        cb.overscan = 1.0f;
        cb.flags = 0u; // Neither RevZ nor StdZ set -> pure rotation fallback.
        std::vector<uint8_t> out;
        check(uploadAndRun(dev.Get(), queue.Get(), root.Get(), pso.Get(), W, H, src, depth, false, cb, out),
              "unknown polarity pure rotation fallback");
        const size_t idx = (size_t(64) * W + 36) * 4u;
        check(out[idx + 1] > 200, "unknown polarity still rotates color");
    }

    std::printf("test_reshade_depth_warp_gpu: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
