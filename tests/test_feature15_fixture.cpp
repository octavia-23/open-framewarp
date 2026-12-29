#ifndef WIN32_LEAN_AND_MEAN
#   define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#   define NOMINMAX
#endif

#include "open_reflex/latewarp_feature15.h"
#include "open_reflex/math.hpp"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace open_reflex;

namespace {

constexpr uint32_t kWidth = 320;
constexpr uint32_t kHeight = 180;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kNear = 0.1f;
constexpr float kFar = 100.0f;
constexpr float kFovY = 60.0f * (kPi / 180.0f);

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const char* expr, int line)
{
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "FAIL [line " << line << "]: " << expr << std::endl;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

bool contains(const char* s, const char* sub)
{
    return s != nullptr && sub != nullptr && std::strstr(s, sub) != nullptr;
}

float halfToFloat(uint16_t h)
{
    const uint32_t sign = (h >> 15) & 1u;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    uint32_t f = 0;
    if (exp == 0) {
        if (mant == 0) {
            f = sign << 31;
        } else {
            uint32_t m = mant;
            uint32_t e = 127 - 15 + 1;
            while ((m & 0x400u) == 0u) {
                m <<= 1;
                --e;
            }
            m &= 0x3FFu;
            f = (sign << 31) | (e << 23) | (m << 13);
        }
    } else if (exp == 31) {
        f = (sign << 31) | (0xFFu << 23) | (mant << 13);
    } else {
        f = (sign << 31) | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, sizeof(out));
    return out;
}

uint16_t floatToHalf(float value)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x7FFFFFu;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

Mat4 makePerspective(float fovYRad, float aspect, float nearZ, float farZ, bool reversedZ)
{
    const float f = 1.0f / std::tan(fovYRad * 0.5f);
    Mat4 p{};
    if (reversedZ) {
        p.m = {
            f / aspect, 0, 0, 0,
            0, f, 0, 0,
            0, 0, nearZ / (nearZ - farZ), 1,
            0, 0, (-nearZ * farZ) / (nearZ - farZ), 0
        };
    } else {
        p.m = {
            f / aspect, 0, 0, 0,
            0, f, 0, 0,
            0, 0, farZ / (farZ - nearZ), 1,
            0, 0, (-nearZ * farZ) / (farZ - nearZ), 0
        };
    }
    return p;
}

Mat4 makeView(float yawDeg, float pitchDeg, Vec3 pos)
{
    const float cy = std::cos(yawDeg * (kPi / 180.0f));
    const float sy = std::sin(yawDeg * (kPi / 180.0f));
    const float cp = std::cos(pitchDeg * (kPi / 180.0f));
    const float sp = std::sin(pitchDeg * (kPi / 180.0f));
    Mat4 rotY{};
    rotY.m = {cy, 0, sy, 0,  0, 1, 0, 0,  -sy, 0, cy, 0,  0, 0, 0, 1};
    Mat4 rotX{};
    rotX.m = {1, 0, 0, 0,  0, cp, sp, 0,  0, -sp, cp, 0,  0, 0, 0, 1};
    Mat4 trans{};
    trans.m[12] = -pos.x;
    trans.m[13] = -pos.y;
    trans.m[14] = -pos.z;
    return multiply(multiply(trans, rotY), rotX);
}

struct SceneSample {
    float r, g, b, depth;
};

SceneSample traceScene(Vec3 orig, Vec3 dir, const CameraState& cam, bool reversedZ)
{
    float bestT = kFar;
    SceneSample best{0.16f, 0.22f, 0.34f, reversedZ ? 0.0f : 1.0f};
    auto consider = [&](float t, float r, float g, float b) {
        if (t > kNear && t < bestT) {
            bestT = t;
            const Vec4 worldHit{orig.x + dir.x * t, orig.y + dir.y * t, orig.z + dir.z * t, 1.0f};
            const Vec4 clip = transform(transform(worldHit, cam.worldToView), cam.viewToClip);
            best = {r, g, b, std::clamp(clip.z / clip.w, 0.0f, 1.0f)};
        }
    };
    if (dir.y < -1e-5f) {
        const float t = (-2.0f - orig.y) / dir.y;
        const float hx = orig.x + dir.x * t;
        const float hz = orig.z + dir.z * t;
        const int checker = ((static_cast<int>(std::floor(hx * 0.9f)) + static_cast<int>(std::floor(hz * 0.9f))) & 1);
        const float shade = checker ? 0.78f : 0.24f;
        consider(t, shade, shade * 0.92f, shade * 0.85f);
    }
    if (dir.z > 1e-5f) {
        const float t = (12.0f - orig.z) / dir.z;
        const float hx = orig.x + dir.x * t;
        const float hy = orig.y + dir.y * t;
        const int grid = ((static_cast<int>(std::floor(hx * 0.8f)) + static_cast<int>(std::floor(hy * 0.8f))) & 1);
        consider(t, grid ? 0.82f : 0.25f, grid ? 0.50f : 0.35f, grid ? 0.28f : 0.60f);
    }
    return best;
}

void renderCamera(uint32_t w, uint32_t h, const CameraState& cam, Vec3 camPos, bool reversedZ,
                  std::vector<uint16_t>& outRgba16f, std::vector<float>& outDepth)
{
    outRgba16f.resize(static_cast<size_t>(w) * h * 4);
    outDepth.resize(static_cast<size_t>(w) * h);
    Mat4 invV{}, invP{};
    invert(cam.worldToView, invV);
    invert(cam.viewToClip, invP);
    const Mat4 invVP = multiply(invP, invV);
    for (uint32_t y = 0; y < h; ++y) {
        const float ndcY = 1.0f - ((static_cast<float>(y) + 0.5f) / static_cast<float>(h)) * 2.0f;
        for (uint32_t x = 0; x < w; ++x) {
            const float ndcX = ((static_cast<float>(x) + 0.5f) / static_cast<float>(w)) * 2.0f - 1.0f;
            const Vec4 farW = transform({ndcX, ndcY, 0.5f, 1.0f}, invVP);
            Vec3 dir{farW.x / farW.w - camPos.x, farW.y / farW.w - camPos.y, farW.z / farW.w - camPos.z};
            const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
            dir.x /= len; dir.y /= len; dir.z /= len;
            const SceneSample s = traceScene(camPos, dir, cam, reversedZ);
            const size_t idx = static_cast<size_t>(y) * w + x;
            outRgba16f[idx * 4 + 0] = floatToHalf(s.r);
            outRgba16f[idx * 4 + 1] = floatToHalf(s.g);
            outRgba16f[idx * 4 + 2] = floatToHalf(s.b);
            outRgba16f[idx * 4 + 3] = floatToHalf(1.0f);
            outDepth[idx] = s.depth;
        }
    }
}

double computeMae(uint32_t w, const std::vector<uint16_t>& a, const std::vector<uint16_t>& b,
                  uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1)
{
    double sum = 0.0;
    uint64_t count = 0;
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            for (int c = 0; c < 3; ++c) {
                sum += std::fabs(halfToFloat(a[idx + c]) - halfToFloat(b[idx + c])) * 255.0;
                ++count;
            }
        }
    }
    return count > 0 ? sum / static_cast<double>(count) : 0.0;
}

double computeMaeAgainstRgb(uint32_t w, const std::vector<uint16_t>& img,
                            float tr, float tg, float tb,
                            uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1)
{
    double sum = 0.0;
    uint64_t count = 0;
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            sum += std::fabs(halfToFloat(img[idx + 0]) - tr) * 255.0;
            sum += std::fabs(halfToFloat(img[idx + 1]) - tg) * 255.0;
            sum += std::fabs(halfToFloat(img[idx + 2]) - tb) * 255.0;
            count += 3;
        }
    }
    return count > 0 ? sum / static_cast<double>(count) : 0.0;
}

Mat4 jitterProjection(Mat4 proj, float jx, float jy)
{
    for (int row = 0; row < 4; ++row) {
        const float w = proj.at(row, 3);
        proj.at(row, 0) = std::fma(jx, w, proj.at(row, 0));
        proj.at(row, 1) = std::fma(jy, w, proj.at(row, 1));
    }
    return proj;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return b;
}

uint32_t align256(uint32_t v)
{
    return (v + 255u) & ~255u;
}

void writeMatrixBuffer(ID3D12Resource* buf, const WarpMatrixBuffer& mb)
{
    void* p = nullptr;
    D3D12_RANGE none{0, 0};
    CHECK(SUCCEEDED(buf->Map(0, &none, &p)));
    std::memcpy(p, &mb, sizeof(mb));
    buf->Unmap(0, nullptr);
}

struct GpuTexUpload {
    ComPtr<ID3D12Resource> tex;
    ComPtr<ID3D12Resource> upload;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t rowPitch = 0;
    uint32_t bytesPerPixel = 0;
};

} // namespace

int main(int argc, char** argv)
{
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        std::cout << "SKIP: CreateDXGIFactory1 failed." << std::endl;
        return 77;
    }

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    DXGI_ADAPTER_DESC1 ad{};
    const auto preference = argc > 1 && std::string(argv[1]) == "igpu"
        ? DXGI_GPU_PREFERENCE_MINIMUM_POWER : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
    for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, preference, IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND; ++i) {
        adapter->GetDesc1(&ad);
        if (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
            adapter.Reset();
            continue;
        }
        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
            break;
        }
        adapter.Reset();
    }
    if (!device) {
        std::cout << "SKIP: No D3D12 hardware adapter found." << std::endl;
        return 77;
    }

    std::wcout << L"=== Open Reflex Feature 15 Clean-Room Fixture (" << kWidth << L"x" << kHeight << L") ===" << std::endl;
    std::wcout << L"GPU: " << ad.Description << std::endl;

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
    CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd))));
    CHECK(SUCCEEDED(cmd->Close()));

    ComPtr<ID3D12Fence> fence;
    UINT64 fenceVal = 0;
    CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(fenceEvt != nullptr);

    auto waitGpu = [&]() {
        const UINT64 v = ++fenceVal;
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), v)));
        if (fence->GetCompletedValue() < v) {
            CHECK(SUCCEEDED(fence->SetEventOnCompletion(v, fenceEvt)));
            WaitForSingleObject(fenceEvt, INFINITE);
        }
    };

    auto makeTex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initState) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        rd.Flags = flags;
        ComPtr<ID3D12Resource> r;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, initState, nullptr, IID_PPV_ARGS(&r))));
        return r;
    };

    auto makeBuf = [&](UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heap;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = size;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> r;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r))));
        return r;
    };

    auto makeUploadTex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, uint32_t bpp) {
        GpuTexUpload t{};
        t.width = w;
        t.height = h;
        t.bytesPerPixel = bpp;
        t.rowPitch = align256(w * bpp);
        t.tex = makeTex(w, h, fmt, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        t.upload = makeBuf(static_cast<UINT64>(t.rowPitch) * h, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        return t;
    };

    auto uploadTexture = [&](const GpuTexUpload& t, const void* src) {
        uint8_t* dst = nullptr;
        D3D12_RANGE none{0, 0};
        CHECK(SUCCEEDED(t.upload->Map(0, &none, reinterpret_cast<void**>(&dst))));
        const uint32_t srcStride = t.width * t.bytesPerPixel;
        const auto* srcBytes = static_cast<const uint8_t*>(src);
        for (uint32_t y = 0; y < t.height; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * t.rowPitch, srcBytes + static_cast<size_t>(y) * srcStride, srcStride);
        }
        t.upload->Unmap(0, nullptr);

        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        D3D12_RESOURCE_BARRIER pre = transition(t.tex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->ResourceBarrier(1, &pre);
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = t.tex.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = t.upload.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint.Footprint.Format = t.tex->GetDesc().Format;
        srcLoc.PlacedFootprint.Footprint.Width = t.width;
        srcLoc.PlacedFootprint.Footprint.Height = t.height;
        srcLoc.PlacedFootprint.Footprint.Depth = 1;
        srcLoc.PlacedFootprint.Footprint.RowPitch = t.rowPitch;
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        D3D12_RESOURCE_BARRIER post = transition(t.tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1, &post);
        CHECK(SUCCEEDED(cmd->Close()));
        ID3D12CommandList* lists[] = {cmd.Get()};
        queue->ExecuteCommandLists(1, lists);
        waitGpu();
    };

    const uint32_t outRowPitch = align256(kWidth * 8);
    auto outTex = makeTex(kWidth, kHeight, DXGI_FORMAT_R16G16B16A16_FLOAT,
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto readback = makeBuf(static_cast<UINT64>(outRowPitch) * kHeight, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    auto readbackRgba16f = [&](ID3D12Resource* tex, uint32_t w, uint32_t h, uint32_t rowPitch, std::vector<uint16_t>& out) {
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        D3D12_RESOURCE_BARRIER pre = transition(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->ResourceBarrier(1, &pre);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = tex;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = readback.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint.Footprint.Format = tex->GetDesc().Format;
        dstLoc.PlacedFootprint.Footprint.Width = w;
        dstLoc.PlacedFootprint.Footprint.Height = h;
        dstLoc.PlacedFootprint.Footprint.Depth = 1;
        dstLoc.PlacedFootprint.Footprint.RowPitch = rowPitch;
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        D3D12_RESOURCE_BARRIER post = transition(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->ResourceBarrier(1, &post);
        CHECK(SUCCEEDED(cmd->Close()));
        ID3D12CommandList* lists[] = {cmd.Get()};
        queue->ExecuteCommandLists(1, lists);
        waitGpu();

        out.resize(static_cast<size_t>(w) * h * 4);
        uint8_t* src = nullptr;
        D3D12_RANGE range{0, static_cast<SIZE_T>(rowPitch) * h};
        CHECK(SUCCEEDED(readback->Map(0, &range, reinterpret_cast<void**>(&src))));
        const uint32_t rowBytes = w * 8;
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(reinterpret_cast<uint8_t*>(out.data()) + static_cast<size_t>(y) * rowBytes,
                        src + static_cast<size_t>(y) * rowPitch, rowBytes);
        }
        D3D12_RANGE written{0, 0};
        readback->Unmap(0, &written);
    };

    // -------------------------------------------------------------------------
    // 1. QueryCaps validation
    // -------------------------------------------------------------------------
    CHECK(OpenReflex_Feature15_GetVersion() == OPEN_REFLEX_FEATURE15_ABI_VERSION);
    {
        OpenReflexFeature15Caps caps{};
        caps.structSize = sizeof(caps);
        caps.version = OPEN_REFLEX_FEATURE15_ABI_VERSION;
        CHECK(OpenReflex_Feature15_QueryCaps(nullptr, &caps) == ORFX_F15_ERR_INVALID_ARG);
        CHECK(std::strlen(OpenReflex_Feature15_GetLastError(nullptr)) > 0);
        CHECK(OpenReflex_Feature15_QueryCaps(device.Get(), nullptr) == ORFX_F15_ERR_INVALID_ARG);

        OpenReflexFeature15Caps badCaps{};
        badCaps.structSize = sizeof(badCaps) - 4;
        badCaps.version = OPEN_REFLEX_FEATURE15_ABI_VERSION;
        CHECK(OpenReflex_Feature15_QueryCaps(device.Get(), &badCaps) == ORFX_F15_ERR_STRUCT_MISMATCH);
        badCaps.structSize = sizeof(badCaps);
        badCaps.version = 999u;
        CHECK(OpenReflex_Feature15_QueryCaps(device.Get(), &badCaps) == ORFX_F15_ERR_STRUCT_MISMATCH);

        CHECK(OpenReflex_Feature15_QueryCaps(device.Get(), &caps) == ORFX_F15_OK);
        CHECK(caps.supported == 1u);
        CHECK(caps.providerAbiVersion >= 2u);
        CHECK(caps.feature15AbiVersion == OPEN_REFLEX_FEATURE15_ABI_VERSION);
        CHECK(caps.maxWidth == OPEN_REFLEX_FEATURE15_MAX_DIM);
        CHECK(caps.maxHeight == OPEN_REFLEX_FEATURE15_MAX_DIM);
        CHECK(caps.ringSize == OPEN_REFLEX_FEATURE15_RING_SIZE);
        CHECK(caps.highestShaderModel >= 0x60u);
        CHECK(caps.supportsScatter32Fallback == 1u);
        CHECK(caps.supportsScatter64 == ((caps.highestShaderModel >= 0x66u && caps.int64ShaderOps != 0u) ? 1u : 0u));
        CHECK((caps.supportedOutputFormats & ORFX_F15_FMT_RGBA16F) != 0u);
        CHECK(caps.supportsSubrectCrop == 1u);
        CHECK(caps.supportsJitterOffset == 1u);
        CHECK(caps.supportsSkipPrefillFlag == 1u);
        std::cout << "Caps: SM=0x" << std::hex << caps.highestShaderModel << std::dec
                  << " waveOps=" << caps.waveOps
                  << " int64=" << caps.int64ShaderOps
                  << " scatter64=" << caps.supportsScatter64
                  << " outFmts=0x" << std::hex << caps.supportedOutputFormats << std::dec
                  << " jitter=" << caps.supportsJitterOffset << std::endl;
    }

    // -------------------------------------------------------------------------
    // 2. Create / struct guards / Reset / resize recreate / Release
    // -------------------------------------------------------------------------
    CHECK(OpenReflex_Feature15_Reset(nullptr) == ORFX_F15_ERR_INVALID_ARG);
    OpenReflex_Feature15_Retire(nullptr, nullptr);
    OpenReflex_Feature15_Discard(nullptr, nullptr);
    OpenReflex_Feature15_Release(nullptr);
    {
        OpenReflexFeature15Handle h = nullptr;
        OpenReflexFeature15CreateDesc bad{};
        bad.structSize = sizeof(bad) - 4;
        bad.version = OPEN_REFLEX_FEATURE15_ABI_VERSION;
        bad.device = device.Get();
        bad.maxWidth = kWidth;
        bad.maxHeight = kHeight;
        CHECK(OpenReflex_Feature15_Create(&bad, &h) == ORFX_F15_ERR_STRUCT_MISMATCH);
        CHECK(h == nullptr);

        bad.structSize = sizeof(bad);
        bad.version = 42u;
        CHECK(OpenReflex_Feature15_Create(&bad, &h) == ORFX_F15_ERR_STRUCT_MISMATCH);

        bad.version = OPEN_REFLEX_FEATURE15_ABI_VERSION;
        bad.maxWidth = 0;
        CHECK(OpenReflex_Feature15_Create(&bad, &h) == ORFX_F15_ERR_INVALID_ARG);

        bad.maxWidth = OPEN_REFLEX_FEATURE15_MAX_DIM + 1;
        CHECK(OpenReflex_Feature15_Create(&bad, &h) == ORFX_F15_ERR_INVALID_ARG);

        bad.device = nullptr;
        bad.maxWidth = kWidth;
        CHECK(OpenReflex_Feature15_Create(&bad, &h) == ORFX_F15_ERR_INVALID_ARG);
        CHECK(std::strlen(OpenReflex_Feature15_GetLastError(nullptr)) > 0);
    }

    auto makeHandle = [&](uint32_t maxW, uint32_t maxH) {
        OpenReflexFeature15CreateDesc cd{};
        cd.structSize = sizeof(cd);
        cd.version = OPEN_REFLEX_FEATURE15_ABI_VERSION;
        cd.device = device.Get();
        cd.maxWidth = maxW;
        cd.maxHeight = maxH;
        OpenReflexFeature15Handle h = nullptr;
        CHECK(OpenReflex_Feature15_Create(&cd, &h) == ORFX_F15_OK);
        CHECK(h != nullptr);
        return h;
    };

    OpenReflexFeature15Handle handle = makeHandle(kWidth, kHeight);
    CHECK(OpenReflex_Feature15_Reset(handle) == ORFX_F15_OK);

    // Prepare scene textures (reversed-Z and standard-Z).
    const Vec3 posA{0.0f, 0.0f, 0.0f};
    const Mat4 viewA = makeView(0.0f, 0.0f, posA);
    const Mat4 viewB = makeView(4.0f, -1.5f, Vec3{0.08f, 0.0f, 0.0f});
    const float aspect = static_cast<float>(kWidth) / static_cast<float>(kHeight);
    const CameraState camARev{viewA, makePerspective(kFovY, aspect, kNear, kFar, true)};
    const CameraState camBRev{viewB, makePerspective(kFovY, aspect, kNear, kFar, true)};
    const CameraState camAStd{viewA, makePerspective(kFovY, aspect, kNear, kFar, false)};
    const CameraState camBStd{viewB, makePerspective(kFovY, aspect, kNear, kFar, false)};

    std::vector<uint16_t> hudlessARev, hudlessBRev, hudlessAStd, hudlessBStd;
    std::vector<float> depthARev, depthBRev, depthAStd, depthBStd;
    renderCamera(kWidth, kHeight, camARev, posA, true, hudlessARev, depthARev);
    renderCamera(kWidth, kHeight, camBRev, Vec3{0.08f, 0.0f, 0.0f}, true, hudlessBRev, depthBRev);
    renderCamera(kWidth, kHeight, camAStd, posA, false, hudlessAStd, depthAStd);
    renderCamera(kWidth, kHeight, camBStd, Vec3{0.08f, 0.0f, 0.0f}, false, hudlessBStd, depthBStd);

    auto texHudless = makeUploadTex(kWidth, kHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, 8);
    auto texDepth = makeUploadTex(kWidth, kHeight, DXGI_FORMAT_R32_FLOAT, 4);
    auto texBackbuffer = makeUploadTex(kWidth, kHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, 8);
    auto texUi = makeUploadTex(kWidth, kHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, 8);
    auto texMask = makeUploadTex(kWidth, kHeight, DXGI_FORMAT_R32_FLOAT, 4);
    auto texBigHudless = makeUploadTex(kWidth + 32, kHeight + 32, DXGI_FORMAT_R16G16B16A16_FLOAT, 8);

    uploadTexture(texHudless, hudlessARev.data());
    uploadTexture(texDepth, depthARev.data());

    auto matrixBuf = makeBuf(256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto smallMatrixBuf = makeBuf(64, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);

    auto makeBaseEval = [&]() {
        OpenReflexFeature15EvalDesc ed{};
        ed.structSize = sizeof(ed);
        ed.version = OPEN_REFLEX_FEATURE15_ABI_VERSION;
        ed.width = kWidth;
        ed.height = kHeight;
        ed.hudless = texHudless.tex.Get();
        ed.depth = texDepth.tex.Get();
        ed.output = outTex.Get();
        ed.targetWorldToView = camBRev.worldToView.m.data();
        ed.targetViewToClip = camBRev.viewToClip.m.data();
        ed.renderedWorldToView = camARev.worldToView.m.data();
        ed.renderedViewToClip = camARev.viewToClip.m.data();
        ed.depthInverted = 1u;
        ed.holeFillMode = OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT;
        ed.frameId = 1u;
        return ed;
    };

    auto runSingleEval = [&](const OpenReflexFeature15EvalDesc& ed, OpenReflexLatewarpToken* outTok,
                             std::vector<uint16_t>& outImg, const WarpMatrixBuffer* latePatch = nullptr) {
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, outTok) == ORFX_F15_OK);
        CHECK(outTok->valid != 0u);
        CHECK(SUCCEEDED(cmd->Close()));
        if (latePatch) {
            // Patch GPU matrixBuffer AFTER command recording, BEFORE ExecuteCommandLists (late-latch).
            writeMatrixBuffer(matrixBuf.Get(), *latePatch);
        }
        ID3D12CommandList* lists[] = {cmd.Get()};
        queue->ExecuteCommandLists(1, lists);
        waitGpu();
        OpenReflex_Feature15_Retire(handle, outTok);
        readbackRgba16f(outTex.Get(), kWidth, kHeight, outRowPitch, outImg);
    };

    // -------------------------------------------------------------------------
    // 3. GPU matrixBuffer late-latch vs 4-pointer CPU latch parity
    // -------------------------------------------------------------------------
    std::vector<uint16_t> cpuOut, gpuOut;
    {
        OpenReflexLatewarpToken tok{};
        OpenReflexFeature15EvalDesc ed = makeBaseEval();
        runSingleEval(ed, &tok, cpuOut);

        WarpMatrixBuffer identity{};
        identity.targetToRendered = Mat4::identity();
        identity.renderedToTarget = Mat4::identity();
        writeMatrixBuffer(matrixBuf.Get(), identity); // Stale identity at record time!

        WarpMatrixBuffer targetMb{};
        CHECK(buildWarpMatrices(camBRev, camARev, targetMb));

        ed.targetWorldToView = nullptr;
        ed.targetViewToClip = nullptr;
        ed.renderedWorldToView = nullptr;
        ed.renderedViewToClip = nullptr;
        ed.matrixBuffer = matrixBuf.Get();
        runSingleEval(ed, &tok, gpuOut, &targetMb);

        const double parityMae = computeMae(kWidth, cpuOut, gpuOut, 16, kWidth - 16, 16, kHeight - 16);
        const double unwarpedMae = computeMae(kWidth, gpuOut, hudlessARev, 16, kWidth - 16, 16, kHeight - 16);
        const double gtMae = computeMae(kWidth, gpuOut, hudlessBRev, 24, kWidth - 24, 24, kHeight - 24);
        std::cout << "Late-latch parity MAE=" << parityMae
                  << " | warped vs unwarped MAE=" << unwarpedMae
                  << " | warped vs GT MAE=" << gtMae << std::endl;
        CHECK(parityMae < 0.15);
        CHECK(unwarpedMae > 5.0);
        CHECK(gtMae < unwarpedMae);
    }

    // -------------------------------------------------------------------------
    // 4. Atlas addressing, bounds and struct/matrix guards
    // -------------------------------------------------------------------------
    {
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        OpenReflexLatewarpToken tok{};
        OpenReflexFeature15EvalDesc ed = makeBaseEval();

        // Wrong structSize / version
        ed.structSize = sizeof(ed) - 4;
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_STRUCT_MISMATCH);
        CHECK(std::strlen(OpenReflex_Feature15_GetLastError(handle)) > 0);
        ed.structSize = sizeof(ed);
        ed.version = 99u;
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_STRUCT_MISMATCH);
        ed.version = OPEN_REFLEX_FEATURE15_ABI_VERSION;

        // Negative origin
        ed.hudlessSubrect = {-1, 0, kWidth, kHeight};
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_INVALID_SUBRECT);
        CHECK(contains(OpenReflex_Feature15_GetLastError(handle), "non-negative"));

        ed.hudlessSubrect = {0, -2, kWidth, kHeight};
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_INVALID_SUBRECT);

        // Out of bounds
        ed.hudlessSubrect = {0, 0, kWidth + 1, kHeight};
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_INVALID_SUBRECT);
        ed.hudlessSubrect = {16, 0, kWidth, kHeight};
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_INVALID_SUBRECT);

        // Half-zero explicit subrect
        ed.hudlessSubrect = {0, 0, kWidth, 0};
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_INVALID_SUBRECT);

        // Non-zero subrect on null optional resource
        ed.hudlessSubrect = {};
        ed.backbufferSubrect = {0, 0, kWidth, kHeight};
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_INVALID_SUBRECT);
        ed.backbufferSubrect = {};

        // Valid cropped subrect.
        ed.hudlessSubrect = {0, 0, kWidth - 16, kHeight - 16};
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_OK);
        OpenReflex_Feature15_Discard(handle, &tok);

        // Non-zero origin in an oversized texture.
        ed.hudless = texBigHudless.tex.Get();
        ed.hudlessSubrect = {16, 16, kWidth, kHeight};
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_OK);
        OpenReflex_Feature15_Discard(handle, &tok);
        ed.hudless = texHudless.tex.Get();
        ed.hudlessSubrect = {0, 0, kWidth, kHeight}; // exact full extent -> accepted

        // Non-UAV resource passed as output
        ed.output = texBackbuffer.tex.Get();
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_INVALID_ARG);
        ed.output = outTex.Get();

        // Undersized matrixBuffer
        ed.matrixBuffer = smallMatrixBuf.Get();
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_INVALID_MATRIX);
        ed.matrixBuffer = nullptr;

        // Incomplete 4-matrix pointers
        ed.renderedViewToClip = nullptr;
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_INVALID_MATRIX);
        ed.renderedViewToClip = camARev.viewToClip.m.data();

        // Exact full-extent subrect succeeds
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_OK);
        OpenReflex_Feature15_Discard(handle, &tok);
        CHECK(SUCCEEDED(cmd->Close()));
    }

    // -------------------------------------------------------------------------
    // Independent color and depth origins must produce the same scatter as full textures.
    {
        constexpr unsigned stride = kWidth + 32;
        auto bigDepth = makeUploadTex(stride, kHeight + 32, DXGI_FORMAT_R32_FLOAT, 4);
        std::vector<uint16_t> color(stride * (kHeight + 32) * 4, floatToHalf(10.f));
        std::vector<float> depth(stride * (kHeight + 32), 1.f);
        for (unsigned y = 0; y < kHeight; ++y) {
            std::copy_n(hudlessARev.data() + y * kWidth * 4, kWidth * 4, color.data() + ((y + 11) * stride + 17) * 4);
            std::copy_n(depthARev.data() + y * kWidth, kWidth, depth.data() + (y + 5) * stride + 3);
        }
        uploadTexture(texBigHudless, color.data());
        uploadTexture(bigDepth, depth.data());
        auto ed = makeBaseEval();
        ed.hudless = texBigHudless.tex.Get();
        ed.depth = bigDepth.tex.Get();
        ed.hudlessSubrect = {17, 11, kWidth, kHeight};
        ed.depthSubrect = {3, 5, kWidth, kHeight};
        OpenReflexLatewarpToken tok{};
        std::vector<uint16_t> atlas, cropped;
        runSingleEval(ed, &tok, atlas);
        CHECK(atlas == cpuOut);
        // A smaller output writes only the requested region and remaps color locally.
        ed.isRenderedFrame = 1;
        ed.outputSubrect = {9, 13, kWidth / 2, kHeight / 2};
        ed.hudlessSubrect = {24, 16, kWidth / 2, kHeight / 2};
        runSingleEval(ed, &tok, cropped);
        size_t errors = 0;
        for (unsigned y = 0; y < kHeight; ++y) for (unsigned x = 0; x < kWidth; ++x) {
            const unsigned at = (y * kWidth + x) * 4;
            const bool inside = x >= 9 && x < 9 + kWidth/2 && y >= 13 && y < 13 + kHeight/2;
            const auto* expected = inside ? hudlessARev.data() + ((y - 8) * kWidth + x - 2) * 4 : atlas.data() + at;
            if (!std::equal(expected, expected + 4, cropped.data() + at)) ++errors;
        }
        std::cout << "Atlas output mismatches=" << errors << std::endl;
        CHECK(errors == 0);
    }

    // 5. depthInverted=0/1, isRenderedFrame=0/1, evalFlags, jitterX/Y
    // -------------------------------------------------------------------------
    {
        // Standard-Z (depthInverted=0)
        uploadTexture(texHudless, hudlessAStd.data());
        uploadTexture(texDepth, depthAStd.data());
        std::vector<uint16_t> stdOut;
        OpenReflexLatewarpToken tok{};
        OpenReflexFeature15EvalDesc ed = makeBaseEval();
        ed.targetWorldToView = camBStd.worldToView.m.data();
        ed.targetViewToClip = camBStd.viewToClip.m.data();
        ed.renderedWorldToView = camAStd.worldToView.m.data();
        ed.renderedViewToClip = camAStd.viewToClip.m.data();
        ed.depthInverted = 0u;
        runSingleEval(ed, &tok, stdOut);
        const double stdUnwarped = computeMae(kWidth, stdOut, hudlessAStd, 16, kWidth - 16, 16, kHeight - 16);
        const double stdGt = computeMae(kWidth, stdOut, hudlessBStd, 24, kWidth - 24, 24, kHeight - 24);
        CHECK(stdUnwarped > 5.0);
        CHECK(stdGt < stdUnwarped);

        // Restore reversed-Z for remaining tests
        uploadTexture(texHudless, hudlessARev.data());
        uploadTexture(texDepth, depthARev.data());

        // isRenderedFrame=1 => Passthrough (no warp) invariant even with non-identity matrices
        std::vector<uint16_t> passOut;
        ed = makeBaseEval();
        ed.isRenderedFrame = 1u;
        ed.targetWorldToView = nullptr;
        ed.targetViewToClip = nullptr;
        ed.renderedWorldToView = nullptr;
        ed.renderedViewToClip = nullptr;
        runSingleEval(ed, &tok, passOut);
        CHECK((tok.flags & 2u) != 0u); // isPassthrough bit
        const double passMae = computeMae(kWidth, passOut, hudlessARev, 0, kWidth, 0, kHeight);
        std::cout << "isRenderedFrame=1 passthrough MAE=" << passMae << std::endl;
        CHECK(passMae < 0.1);

        // isRenderedFrame=0 with valid matrices => warped
        std::vector<uint16_t> warpOut;
        ed = makeBaseEval();
        ed.isRenderedFrame = 0u;
        runSingleEval(ed, &tok, warpOut);
        CHECK((tok.flags & 2u) == 0u);
        CHECK(computeMae(kWidth, warpOut, hudlessARev, 16, kWidth - 16, 16, kHeight - 16) > 5.0);

        // evalFlags: bit 0 (SKIP_PREFILL) matches UnwarpedFallback exactly and differs from NeighborInpaint.
        std::vector<uint16_t> unwarpedRefOut, skipPrefillOut, inpaintOut;
        ed = makeBaseEval();
        ed.holeFillMode = OPEN_REFLEX_HOLE_FILL_UNWARPED;
        ed.evalFlags = ORFX_F15_EVAL_FLAG_NONE;
        runSingleEval(ed, &tok, unwarpedRefOut);

        ed = makeBaseEval();
        ed.holeFillMode = OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT;
        ed.evalFlags = ORFX_F15_EVAL_FLAG_SKIP_PREFILL;
        runSingleEval(ed, &tok, skipPrefillOut);

        ed = makeBaseEval();
        ed.holeFillMode = OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT;
        ed.evalFlags = ORFX_F15_EVAL_FLAG_NONE;
        runSingleEval(ed, &tok, inpaintOut);

        const double skipPrefillParityMae = computeMae(kWidth, skipPrefillOut, unwarpedRefOut, 0, kWidth, 0, kHeight);
        const double skipVsInpaintMae = computeMae(kWidth, skipPrefillOut, inpaintOut, 0, kWidth, 0, kHeight);
        std::cout << "evalFlags SKIP_PREFILL vs UNWARPED MAE=" << skipPrefillParityMae
                  << " | vs NeighborInpaint MAE=" << skipVsInpaintMae << std::endl;
        CHECK(skipPrefillParityMae < 0.001);
        CHECK(skipVsInpaintMae > 0.1);

        // Non-zero jitterX/Y via Feature 15 matches unjittered reference (MAE ~ 0).
        constexpr float kJitterX = 0.01875f;  // ~3 px shift at 320w
        constexpr float kJitterY = -0.02222f; // ~2 px shift at 180h
        const Mat4 jitteredRenderedProj = jitterProjection(camARev.viewToClip, kJitterX, kJitterY);
        std::vector<uint16_t> jitterCorrectedOut, jitterUncorrectedOut;
        ed = makeBaseEval();
        ed.renderedViewToClip = jitteredRenderedProj.m.data();
        ed.jitterX = kJitterX;
        ed.jitterY = kJitterY;
        runSingleEval(ed, &tok, jitterCorrectedOut);

        ed.jitterX = 0.0f;
        ed.jitterY = 0.0f;
        runSingleEval(ed, &tok, jitterUncorrectedOut);

        const double jitterParityMae = computeMae(kWidth, jitterCorrectedOut, cpuOut, 0, kWidth, 0, kHeight);
        const double jitterUncorrMae = computeMae(kWidth, jitterUncorrectedOut, cpuOut, 0, kWidth, 0, kHeight);
        std::cout << "jitter unjittered vs ref MAE=" << jitterParityMae
                  << " | uncorrected vs ref MAE=" << jitterUncorrMae << std::endl;
        CHECK(jitterParityMae < 0.05);
        CHECK(jitterUncorrMae > 2.0);

        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        ed = makeBaseEval();
        ed.evalFlags = (1u << 7);
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_UNSUPPORTED_OPTION);
        CHECK(contains(OpenReflex_Feature15_GetLastError(handle), "evalFlags"));

        // Non-finite jitter rejected (-1).
        ed = makeBaseEval();
        ed.jitterX = std::numeric_limits<float>::quiet_NaN();
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_INVALID_ARG);
        CHECK(contains(OpenReflex_Feature15_GetLastError(handle), "finite"));

        ed.jitterX = 0.0f;
        ed.jitterY = std::numeric_limits<float>::infinity();
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok) == ORFX_F15_ERR_INVALID_ARG);

        ed.jitterX = kJitterX;
        ed.jitterY = kJitterY;
        ed.targetWorldToView = nullptr;
        ed.targetViewToClip = nullptr;
        ed.renderedWorldToView = nullptr;
        ed.renderedViewToClip = nullptr;
        ed.matrixBuffer = matrixBuf.Get();
        CHECK(SUCCEEDED(cmd->Close()));
        WarpMatrixBuffer jittered{};
        CHECK(buildWarpMatrices(camBRev, {camARev.worldToView, jitteredRenderedProj}, jittered));
        writeMatrixBuffer(matrixBuf.Get(), WarpMatrixBuffer{});
        runSingleEval(ed, &tok, gpuOut, &jittered);
        const auto gpuMae = computeMae(kWidth, gpuOut, cpuOut, 0, kWidth, 0, kHeight);
        std::cout << "Feature15 GPU jitter MAE=" << gpuMae << std::endl;
        CHECK(gpuMae < 0.15);
    }

    // -------------------------------------------------------------------------
    // 5b. Direct provider ABI v2 + EvaluateFencedEx coexistence & targetJitter
    // -------------------------------------------------------------------------
    {
        CHECK(OpenReflex_Latewarp_GetVersion() == 2u);
        OpenReflexLatewarpCreateDesc pcd{device.Get(), kWidth, kHeight};
        OpenReflexLatewarpHandle prov = nullptr;
        CHECK(OpenReflex_Latewarp_Create(&pcd, &prov) == 0);
        CHECK(prov != nullptr);

        auto makeBaseV2 = [&]() {
            OpenReflexLatewarpEvalDesc v2{};
            v2.structSize = sizeof(v2);
            v2.width = kWidth;
            v2.height = kHeight;
            v2.hudless = texHudless.tex.Get();
            v2.depth = texDepth.tex.Get();
            v2.output = outTex.Get();
            v2.targetWorldToView = camBRev.worldToView.m.data();
            v2.targetViewToClip = camBRev.viewToClip.m.data();
            v2.renderedWorldToView = camARev.worldToView.m.data();
            v2.renderedViewToClip = camARev.viewToClip.m.data();
            v2.depthInverted = 1u;
            v2.holeFillMode = OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT;
            v2.frameId = 1u;
            return v2;
        };

        auto runV2 = [&](const OpenReflexLatewarpEvalDesc& v2, std::vector<uint16_t>& outImg) {
            OpenReflexLatewarpToken tok{};
            CHECK(SUCCEEDED(alloc->Reset()));
            CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
            CHECK(OpenReflex_Latewarp_EvaluateFenced(prov, cmd.Get(), &v2, &tok) == 0);
            CHECK(SUCCEEDED(cmd->Close()));
            ID3D12CommandList* lists[] = {cmd.Get()};
            queue->ExecuteCommandLists(1, lists);
            waitGpu();
            OpenReflex_Latewarp_Retire(prov, &tok);
            readbackRgba16f(outTex.Get(), kWidth, kHeight, outRowPitch, outImg);
        };

        auto runEx = [&](const OpenReflexLatewarpEvalDescEx& ex, std::vector<uint16_t>& outImg,
                         const WarpMatrixBuffer* late = nullptr) {
            OpenReflexLatewarpToken tok{};
            CHECK(SUCCEEDED(alloc->Reset()));
            CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
            CHECK(OpenReflex_Latewarp_EvaluateFencedEx(prov, cmd.Get(), &ex, &tok) == 0);
            CHECK(SUCCEEDED(cmd->Close()));
            if (late) writeMatrixBuffer(matrixBuf.Get(), *late);
            ID3D12CommandList* lists[] = {cmd.Get()};
            queue->ExecuteCommandLists(1, lists);
            waitGpu();
            OpenReflex_Latewarp_Retire(prov, &tok);
            readbackRgba16f(outTex.Get(), kWidth, kHeight, outRowPitch, outImg);
        };

        // Coexistence: legacy EvaluateFenced and EvaluateFencedEx match byte-for-byte.
        std::vector<uint16_t> v2Out, exOut, exBothJitterOut;
        runV2(makeBaseV2(), v2Out);

        OpenReflexLatewarpEvalDescEx ex{};
        ex.structSize = sizeof(ex);
        ex.version = OPEN_REFLEX_PROVIDER_EVAL_EX_VERSION;
        ex.base = makeBaseV2();
        runEx(ex, exOut);
        CHECK(computeMae(kWidth, v2Out, exOut, 0, kWidth, 0, kHeight) < 0.001);

        // Both renderedJitter and targetJitter unjittered simultaneously.
        constexpr float kRJx = 0.0125f, kRJy = -0.01667f;
        constexpr float kTJx = -0.01875f, kTJy = 0.02222f;
        const Mat4 rJProj = jitterProjection(camARev.viewToClip, kRJx, kRJy);
        const Mat4 tJProj = jitterProjection(camBRev.viewToClip, kTJx, kTJy);
        ex.base.renderedViewToClip = rJProj.m.data();
        ex.base.targetViewToClip = tJProj.m.data();
        ex.renderedJitterX = kRJx;
        ex.renderedJitterY = kRJy;
        ex.targetJitterX = kTJx;
        ex.targetJitterY = kTJy;
        runEx(ex, exBothJitterOut);
        const double bothJitterMae = computeMae(kWidth, v2Out, exBothJitterOut, 0, kWidth, 0, kHeight);
        std::cout << "EvaluateFencedEx dual-jitter vs v2 ref MAE=" << bothJitterMae << std::endl;
        CHECK(bothJitterMae < 0.05);

        WarpMatrixBuffer both{};
        CHECK(buildWarpMatrices({camBRev.worldToView, tJProj}, {camARev.worldToView, rJProj}, both));
        auto gpuEx = ex;
        gpuEx.base.matrixBuffer = matrixBuf.Get();
        writeMatrixBuffer(matrixBuf.Get(), WarpMatrixBuffer{});
        runEx(gpuEx, gpuOut, &both);
        const auto gpuDualMae = computeMae(kWidth, v2Out, gpuOut, 0, kWidth, 0, kHeight);
        std::cout << "GPU dual-jitter MAE=" << gpuDualMae << std::endl;
        CHECK(gpuDualMae < 0.15);

        // StructSize/version guard & subrect error codes directly on EvaluateFencedEx.
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        OpenReflexLatewarpToken tok{};
        OpenReflexLatewarpEvalDescEx badEx = ex;
        badEx.structSize -= 4;
        CHECK(OpenReflex_Latewarp_EvaluateFencedEx(prov, cmd.Get(), &badEx, &tok) == -2);
        CHECK(std::strlen(OpenReflex_Latewarp_GetLastError(prov)) > 0);
        badEx = ex;
        badEx.version = 99u;
        CHECK(OpenReflex_Latewarp_EvaluateFencedEx(prov, cmd.Get(), &badEx, &tok) == -2);
        badEx = ex;
        badEx.hudlessSubrect = {-1, 0, kWidth, kHeight};
        CHECK(OpenReflex_Latewarp_EvaluateFencedEx(prov, cmd.Get(), &badEx, &tok) == -7);
        badEx.hudlessSubrect = {0, 0, kWidth - 8, kHeight - 8};
        CHECK(OpenReflex_Latewarp_EvaluateFencedEx(prov, cmd.Get(), &badEx, &tok) == 0);
        OpenReflex_Latewarp_Discard(prov, &tok);
        CHECK(SUCCEEDED(cmd->Close()));

        OpenReflex_Latewarp_Destroy(prov);
    }

    // -------------------------------------------------------------------------
    // 6. SDR/HDR backbuffer + uiColorAlpha delta blend check
    // -------------------------------------------------------------------------
    {
        std::vector<uint16_t> hdrHudless = hudlessARev;
        std::vector<uint16_t> bb = hudlessARev;
        std::vector<uint16_t> ui(static_cast<size_t>(kWidth) * kHeight * 4, 0);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t idx = (static_cast<size_t>(y) * kWidth + x) * 4;
                if (x >= 16 && x < 72 && y >= 16 && y < 60) {
                    // Opaque UI badge locked in screen space.
                    ui[idx + 0] = floatToHalf(0.1f);
                    ui[idx + 1] = floatToHalf(0.9f);
                    ui[idx + 2] = floatToHalf(0.2f);
                    ui[idx + 3] = floatToHalf(1.0f);
                    bb[idx + 0] = floatToHalf(0.1f);
                    bb[idx + 1] = floatToHalf(0.9f);
                    bb[idx + 2] = floatToHalf(0.2f);
                } else if (x >= 120 && x < 200 && y >= 60 && y < 120) {
                    // Bright HDR region (> 1.0).
                    hdrHudless[idx + 0] = floatToHalf(2.5f);
                    hdrHudless[idx + 1] = floatToHalf(1.8f);
                    hdrHudless[idx + 2] = floatToHalf(0.4f);
                    bb[idx + 0] = floatToHalf(2.5f);
                    bb[idx + 1] = floatToHalf(1.8f);
                    bb[idx + 2] = floatToHalf(0.4f);
                }
            }
        }
        uploadTexture(texHudless, hdrHudless.data());
        uploadTexture(texBackbuffer, bb.data());
        uploadTexture(texUi, ui.data());

        std::vector<uint16_t> hdrOut, sdrOut, premulOut;
        OpenReflexLatewarpToken tok{};
        OpenReflexFeature15EvalDesc ed = makeBaseEval();
        ed.backbuffer = texBackbuffer.tex.Get();
        ed.uiColorAlpha = texUi.tex.Get();
        ed.hdrOutput = 1u;
        runSingleEval(ed, &tok, hdrOut);

        // A shifted atlas must preserve both the UI alpha and backbuffer delta.
        auto shifted = ed;
        constexpr unsigned stride = kWidth + 32;
        auto bigUi = makeUploadTex(stride, kHeight + 32, DXGI_FORMAT_R16G16B16A16_FLOAT, 8);
        std::vector<uint16_t> padded(stride * (kHeight + 32) * 4, floatToHalf(1.f));
        for (unsigned y = 0; y < kHeight; ++y) {
            std::copy_n(ui.data() + y * kWidth * 4, kWidth * 4, padded.data() + ((y + 23) * stride + 7) * 4);
        }
        uploadTexture(bigUi, padded.data());
        for (unsigned y = 0; y < kHeight; ++y) {
            std::copy_n(bb.data() + y * kWidth * 4, kWidth * 4, padded.data() + ((y + 3) * stride + 31) * 4);
        }
        uploadTexture(texBigHudless, padded.data());
        shifted.uiColorAlpha = bigUi.tex.Get();
        shifted.uiColorAlphaSubrect = {7, 23, kWidth, kHeight};
        shifted.backbuffer = texBigHudless.tex.Get();
        shifted.backbufferSubrect = {31, 3, kWidth, kHeight};
        std::vector<uint16_t> shiftedOut;
        runSingleEval(shifted, &tok, shiftedOut);
        CHECK(shiftedOut == hdrOut);

        ed.hdrOutput = 0u;
        runSingleEval(ed, &tok, sdrOut);

        ed.premultipliedUiAlpha = 1u;
        ed.hdrOutput = 1u;
        runSingleEval(ed, &tok, premulOut);

        const double uiMaeHdr = computeMaeAgainstRgb(kWidth, hdrOut, 0.1f, 0.9f, 0.2f, 20, 68, 20, 56);
        const double uiMaeSdr = computeMaeAgainstRgb(kWidth, sdrOut, 0.1f, 0.9f, 0.2f, 20, 68, 20, 56);
        const double uiMaePremul = computeMaeAgainstRgb(kWidth, premulOut, 0.1f, 0.9f, 0.2f, 20, 68, 20, 56);
        float maxHdr = 0.0f;
        float maxSdr = 0.0f;
        for (size_t i = 0; i < static_cast<size_t>(kWidth) * kHeight; ++i) {
            maxHdr = std::max(maxHdr, halfToFloat(hdrOut[i * 4 + 0]));
            maxSdr = std::max(maxSdr, halfToFloat(sdrOut[i * 4 + 0]));
        }
        std::cout << "UI lock MAE (HDR=" << uiMaeHdr << ", SDR=" << uiMaeSdr
                  << ", premul=" << uiMaePremul
                  << ") | maxR (HDR=" << maxHdr << ", SDR=" << maxSdr << ")" << std::endl;
        CHECK(uiMaeHdr < 0.5);
        CHECK(uiMaeSdr < 0.5);
        CHECK(uiMaePremul < 0.5);
        CHECK(maxHdr > 1.5f);
        CHECK(maxSdr <= 1.01f);

        uploadTexture(texHudless, hudlessARev.data());
    }

    // -------------------------------------------------------------------------
    // 7. noWarpMask lock invariant
    // -------------------------------------------------------------------------
    {
        std::vector<float> mask(static_cast<size_t>(kWidth) * kHeight, 0.0f);
        for (uint32_t y = 80; y < 140; ++y) {
            for (uint32_t x = 200; x < 280; ++x) {
                mask[static_cast<size_t>(y) * kWidth + x] = 1.0f;
            }
        }
        uploadTexture(texMask, mask.data());

        std::vector<uint16_t> maskedOut;
        OpenReflexLatewarpToken tok{};
        OpenReflexFeature15EvalDesc ed = makeBaseEval();
        ed.noWarpMask = texMask.tex.Get();
        runSingleEval(ed, &tok, maskedOut);

        constexpr unsigned stride = kWidth + 32;
        auto bigMask = makeUploadTex(stride, kHeight + 32, DXGI_FORMAT_R32_FLOAT, 4);
        std::vector<float> padded(stride * (kHeight + 32), 1.f);
        for (unsigned y = 0; y < kHeight; ++y) {
            std::copy_n(mask.data() + y * kWidth, kWidth, padded.data() + (y + 19) * stride + 13);
        }
        uploadTexture(bigMask, padded.data());
        ed.noWarpMask = bigMask.tex.Get();
        ed.noWarpMaskSubrect = {13, 19, kWidth, kHeight};
        std::vector<uint16_t> shiftedOut;
        runSingleEval(ed, &tok, shiftedOut);
        CHECK(shiftedOut == maskedOut);

        const double lockedMae = computeMae(kWidth, maskedOut, hudlessARev, 208, 272, 88, 132);
        const double freeMae = computeMae(kWidth, maskedOut, hudlessARev, 24, 140, 24, 100);
        std::cout << "noWarpMask locked MAE=" << lockedMae << " | unmasked MAE=" << freeMae << std::endl;
        CHECK(lockedMae < 0.5);
        CHECK(freeMae > 5.0);
    }

    // -------------------------------------------------------------------------
    // 8. 8-slot ring exhaustion (-6), unsubmitted Discard, and scatter recovery
    // -------------------------------------------------------------------------
    {
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        OpenReflexFeature15EvalDesc ed = makeBaseEval();
        OpenReflexLatewarpToken tokens[OPEN_REFLEX_FEATURE15_RING_SIZE] = {};
        for (uint32_t i = 0; i < OPEN_REFLEX_FEATURE15_RING_SIZE; ++i) {
            ed.frameId = i + 10u;
            CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tokens[i]) == ORFX_F15_OK);
            CHECK(tokens[i].valid != 0u);
        }
        OpenReflexLatewarpToken overflow{};
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &overflow) == ORFX_F15_ERR_RING_FULL);
        CHECK(overflow.valid == 0u);
        CHECK(std::strlen(OpenReflex_Feature15_GetLastError(handle)) > 0);

        // Discard 1 slot -> frees space for 1 new recording.
        OpenReflex_Feature15_Discard(handle, &tokens[0]);
        CHECK(OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &overflow) == ORFX_F15_OK);
        CHECK(overflow.valid != 0u);

        // Discard all remaining unsubmitted tokens, reset list, confirm clean subsequent warp.
        OpenReflex_Feature15_Discard(handle, &overflow);
        for (uint32_t i = 1; i < OPEN_REFLEX_FEATURE15_RING_SIZE; ++i) {
            OpenReflex_Feature15_Discard(handle, &tokens[i]);
        }
        CHECK(SUCCEEDED(cmd->Close()));

        std::vector<uint16_t> afterDiscardOut;
        OpenReflexLatewarpToken tok{};
        runSingleEval(ed, &tok, afterDiscardOut);
        CHECK(computeMae(kWidth, afterDiscardOut, cpuOut, 16, kWidth - 16, 16, kHeight - 16) < 0.25);
    }

    // -------------------------------------------------------------------------
    // 9. Multi-thread GetLastError isolation (shared handle + null handle)
    // -------------------------------------------------------------------------
    {
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::atomic<int> mismatches{0};

        auto worker = [&](int which) {
            ready.fetch_add(1);
            while (!go.load(std::memory_order_acquire)) {}
            for (int iter = 0; iter < 32; ++iter) {
                OpenReflexLatewarpToken tok{};
                OpenReflexFeature15EvalDesc ed = makeBaseEval();
                if (which == 0) {
                    ed.hudlessSubrect = {-3, 0, kWidth, kHeight};
                    const int32_t rc = OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok);
                    const char* err = OpenReflex_Feature15_GetLastError(handle);
                    if (rc != ORFX_F15_ERR_INVALID_SUBRECT || !contains(err, "non-negative")) {
                        mismatches.fetch_add(1);
                    }
                } else {
                    ed.evalFlags = (1u << 9);
                    const int32_t rc = OpenReflex_Feature15_EvaluateFenced(handle, cmd.Get(), &ed, &tok);
                    const char* err = OpenReflex_Feature15_GetLastError(handle);
                    if (rc != ORFX_F15_ERR_UNSUPPORTED_OPTION || !contains(err, "evalFlags")) {
                        mismatches.fetch_add(1);
                    }
                }
            }
        };

        std::thread t0(worker, 0);
        std::thread t1(worker, 1);
        while (ready.load() < 2) {}
        go.store(true, std::memory_order_release);
        t0.join();
        t1.join();
        CHECK(mismatches.load() == 0);
        CHECK(SUCCEEDED(cmd->Close()));

        // Null-handle GetLastError isolation
        std::atomic<int> nullMismatches{0};
        std::thread nt0([&]() {
            OpenReflexFeature15Caps c{};
            c.structSize = sizeof(c);
            c.version = OPEN_REFLEX_FEATURE15_ABI_VERSION;
            const int32_t rc = OpenReflex_Feature15_QueryCaps(nullptr, &c);
            if (rc != ORFX_F15_ERR_INVALID_ARG || !contains(OpenReflex_Feature15_GetLastError(nullptr), "QueryCaps")) {
                nullMismatches.fetch_add(1);
            }
        });
        std::thread nt1([&]() {
            OpenReflexFeature15Handle h = nullptr;
            const int32_t rc = OpenReflex_Feature15_Create(nullptr, &h);
            if (rc != ORFX_F15_ERR_INVALID_ARG || !contains(OpenReflex_Feature15_GetLastError(nullptr), "Create")) {
                nullMismatches.fetch_add(1);
            }
        });
        nt0.join();
        nt1.join();
        CHECK(nullMismatches.load() == 0);
    }

    // -------------------------------------------------------------------------
    // 10. Resize recreate (Release + new smaller handle at 160x90)
    // -------------------------------------------------------------------------
    OpenReflex_Feature15_Release(handle);
    handle = nullptr;
    {
        constexpr uint32_t kSmallW = 160;
        constexpr uint32_t kSmallH = 90;
        OpenReflexFeature15Handle resized = makeHandle(kSmallW, kSmallH);
        std::vector<uint16_t> smallColor;
        std::vector<float> smallDepth;
        renderCamera(kSmallW, kSmallH, camARev, posA, true, smallColor, smallDepth);
        auto tSmallColor = makeUploadTex(kSmallW, kSmallH, DXGI_FORMAT_R16G16B16A16_FLOAT, 8);
        auto tSmallDepth = makeUploadTex(kSmallW, kSmallH, DXGI_FORMAT_R32_FLOAT, 4);
        auto tSmallOut = makeTex(kSmallW, kSmallH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        uploadTexture(tSmallColor, smallColor.data());
        uploadTexture(tSmallDepth, smallDepth.data());

        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        OpenReflexFeature15EvalDesc ed{};
        ed.structSize = sizeof(ed);
        ed.version = OPEN_REFLEX_FEATURE15_ABI_VERSION;
        ed.width = kSmallW;
        ed.height = kSmallH;
        ed.hudless = tSmallColor.tex.Get();
        ed.depth = tSmallDepth.tex.Get();
        ed.output = tSmallOut.Get();
        ed.isRenderedFrame = 1u;
        OpenReflexLatewarpToken tok{};
        CHECK(OpenReflex_Feature15_EvaluateFenced(resized, cmd.Get(), &ed, &tok) == ORFX_F15_OK);
        CHECK(SUCCEEDED(cmd->Close()));
        ID3D12CommandList* lists[] = {cmd.Get()};
        queue->ExecuteCommandLists(1, lists);
        waitGpu();
        OpenReflex_Feature15_Retire(resized, &tok);
        OpenReflex_Feature15_Release(resized);
    }

    if (fenceEvt) CloseHandle(fenceEvt);
    std::cout << "Result: " << g_passed << " passed, " << g_failed << " failed." << std::endl;
    return g_failed == 0 ? 0 : 1;
}
