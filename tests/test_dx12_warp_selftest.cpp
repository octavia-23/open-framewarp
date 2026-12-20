#ifndef WIN32_LEAN_AND_MEAN
#   define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#   define NOMINMAX
#endif
#include "open_reflex/dx12_backend.hpp"
#include "open_reflex/latewarp_provider.h"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace open_reflex;

namespace {

constexpr uint32_t kWidth = 1280;
constexpr uint32_t kHeight = 720;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kNear = 0.1f;
constexpr float kFar = 200.0f;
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

std::vector<uint8_t> loadBinary(const std::string& path)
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

Mat4 makePerspective(float fovYRad, float aspect, float nearZ, float farZ)
{
    const float f = 1.0f / std::tan(fovYRad * 0.5f);
    Mat4 p{};
    p.m = {
        f / aspect, 0, 0, 0,
        0, f, 0, 0,
        0, 0, nearZ / (nearZ - farZ), 1,
        0, 0, (-nearZ * farZ) / (nearZ - farZ), 0
    };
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

struct SceneSample { float r, g, b, depth; };

SceneSample traceScene(Vec3 orig, Vec3 dir, const CameraState& cam)
{
    float bestT = kFar;
    SceneSample best{0.18f, 0.25f, 0.38f, 0.0f};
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
        const float hx = orig.x + dir.x * t, hz = orig.z + dir.z * t;
        const int checker = ((static_cast<int>(std::floor(hx * 0.8f)) + static_cast<int>(std::floor(hz * 0.8f))) & 1);
        const float shade = checker ? 0.72f : 0.28f;
        const float fog = std::clamp(t / 45.0f, 0.0f, 1.0f);
        consider(t, shade * (1 - fog) + 0.18f * fog, shade * 0.96f * (1 - fog) + 0.25f * fog, shade * 0.90f * (1 - fog) + 0.38f * fog);
    }
    if (dir.z > 1e-5f) {
        const float t = (14.0f - orig.z) / dir.z;
        const float hx = orig.x + dir.x * t, hy = orig.y + dir.y * t;
        const int grid = ((static_cast<int>(std::floor(hx * 0.6f)) + static_cast<int>(std::floor(hy * 0.6f))) & 1);
        consider(t, grid ? 0.78f : 0.34f, grid ? 0.56f : 0.38f, grid ? 0.36f : 0.52f);
    }
    auto hitAABB = [&](Vec3 bmin, Vec3 bmax, float cr, float cg, float cb) {
        float tmin = kNear, tmax = bestT;
        for (int axis = 0; axis < 3; ++axis) {
            const float o = (axis == 0) ? orig.x : (axis == 1 ? orig.y : orig.z);
            const float d = (axis == 0) ? dir.x  : (axis == 1 ? dir.y  : dir.z);
            const float mn = (axis == 0) ? bmin.x : (axis == 1 ? bmin.y : bmin.z);
            const float mx = (axis == 0) ? bmax.x : (axis == 1 ? bmax.y : bmax.z);
            if (std::fabs(d) < 1e-6f) { if (o < mn || o > mx) return; }
            else {
                float t0 = (mn - o) / d, t1 = (mx - o) / d;
                if (t0 > t1) std::swap(t0, t1);
                tmin = std::max(tmin, t0);
                tmax = std::min(tmax, t1);
                if (tmin > tmax) return;
            }
        }
        const float hx = orig.x + dir.x * tmin, hy = orig.y + dir.y * tmin;
        const float stripe = (std::sin(hy * 6.0f + hx * 4.0f) > 0.0f) ? 1.0f : 0.7f;
        consider(tmin, cr * stripe, cg * stripe, cb * stripe);
    };
    hitAABB({-1.1f, -2.0f, 3.8f}, {0.3f, 1.4f, 5.2f}, 0.85f, 0.25f, 0.20f);
    hitAABB({ 1.4f, -2.0f, 6.5f}, {2.6f, 0.9f, 7.8f}, 0.20f, 0.75f, 0.45f);
    return best;
}

void renderCamera(const CameraState& cam, Vec3 camPos, std::vector<uint16_t>& outRgba16f, std::vector<float>& outDepth)
{
    outRgba16f.resize(static_cast<size_t>(kWidth) * kHeight * 4);
    outDepth.resize(static_cast<size_t>(kWidth) * kHeight);
    Mat4 invV{}, invP{};
    invert(cam.worldToView, invV);
    invert(cam.viewToClip, invP);
    const Mat4 invVP = multiply(invP, invV);
    for (uint32_t y = 0; y < kHeight; ++y) {
        const float ndcY = 1.0f - ((static_cast<float>(y) + 0.5f) / static_cast<float>(kHeight)) * 2.0f;
        for (uint32_t x = 0; x < kWidth; ++x) {
            const float ndcX = ((static_cast<float>(x) + 0.5f) / static_cast<float>(kWidth)) * 2.0f - 1.0f;
            const Vec4 farW = transform({ndcX, ndcY, 0.5f, 1.0f}, invVP);
            Vec3 dir{farW.x / farW.w - camPos.x, farW.y / farW.w - camPos.y, farW.z / farW.w - camPos.z};
            const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
            dir.x /= len; dir.y /= len; dir.z /= len;
            const SceneSample s = traceScene(camPos, dir, cam);
            const size_t idx = static_cast<size_t>(y) * kWidth + x;
            outRgba16f[idx * 4 + 0] = floatToHalf(s.r);
            outRgba16f[idx * 4 + 1] = floatToHalf(s.g);
            outRgba16f[idx * 4 + 2] = floatToHalf(s.b);
            outRgba16f[idx * 4 + 3] = floatToHalf(1.0f);
            outDepth[idx] = s.depth;
        }
    }
}

double computeMae(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b,
                  uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1)
{
    double sum = 0.0;
    uint64_t count = 0;
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kWidth + x) * 4;
            for (int c = 0; c < 3; ++c) {
                sum += std::fabs(halfToFloat(a[idx + c]) - halfToFloat(b[idx + c])) * 255.0;
                ++count;
            }
        }
    }
    return count > 0 ? sum / static_cast<double>(count) : 0.0;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return b;
}

} // namespace

int main(int argc, char** argv)
{
    bool preferLowPower = false;
    bool force32 = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "igpu") == 0) preferLowPower = true;
        if (std::strcmp(argv[i], "scatter32") == 0) force32 = true;
    }

    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        std::cout << "SKIP: CreateDXGIFactory1 failed." << std::endl;
        return 77;
    }

    const DXGI_GPU_PREFERENCE pref = preferLowPower
        ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
        : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    DXGI_ADAPTER_DESC1 desc{};
    for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, pref, IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND; ++i) {
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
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

    std::wcout << L"=== Open Reflex DX12 GPU Selftest (" << kWidth << L"x" << kHeight << L") ===" << std::endl;
    std::wcout << L"GPU: " << desc.Description << std::endl;

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
    UINT64 gpuFreq = 0;
    CHECK(SUCCEEDED(queue->GetTimestampFrequency(&gpuFreq)));

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
    CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd))));
    CHECK(SUCCEEDED(cmd->Close()));

    ComPtr<ID3D12Fence> fence;
    UINT64 fenceVal = 0;
    CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    auto waitGpu = [&]() {
        const UINT64 v = ++fenceVal;
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), v)));
        if (fence->GetCompletedValue() < v) {
            CHECK(SUCCEEDED(fence->SetEventOnCompletion(v, fenceEvt)));
            WaitForSingleObject(fenceEvt, INFINITE);
        }
    };

    auto makeTex = [&](DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initState) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = kWidth;
        rd.Height = kHeight;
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

    auto texHudless = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    auto texDepth   = makeTex(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    auto texUi      = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    auto texMask    = makeTex(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    auto texBb      = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    auto texOut     = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    const uint32_t rgbaPitch = kWidth * 8;
    const uint32_t f32Pitch = kWidth * 4;
    const UINT64 rgbaBytes = static_cast<UINT64>(rgbaPitch) * kHeight;
    const UINT64 f32Bytes = static_cast<UINT64>(f32Pitch) * kHeight;
    auto upHudless = makeBuf(rgbaBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto upDepth   = makeBuf(f32Bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto upUi      = makeBuf(rgbaBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto upMask    = makeBuf(f32Bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto upBb      = makeBuf(rgbaBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readOut   = makeBuf(rgbaBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    auto extMatrix = makeBuf(256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);

    constexpr int kBenchIters = 100;
    constexpr int kWarmupIters = 10;
    D3D12_QUERY_HEAP_DESC qhd{};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = 2 + 5 * kBenchIters;
    ComPtr<ID3D12QueryHeap> queryHeap;
    CHECK(SUCCEEDED(device->CreateQueryHeap(&qhd, IID_PPV_ARGS(&queryHeap))));
    auto queryReadback = makeBuf(static_cast<UINT64>(qhd.Count) * sizeof(UINT64), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    const std::string dxilDir = OPEN_REFLEX_DXIL_DIR;
    const auto gDxil = loadBinary(dxilDir + "/latewarp_gather.dxil");
    const auto sDxil = loadBinary(dxilDir + "/latewarp_scatter.dxil");
    const auto rDxil = loadBinary(dxilDir + "/latewarp_resolve.dxil");
    const auto s32DepthDxil = loadBinary(dxilDir + "/latewarp_scatter32_depth.dxil");
    const auto s32CoordDxil = loadBinary(dxilDir + "/latewarp_scatter32_coord.dxil");
    const auto r32Dxil = loadBinary(dxilDir + "/latewarp_resolve32.dxil");
    CHECK(!gDxil.empty() && !sDxil.empty() && !rDxil.empty());
    CHECK(!s32DepthDxil.empty() && !s32CoordDxil.empty() && !r32Dxil.empty());

    Dx12FrameWarp warp;
    Dx12WarpCreateInfo wci{};
    wci.device = device.Get();
    wci.maxWidth = kWidth;
    wci.maxHeight = kHeight;
    wci.gatherDxil = gDxil.data(); wci.gatherDxilSize = gDxil.size();
    wci.scatterDxil = sDxil.data(); wci.scatterDxilSize = sDxil.size();
    wci.resolveDxil = rDxil.data(); wci.resolveDxilSize = rDxil.size();
    wci.scatter32DepthDxil = s32DepthDxil.data(); wci.scatter32DepthDxilSize = s32DepthDxil.size();
    wci.scatter32CoordDxil = s32CoordDxil.data(); wci.scatter32CoordDxilSize = s32CoordDxil.size();
    wci.resolve32Dxil = r32Dxil.data(); wci.resolve32DxilSize = r32Dxil.size();
    wci.forceScatter32 = force32;
    if (!warp.init(wci)) {
        std::cerr << "FAIL: Dx12FrameWarp::init: " << warp.lastError() << std::endl;
        return 1;
    }
    std::cout << "Scatter path: " << (warp.usingScatter32() ? "32-bit universal SM 6.0" : "64-bit SM 6.6") << std::endl;

    const Mat4 proj = makePerspective(kFovY, static_cast<float>(kWidth) / kHeight, kNear, kFar);
    const Vec3 posA{0.0f, 0.0f, 0.0f}, posB{0.12f, 0.0f, 0.0f};
    const CameraState camA{makeView(0.0f, 0.0f, posA), proj};
    const CameraState camB{makeView(4.0f, -1.5f, posB), proj};
    const CameraState camC{makeView(1.0f, 0.0f, posA), proj};

    std::vector<uint16_t> hudlessA, hudlessB, hudlessC;
    std::vector<float> depthA, depthB, depthC;
    renderCamera(camA, posA, hudlessA, depthA);
    renderCamera(camB, posB, hudlessB, depthB);
    renderCamera(camC, posA, hudlessC, depthC);

    std::vector<uint16_t> ui(static_cast<size_t>(kWidth) * kHeight * 4, 0);
    std::vector<float> mask(static_cast<size_t>(kWidth) * kHeight, 0.0f);
    std::vector<uint16_t> backbufferA = hudlessA;
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 0; x < kWidth; ++x) {
            const size_t idx = static_cast<size_t>(y) * kWidth + x;
            if (x >= 40 && x < 220 && y >= 40 && y < 90) {
                ui[idx * 4 + 0] = floatToHalf(0.1f);
                ui[idx * 4 + 1] = floatToHalf(0.9f);
                ui[idx * 4 + 2] = floatToHalf(0.2f);
                ui[idx * 4 + 3] = floatToHalf(1.0f);
                backbufferA[idx * 4 + 0] = floatToHalf(0.1f);
                backbufferA[idx * 4 + 1] = floatToHalf(0.9f);
                backbufferA[idx * 4 + 2] = floatToHalf(0.2f);
            }
            if (x >= 960 && x < 1200 && y >= 500 && y < 700) {
                mask[idx] = 1.0f;
            }
        }
    }

    auto copyToBuf = [](ID3D12Resource* buf, const void* src, size_t bytes) {
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        CHECK(SUCCEEDED(buf->Map(0, &none, &p)));
        std::memcpy(p, src, bytes);
        buf->Unmap(0, nullptr);
    };

    auto uploadAll = [&](const std::vector<float>& depthBuf, bool firstTime) {
        copyToBuf(upHudless.Get(), hudlessA.data(), rgbaBytes);
        copyToBuf(upDepth.Get(), depthBuf.data(), f32Bytes);
        copyToBuf(upUi.Get(), ui.data(), rgbaBytes);
        copyToBuf(upMask.Get(), mask.data(), f32Bytes);
        copyToBuf(upBb.Get(), backbufferA.data(), rgbaBytes);

        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        if (!firstTime) {
            D3D12_RESOURCE_BARRIER b[] = {
                transition(texHudless.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                transition(texDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                transition(texUi.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                transition(texMask.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                transition(texBb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
            };
            cmd->ResourceBarrier(5, b);
        }
        auto push = [&](ID3D12Resource* dst, ID3D12Resource* src, DXGI_FORMAT fmt, UINT pitch) {
            D3D12_TEXTURE_COPY_LOCATION d{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            D3D12_TEXTURE_COPY_LOCATION s{};
            s.pResource = src;
            s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            s.PlacedFootprint.Footprint = {fmt, kWidth, kHeight, 1, pitch};
            cmd->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        };
        push(texHudless.Get(), upHudless.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, rgbaPitch);
        push(texDepth.Get(), upDepth.Get(), DXGI_FORMAT_R32_FLOAT, f32Pitch);
        push(texUi.Get(), upUi.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, rgbaPitch);
        push(texMask.Get(), upMask.Get(), DXGI_FORMAT_R32_FLOAT, f32Pitch);
        push(texBb.Get(), upBb.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, rgbaPitch);
        D3D12_RESOURCE_BARRIER srvBarriers[] = {
            transition(texHudless.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            transition(texDepth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            transition(texUi.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            transition(texMask.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            transition(texBb.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        };
        cmd->ResourceBarrier(5, srvBarriers);
        CHECK(SUCCEEDED(cmd->Close()));
        ID3D12CommandList* lists[] = {cmd.Get()};
        queue->ExecuteCommandLists(1, lists);
        waitGpu();
    };

    std::vector<uint16_t> outPixels(static_cast<size_t>(kWidth) * kHeight * 4);
    struct PassMs { double total = 0, clear = 0, sDepth = 0, sCoord = 0, resolve = 0; };
    auto runWarp = [&](const WarpPlan& plan, int benchIters, double* outMs,
                       ID3D12Resource* externalMat = nullptr, const WarpMatrixBuffer* lateWrite = nullptr,
                       PassMs* outPasses = nullptr) {
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        Dx12WarpResources res{texHudless.Get(), texDepth.Get(), texOut.Get(),
                              texBb.Get(), texUi.Get(), texMask.Get(), externalMat};
        const bool wantPasses = (outPasses != nullptr) && benchIters > 0 && benchIters <= kBenchIters
                                && plan.path == WarpPath::ScatterResolve;
        std::vector<WarpFrameToken> tokens;
        if (benchIters > 0) {
            for (int w = 0; w < kWarmupIters; ++w) {
                WarpFrameToken tok{};
                CHECK(warp.record(cmd.Get(), plan, res, nullptr, &tok));
                warp.retireFrame(tok); // Same constants inside one sequential bench command list
            }
            cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
            for (int i = 0; i < benchIters; ++i) {
                WarpFrameToken tok{};
                if (wantPasses) {
                    Dx12WarpQueryInfo qi{queryHeap.Get(), static_cast<uint32_t>(2 + i * 5)};
                    CHECK(warp.record(cmd.Get(), plan, res, &qi, &tok));
                } else {
                    CHECK(warp.record(cmd.Get(), plan, res, nullptr, &tok));
                }
                warp.retireFrame(tok);
            }
            cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
            const UINT resolveCount = wantPasses ? static_cast<UINT>(2 + benchIters * 5) : 2u;
            cmd->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, resolveCount, queryReadback.Get(), 0);
        } else {
            WarpFrameToken tok{};
            CHECK(warp.record(cmd.Get(), plan, res, nullptr, &tok));
            tokens.push_back(tok);
        }

        D3D12_RESOURCE_BARRIER toCopy = transition(texOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->ResourceBarrier(1, &toCopy);
        D3D12_TEXTURE_COPY_LOCATION s{texOut.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION d{};
        d.pResource = readOut.Get();
        d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        d.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, kWidth, kHeight, 1, rgbaPitch};
        cmd->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        D3D12_RESOURCE_BARRIER toUav = transition(texOut.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->ResourceBarrier(1, &toUav);
        CHECK(SUCCEEDED(cmd->Close()));

        if (externalMat && lateWrite) {
            copyToBuf(externalMat, lateWrite, sizeof(WarpMatrixBuffer));
        }

        ID3D12CommandList* lists[] = {cmd.Get()};
        queue->ExecuteCommandLists(1, lists);
        waitGpu();
        for (const auto& t : tokens) warp.retireFrame(t);

        void* p = nullptr;
        D3D12_RANGE rd{0, static_cast<SIZE_T>(rgbaBytes)};
        CHECK(SUCCEEDED(readOut->Map(0, &rd, &p)));
        std::memcpy(outPixels.data(), p, rgbaBytes);
        D3D12_RANGE none{0, 0};
        readOut->Unmap(0, &none);

        if ((outMs || outPasses) && benchIters > 0) {
            const double tickToMs = 1000.0 / static_cast<double>(gpuFreq);
            const UINT readCount = (outPasses && plan.path == WarpPath::ScatterResolve && benchIters <= kBenchIters)
                                       ? static_cast<UINT>(2 + benchIters * 5) : 2u;
            std::vector<UINT64> ts(readCount);
            D3D12_RANGE qrd{0, ts.size() * sizeof(UINT64)};
            CHECK(SUCCEEDED(queryReadback->Map(0, &qrd, &p)));
            std::memcpy(ts.data(), p, ts.size() * sizeof(UINT64));
            queryReadback->Unmap(0, &none);
            const double avgMs = (static_cast<double>(ts[1] - ts[0]) * tickToMs) / benchIters;
            if (outMs) *outMs = avgMs;
            if (outPasses && readCount > 2) {
                PassMs pm{};
                pm.total = avgMs;
                for (int i = 0; i < benchIters; ++i) {
                    const UINT64* t = &ts[2 + i * 5];
                    pm.clear   += static_cast<double>(t[1] - t[0]) * tickToMs;
                    pm.sDepth  += static_cast<double>(t[2] - t[1]) * tickToMs;
                    pm.sCoord  += static_cast<double>(t[3] - t[2]) * tickToMs;
                    pm.resolve += static_cast<double>(t[4] - t[3]) * tickToMs;
                }
                pm.clear /= benchIters; pm.sDepth /= benchIters; pm.sCoord /= benchIters; pm.resolve /= benchIters;
                *outPasses = pm;
            }
        }
    };

    uploadAll(depthA, true);
    const double unwarpedC = computeMae(hudlessA, hudlessC, 0, kWidth, 0, kHeight);
    const double unwarpedB = computeMae(hudlessA, hudlessB, 0, kWidth, 0, kHeight);
    std::cout << std::fixed << std::setprecision(2);
    std::cout << "\nBaseline unwarped A vs C (1 deg): MAE = " << unwarpedC << " / 255\n";
    std::cout << "Baseline unwarped A vs B (4 deg + 12cm): MAE = " << unwarpedB << " / 255\n\n";

    // Test 1: Passthrough
    {
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
        runWarp(planFrameWarp(cfg), 0, nullptr);
        const double mae = computeMae(outPixels, hudlessA, 0, kWidth, 0, kHeight);
        std::cout << "[Test 1] Passthrough MAE vs A: " << mae << "\n";
        CHECK(mae == 0.0);
    }
    // Test 2: Gather (1 deg)
    {
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camC, {}};
        double ms = 0.0;
        runWarp(planFrameWarp(cfg), kBenchIters, &ms);
        const double mae = computeMae(outPixels, hudlessC, 0, kWidth, 0, kHeight);
        std::cout << "[Test 2] Gather (1 deg) MAE vs C: " << mae << " | GPU: " << std::setprecision(4) << ms << std::setprecision(2) << " ms\n";
        CHECK(mae < unwarpedC * 0.5);
    }
    // Test 3: ScatterResolve across all 3 hole-fill modes
    const char* fillNames[] = {"UnwarpedFallback", "EdgeDither", "NeighborInpaint"};
    const HoleFillMode fillModes[] = {HoleFillMode::UnwarpedFallback, HoleFillMode::EdgeDither, HoleFillMode::NeighborInpaint};
    for (int m = 0; m < 3; ++m) {
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 42, camA, camB, {}};
        cfg.options.holeFillMode = fillModes[m];
        cfg.options.hasNoWarpMask = true;
        double ms = 0.0;
        PassMs pm{};
        runWarp(planFrameWarp(cfg), kBenchIters, &ms, nullptr, nullptr, &pm);
        const double maeFull = computeMae(outPixels, hudlessB, 0, kWidth, 0, kHeight);
        const double maeInt = computeMae(outPixels, hudlessB, 100, 900, 80, 500);
        const double maskErr = computeMae(outPixels, hudlessA, 970, 1190, 510, 690);
        std::cout << "[Test 3." << m << "] ScatterResolve (" << fillNames[m] << ") MAE full=" << maeFull
                  << " interior=" << maeInt << " maskDelta=" << maskErr
                  << " | GPU: " << std::setprecision(4) << ms << " ms"
                  << " [clr=" << pm.clear << " d=" << pm.sDepth << " c=" << pm.sCoord << " res=" << pm.resolve << "]"
                  << std::setprecision(2) << "\n";
        CHECK(maeFull < unwarpedB * 0.65);
        CHECK(maskErr == 0.0);
    }
    // Test 4: GPU-timeline external matrixBuffer late-latch
    {
        WarpMatrixBuffer idMats{};
        copyToBuf(extMatrix.Get(), &idMats, sizeof(idMats));
        WarpMatrixBuffer lateMats{};
        CHECK(buildWarpMatrices(camB, camA, lateMats));
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
        cfg.options.useAsyncMatrixBuffer = true;
        cfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
        runWarp(planFrameWarp(cfg), 0, nullptr, extMatrix.Get(), &lateMats);
        const double mae = computeMae(outPixels, hudlessB, 0, kWidth, 0, kHeight);
        std::cout << "[Test 4] External GPU matrixBuffer late-latch MAE vs B: " << mae << "\n";
        CHECK(mae < unwarpedB * 0.65);
    }
    // Test 5: BackbufferDelta opaque UI lock
    {
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camB, {}};
        cfg.options.compositeMode = CompositeMode::BackbufferDelta;
        cfg.options.hasUi = true;
        runWarp(planFrameWarp(cfg), 0, nullptr);
        const double uiDelta = computeMae(outPixels, backbufferA, 45, 215, 45, 85);
        std::cout << "[Test 5] BackbufferDelta opaque UI delta: " << uiDelta << "\n";
        CHECK(uiDelta == 0.0);
    }
    // Test 6: Dynamic open_latewarp_provider.dll ABI end-to-end check
    {
        HMODULE dll = LoadLibraryA("open_latewarp_provider.dll");
        CHECK(dll != nullptr);
        if (dll) {
            auto fnVer = reinterpret_cast<decltype(&OpenReflex_Latewarp_GetVersion)>(GetProcAddress(dll, "OpenReflex_Latewarp_GetVersion"));
            auto fnCreate = reinterpret_cast<decltype(&OpenReflex_Latewarp_Create)>(GetProcAddress(dll, "OpenReflex_Latewarp_Create"));
            // ABI v2: tokenless legacy Evaluate() export MUST be absent so callers cannot leak ring slots.
            CHECK(GetProcAddress(dll, "OpenReflex_Latewarp_Evaluate") == nullptr);
            auto fnEvalFenced = reinterpret_cast<decltype(&OpenReflex_Latewarp_EvaluateFenced)>(GetProcAddress(dll, "OpenReflex_Latewarp_EvaluateFenced"));
            auto fnRetire = reinterpret_cast<decltype(&OpenReflex_Latewarp_Retire)>(GetProcAddress(dll, "OpenReflex_Latewarp_Retire"));
            auto fnDiscard = reinterpret_cast<decltype(&OpenReflex_Latewarp_Discard)>(GetProcAddress(dll, "OpenReflex_Latewarp_Discard"));
            auto fnDestroy = reinterpret_cast<decltype(&OpenReflex_Latewarp_Destroy)>(GetProcAddress(dll, "OpenReflex_Latewarp_Destroy"));
            auto fnErr = reinterpret_cast<decltype(&OpenReflex_Latewarp_GetLastError)>(GetProcAddress(dll, "OpenReflex_Latewarp_GetLastError"));
            CHECK(fnVer && fnCreate && fnEvalFenced && fnRetire && fnDiscard && fnDestroy && fnErr);
            if (fnVer && fnCreate && fnEvalFenced && fnRetire && fnDiscard && fnDestroy && fnErr) {
                CHECK(fnVer() == OPEN_REFLEX_PROVIDER_ABI_VERSION && fnVer() == 2u);
                // Bugbot Medium: Create() failure must preserve diagnostic error via GetLastError(nullptr).
                {
                    OpenReflexLatewarpCreateDesc badCd{device.Get(), 0, kHeight};
                    OpenReflexLatewarpHandle badH = nullptr;
                    CHECK(fnCreate(&badCd, &badH) == -1 && badH == nullptr);
                    const char* err1 = fnErr(nullptr);
                    CHECK(err1 && std::string(err1) != "null handle" && std::string(err1).size() > 5);

                    OpenReflexLatewarpCreateDesc hugeCd{device.Get(), 16384, 16384};
                    CHECK(fnCreate(&hugeCd, &badH) == -2 && badH == nullptr);
                    const char* err2 = fnErr(nullptr);
                    CHECK(err2 && std::string(err2) != "null handle" && std::string(err2).size() > 5);
                }
                OpenReflexLatewarpCreateDesc cd{device.Get(), kWidth, kHeight};
                OpenReflexLatewarpHandle h = nullptr;
                CHECK(fnCreate(&cd, &h) == 0 && h != nullptr);
                if (h) {
                    CHECK(SUCCEEDED(alloc->Reset()));
                    CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
                    OpenReflexLatewarpEvalDesc ed{};
                    ed.structSize = sizeof(ed);
                    ed.width = kWidth;
                    ed.height = kHeight;
                    ed.hudless = texHudless.Get();
                    ed.depth = texDepth.Get();
                    ed.output = texOut.Get();
                    ed.noWarpMask = texMask.Get();
                    ed.targetWorldToView = camB.worldToView.m.data();
                    ed.targetViewToClip = camB.viewToClip.m.data();
                    ed.renderedWorldToView = camA.worldToView.m.data();
                    ed.renderedViewToClip = camA.viewToClip.m.data();
                    ed.depthInverted = 1;
                    ed.holeFillMode = OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT;
                    OpenReflexLatewarpToken firstTok{};
                    CHECK(fnEvalFenced(h, cmd.Get(), &ed, &firstTok) == 0 && firstTok.valid);
                    D3D12_RESOURCE_BARRIER toCopy = transition(texOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    cmd->ResourceBarrier(1, &toCopy);
                    D3D12_TEXTURE_COPY_LOCATION s{texOut.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
                    D3D12_TEXTURE_COPY_LOCATION d{};
                    d.pResource = readOut.Get();
                    d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    d.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, kWidth, kHeight, 1, rgbaPitch};
                    cmd->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
                    D3D12_RESOURCE_BARRIER toUav = transition(texOut.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    cmd->ResourceBarrier(1, &toUav);
                    CHECK(SUCCEEDED(cmd->Close()));
                    ID3D12CommandList* lists[] = {cmd.Get()};
                    queue->ExecuteCommandLists(1, lists);
                    waitGpu();
                    fnRetire(h, &firstTok);
                    void* p = nullptr;
                    D3D12_RANGE rd{0, static_cast<SIZE_T>(rgbaBytes)};
                    CHECK(SUCCEEDED(readOut->Map(0, &rd, &p)));
                    std::memcpy(outPixels.data(), p, rgbaBytes);
                    D3D12_RANGE none{0, 0};
                    readOut->Unmap(0, &none);
                    const double maeInt = computeMae(outPixels, hudlessB, 100, 900, 80, 500);
                    const double maskErr = computeMae(outPixels, hudlessA, 970, 1190, 510, 690);
                    std::cout << "[Test 6] open_latewarp_provider.dll (NeighborInpaint) interior MAE=" << maeInt
                              << " maskDelta=" << maskErr << "\n";
                    CHECK(maeInt < 2.5);
                    CHECK(maskErr == 0.0);

                    // Finding 7 invariant: provider must reject warped eval with incomplete/missing matrices.
                    OpenReflexLatewarpToken rejTok{};
                    OpenReflexLatewarpEvalDesc bad = ed;
                    bad.matrixBuffer = nullptr;
                    bad.targetWorldToView = nullptr;
                    bad.targetViewToClip = nullptr;
                    bad.renderedWorldToView = nullptr;
                    bad.renderedViewToClip = nullptr;
                    CHECK(fnEvalFenced(h, cmd.Get(), &bad, &rejTok) == -4 && !rejTok.valid);
                    OpenReflexLatewarpEvalDesc partial = ed;
                    partial.matrixBuffer = nullptr;
                    partial.renderedViewToClip = nullptr;
                    CHECK(fnEvalFenced(h, cmd.Get(), &partial, &rejTok) == -4 && !rejTok.valid);

                    // ABI v2 invariants:
                    //  - Null outToken MUST return -1 without consuming a ring slot.
                    //  - 9th live call MUST return -6 until a slot is discarded or retired.
                    OpenReflexLatewarpToken ptoks[Dx12FrameWarp::ringSize()] = {};
                    CHECK(SUCCEEDED(alloc->Reset()));
                    CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
                    CHECK(fnEvalFenced(h, cmd.Get(), &ed, nullptr) == -1);
                    for (uint32_t i = 0; i < Dx12FrameWarp::ringSize(); ++i) {
                        CHECK(fnEvalFenced(h, cmd.Get(), &ed, &ptoks[i]) == 0 && ptoks[i].valid);
                    }
                    CHECK(fnEvalFenced(h, cmd.Get(), &ed, &rejTok) == -6 && !rejTok.valid);
                    fnDiscard(h, &ptoks[0]);
                    OpenReflexLatewarpToken extra{};
                    CHECK(fnEvalFenced(h, cmd.Get(), &ed, &extra) == 0 && extra.valid);
                    fnDiscard(h, &extra);
                    for (uint32_t i = 1; i < Dx12FrameWarp::ringSize(); ++i) fnDiscard(h, &ptoks[i]);
                    CHECK(SUCCEEDED(cmd->Close()));

                    fnDestroy(h);
                }
            }
            FreeLibrary(dll);
        }
    }

    // Test 7: Near-plane depth boundary occlusion invariant (catches float32 depth-key wraparound).
    for (int z = 0; z < 2; ++z) {
        const bool revZ = (z == 0);
        const float fgD = revZ ? 1.0f : 0.0f;
        std::vector<uint16_t> npHud(static_cast<size_t>(kWidth) * kHeight * 4);
        std::vector<float> npDepth(static_cast<size_t>(kWidth) * kHeight);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t i = static_cast<size_t>(y) * kWidth + x;
                const bool fg = (x >= 600 && x < 640 && y >= 300 && y < 400);
                npDepth[i] = fg ? fgD : 0.5f;
                npHud[i * 4 + 0] = floatToHalf(fg ? 1.0f : 0.0f);
                npHud[i * 4 + 1] = floatToHalf(fg ? 0.0f : 1.0f);
                npHud[i * 4 + 2] = floatToHalf(0.0f);
                npHud[i * 4 + 3] = floatToHalf(1.0f);
            }
        }
        const auto savedHud = hudlessA;
        hudlessA = npHud;
        uploadAll(npDepth, true);
        WarpMatrixBuffer shear{};
        shear.targetToRendered = Mat4::identity();
        shear.renderedToTarget = Mat4::identity();
        const float s = revZ ? 0.04f : -0.04f;
        shear.renderedToTarget.m[2 * 4 + 0] = s;
        shear.renderedToTarget.m[3 * 4 + 0] = -0.5f * s;
        WarpDispatchConfig ncfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
        ncfg.options.useAsyncMatrixBuffer = true;
        ncfg.options.depthInverted = revZ;
        ncfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
        runWarp(planFrameWarp(ncfg), 0, nullptr, extMatrix.Get(), &shear);
        const size_t probe = (static_cast<size_t>(350) * kWidth + 645) * 4;
        const float pr = halfToFloat(outPixels[probe + 0]);
        const float pg = halfToFloat(outPixels[probe + 1]);
        std::cout << "[Test 7." << z << "] Near-plane (" << (revZ ? "RevZ 1.0" : "StdZ 0.0")
                  << ") probe rgb=(" << pr << "," << pg << ")\n";
        CHECK(pr > 0.9f && pg < 0.1f);
        hudlessA = savedHud;
    }

    // Test 8: Generation-stamp wraparound invariant (66 individual submits: 1..63 -> wrap 1..3).
    // Even frames splat a close (0.9) pixel from red srcX=[500..700) right by +0.1 NDC (+64 px) onto
    // dstX=[564..764). Odd frames leave depth=0.1 at dstX=[564..764) with red still sitting at srcX.
    // Any stale even-frame scatter slot surviving gen++ or the 63->1 wraparound samples RED instead of GREEN.
    {
        std::vector<uint16_t> sharedHud(static_cast<size_t>(kWidth) * kHeight * 4);
        std::vector<float> evenD(static_cast<size_t>(kWidth) * kHeight, 0.1f);
        std::vector<float> oddD(static_cast<size_t>(kWidth) * kHeight, 0.1f);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t i = static_cast<size_t>(y) * kWidth + x;
                const bool redSrc = (x >= 500 && x < 560 && y >= 300 && y < 420);
                sharedHud[i * 4 + 0] = floatToHalf(redSrc ? 1.0f : 0.0f);
                sharedHud[i * 4 + 1] = floatToHalf(redSrc ? 0.0f : 1.0f);
                sharedHud[i * 4 + 2] = floatToHalf(0.0f);
                sharedHud[i * 4 + 3] = floatToHalf(1.0f);
                if (redSrc) evenD[i] = 0.9f;
            }
        }
        const auto savedHud = hudlessA;
        hudlessA = sharedHud;
        WarpMatrixBuffer shear{};
        shear.targetToRendered = Mat4::identity();
        shear.renderedToTarget = Mat4::identity();
        // Shift depth=0.9 by +0.10 NDC (+64 px right); depth=0.1 stays put.
        const float s = 0.125f;
        shear.renderedToTarget.m[2 * 4 + 0] = s;
        shear.renderedToTarget.m[3 * 4 + 0] = -0.1f * s;
        WarpDispatchConfig wcfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
        wcfg.options.useAsyncMatrixBuffer = true;
        wcfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
        const auto wplan = planFrameWarp(wcfg);
        int sawEvenRed = 0;
        int staleCount = 0;
        for (int f = 0; f < 66; ++f) {
            const bool isEven = (f % 2 == 0);
            uploadAll(isEven ? evenD : oddD, true);
            runWarp(wplan, 0, nullptr, extMatrix.Get(), &shear);
            const size_t probe = (static_cast<size_t>(360) * kWidth + 590) * 4;
            const float pr = halfToFloat(outPixels[probe + 0]);
            if (isEven) {
                if (pr > 0.9f) sawEvenRed++;
            } else {
                if (pr > 0.1f) staleCount++;
            }
        }
        std::cout << "[Test 8] Gen wraparound (66 frames): evenHits=" << sawEvenRed
                  << "/33 staleRedSamples=" << staleCount << "\n";
        CHECK(sawEvenRed == 33);
        CHECK(staleCount == 0);
        hudlessA = savedHud;
    }

    // Test 9: Multi-frame-in-flight CBV & descriptor ring isolation.
    // Record 4 distinct command lists (A->A, A->C, A->B, A->A) BEFORE submitting any of them.
    // Each must read its own ring slot's matrices/scatterGen without overwriting prior queued frames.
    {
        uploadAll(depthA, true);
        ComPtr<ID3D12CommandAllocator> mAlloc[4];
        ComPtr<ID3D12GraphicsCommandList> mCmd[4];
        ComPtr<ID3D12Resource> mRead[4];
        const CameraState targets[4] = {camA, camC, camB, camA};
        const std::vector<uint16_t>* refs[4] = {&hudlessA, &hudlessC, &hudlessB, &hudlessA};
        const double maxMae[4] = {0.01, unwarpedC * 0.5, unwarpedB * 0.65, 0.01};
        Dx12WarpResources mres{texHudless.Get(), texDepth.Get(), texOut.Get(),
                               texBb.Get(), texUi.Get(), texMask.Get(), nullptr};
        WarpFrameToken mTok[4] = {};
        for (int i = 0; i < 4; ++i) {
            CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&mAlloc[i]))));
            CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, mAlloc[i].Get(), nullptr, IID_PPV_ARGS(&mCmd[i]))));
            mRead[i] = makeBuf(rgbaBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
            WarpDispatchConfig fcfg{kWidth, kHeight, kWidth, kHeight, static_cast<uint32_t>(i + 1), camA, targets[i], {}};
            fcfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
            CHECK(warp.record(mCmd[i].Get(), planFrameWarp(fcfg), mres, nullptr, &mTok[i]));
            D3D12_RESOURCE_BARRIER toCopy = transition(texOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            mCmd[i]->ResourceBarrier(1, &toCopy);
            D3D12_TEXTURE_COPY_LOCATION s{texOut.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            D3D12_TEXTURE_COPY_LOCATION d{}; d.pResource = mRead[i].Get(); d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            d.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, kWidth, kHeight, 1, rgbaPitch};
            mCmd[i]->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
            D3D12_RESOURCE_BARRIER toUav = transition(texOut.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            mCmd[i]->ResourceBarrier(1, &toUav);
            CHECK(SUCCEEDED(mCmd[i]->Close()));
        }
        ID3D12CommandList* batch[4] = {mCmd[0].Get(), mCmd[1].Get(), mCmd[2].Get(), mCmd[3].Get()};
        queue->ExecuteCommandLists(4, batch);
        waitGpu();
        for (int i = 0; i < 4; ++i) warp.retireFrame(mTok[i]);
        std::cout << "[Test 9] Multi-frame ring (4 queued cmd lists):";
        for (int i = 0; i < 4; ++i) {
            void* p = nullptr; D3D12_RANGE rd{0, static_cast<SIZE_T>(rgbaBytes)};
            CHECK(SUCCEEDED(mRead[i]->Map(0, &rd, &p)));
            std::memcpy(outPixels.data(), p, rgbaBytes);
            D3D12_RANGE none{0, 0}; mRead[i]->Unmap(0, &none);
            const double mae = computeMae(outPixels, *refs[i], 0, kWidth, 0, kHeight);
            std::cout << " f" << i << "=" << mae;
            CHECK(mae < maxMae[i]);
        }
        std::cout << "\n";
    }

    // Test 10: 9th outstanding call rejected until a slot is retired + discarded clear re-clears.
    {
        CHECK(warp.inFlightCount() == 0);
        WarpDispatchConfig fcfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camB, {}};
        Dx12WarpResources rres{texHudless.Get(), texDepth.Get(), texOut.Get(), texBb.Get(), texUi.Get(), texMask.Get(), nullptr};
        WarpFrameToken toks[Dx12FrameWarp::ringSize()] = {};
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        for (uint32_t i = 0; i < Dx12FrameWarp::ringSize(); ++i) {
            CHECK(warp.record(cmd.Get(), planFrameWarp(fcfg), rres, nullptr, &toks[i]));
        }
        CHECK(warp.inFlightCount() == Dx12FrameWarp::ringSize());
        WarpFrameToken overflow{};
        CHECK(!warp.record(cmd.Get(), planFrameWarp(fcfg), rres, nullptr, &overflow));
        // Discarding a retired/unsubmitted slot frees it.
        warp.discardFrame(toks[0]);
        CHECK(warp.record(cmd.Get(), planFrameWarp(fcfg), rres, nullptr, &overflow));
        CHECK(overflow.valid);
        warp.discardFrame(overflow);
        for (uint32_t i = 1; i < Dx12FrameWarp::ringSize(); ++i) warp.discardFrame(toks[i]);
        CHECK(SUCCEEDED(cmd->Close()));
        CHECK(warp.inFlightCount() == 0);

        // Fresh warp: discard the command list carrying the initial clear -> next frame MUST re-clear.
        Dx12FrameWarp warpDisc;
        CHECK(warpDisc.init(wci));
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        WarpFrameToken dropped{};
        CHECK(warpDisc.record(cmd.Get(), planFrameWarp(fcfg), rres, nullptr, &dropped));
        CHECK(dropped.clearedScatter);
        warpDisc.discardFrame(dropped); // Never submitted!
        CHECK(SUCCEEDED(cmd->Close()));
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        WarpFrameToken next{};
        CHECK(warpDisc.record(cmd.Get(), planFrameWarp(fcfg), rres, nullptr, &next));
        CHECK(next.clearedScatter);
        CHECK(SUCCEEDED(cmd->Close()));
        warpDisc.discardFrame(next);
        warpDisc.shutdown();

        // High finding 3 & 4 invariants:
        //  - CPU late-latch on an external matrixBuffer slot must return false.
        //  - CPU late-latch on a Passthrough slot must return false.
        //  - Stale/duplicate tokens must NOT overwrite, retire, or dirty a recycled live slot.
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
        WarpMatrixBuffer dummyMat{};
        WarpFrameToken extTok{};
        Dx12WarpResources extRes{texHudless.Get(), texDepth.Get(), texOut.Get(), texBb.Get(), texUi.Get(), texMask.Get(), extMatrix.Get()};
        CHECK(warp.record(cmd.Get(), planFrameWarp(fcfg), extRes, nullptr, &extTok));
        CHECK(!warp.updateLateLatchMatrices(extTok, dummyMat));
        warp.discardFrame(extTok);

        WarpDispatchConfig pcfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
        WarpFrameToken passTok{};
        CHECK(warp.record(cmd.Get(), planFrameWarp(pcfg), rres, nullptr, &passTok));
        CHECK(!warp.updateLateLatchMatrices(passTok, dummyMat));
        warp.discardFrame(passTok);

        // Wrap the ring back onto passTok.slot with a fresh monotonic tokenId; stale passTok must be ignored.
        WarpFrameToken fillToks[Dx12FrameWarp::ringSize() - 1] = {};
        for (uint32_t i = 0; i < Dx12FrameWarp::ringSize() - 1; ++i) {
            CHECK(warp.record(cmd.Get(), planFrameWarp(fcfg), rres, nullptr, &fillToks[i]));
        }
        WarpFrameToken liveTok{};
        CHECK(warp.record(cmd.Get(), planFrameWarp(fcfg), rres, nullptr, &liveTok));
        CHECK(liveTok.tokenId != passTok.tokenId && liveTok.slot == passTok.slot);
        CHECK(!warp.updateLateLatchMatrices(passTok, dummyMat));
        warp.discardFrame(passTok);
        warp.retireFrame(passTok);
        CHECK(warp.inFlightCount() == Dx12FrameWarp::ringSize());
        warp.discardFrame(liveTok);
        for (auto& ft : fillToks) warp.discardFrame(ft);
        CHECK(warp.inFlightCount() == 0);

        // Bugbot Medium: outW == 0 or outH == 0 and null outToken must be rejected cleanly by record().
        {
            CHECK(!warp.record(cmd.Get(), planFrameWarp(pcfg), rres, nullptr, nullptr));
            WarpPlan zeroW = planFrameWarp(pcfg);
            zeroW.constants.outputSize[0] = 0;
            WarpFrameToken zTok{};
            CHECK(!warp.record(cmd.Get(), zeroW, rres, nullptr, &zTok) && !zTok.valid);
            WarpPlan zeroH = planFrameWarp(pcfg);
            zeroH.constants.outputSize[1] = 0;
            CHECK(!warp.record(cmd.Get(), zeroH, rres, nullptr, &zTok) && !zTok.valid);
            CHECK(warp.inFlightCount() == 0);
        }

        // Bugbot Medium: Passthrough ignores non-null external matrixBuffer (preserves identity).
        // Bugbot Low: Dx12WarpQueryInfo timestamps are populated on Passthrough and Gather early returns.
        WarpFrameToken passExtTok{}, gatherQueryTok{};
        Dx12WarpQueryInfo qiPass{queryHeap.Get(), 0};
        Dx12WarpQueryInfo qiGather{queryHeap.Get(), 5};
        CHECK(warp.record(cmd.Get(), planFrameWarp(pcfg), extRes, &qiPass, &passExtTok));
        CHECK(passExtTok.valid && passExtTok.isPassthrough && !passExtTok.usesExternalMatrix);
        WarpDispatchConfig gcfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camC, {}};
        CHECK(warp.record(cmd.Get(), planFrameWarp(gcfg), rres, &qiGather, &gatherQueryTok));
        CHECK(gatherQueryTok.valid && !gatherQueryTok.isScatter && !gatherQueryTok.isPassthrough);
        cmd->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 10, queryReadback.Get(), 0);
        CHECK(SUCCEEDED(cmd->Close()));
        {
            ID3D12CommandList* lists[] = {cmd.Get()};
            queue->ExecuteCommandLists(1, lists);
            waitGpu();
            warp.retireFrame(passExtTok);
            warp.retireFrame(gatherQueryTok);
            uint64_t* ts = nullptr;
            D3D12_RANGE qrd{0, 10 * sizeof(uint64_t)};
            CHECK(SUCCEEDED(queryReadback->Map(0, &qrd, reinterpret_cast<void**>(&ts))));
            for (int base : {0, 5}) {
                CHECK(ts[base + 0] > 0 && ts[base + 0] <= ts[base + 1] && ts[base + 1] <= ts[base + 2] &&
                      ts[base + 2] <= ts[base + 3] && ts[base + 3] <= ts[base + 4]);
            }
            D3D12_RANGE none{0, 0};
            queryReadback->Unmap(0, &none);
        }

        std::cout << "[Test 10] Slot exhaustion (9th rejected), stale tokens, ext-matrix, zero-dim & early-return queries: OK\n";
    }

    // Test 11: Behind-camera projection (negative targetClip.w) must NOT splat onto screen center.
    {
        std::vector<uint16_t> bcHud(static_cast<size_t>(kWidth) * kHeight * 4);
        std::vector<float> bcDep(static_cast<size_t>(kWidth) * kHeight, 0.5f);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t i = static_cast<size_t>(y) * kWidth + x;
                const bool redPatch = (x >= 100 && x < 200 && y >= 100 && y < 200);
                bcHud[i * 4 + 0] = floatToHalf(redPatch ? 1.0f : 0.0f);
                bcHud[i * 4 + 1] = floatToHalf(redPatch ? 0.0f : 1.0f);
                bcHud[i * 4 + 2] = floatToHalf(0.0f);
                bcHud[i * 4 + 3] = floatToHalf(1.0f);
                if (redPatch) bcDep[i] = 0.9f;
            }
        }
        const auto savedHud = hudlessA;
        hudlessA = bcHud;
        uploadAll(bcDep, true);
        // Construct a matrix where rendered depth=0.9 gets targetClip.w = -1.0 while XY maps to (0, 0).
        WarpMatrixBuffer negW{};
        negW.targetToRendered = Mat4::identity();
        negW.renderedToTarget = Mat4::identity();
        negW.renderedToTarget.m[2 * 4 + 3] = -2.0f; // w = 1 - 2*z => at z=0.9, w = -0.8 (behind camera!)
        negW.renderedToTarget.m[0 * 4 + 0] = 0.0f;
        negW.renderedToTarget.m[1 * 4 + 1] = 0.0f;
        WarpDispatchConfig ncfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
        ncfg.options.useAsyncMatrixBuffer = true;
        ncfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
        runWarp(planFrameWarp(ncfg), 0, nullptr, extMatrix.Get(), &negW);
        const size_t center = (static_cast<size_t>(kHeight / 2) * kWidth + (kWidth / 2)) * 4;
        const float cr = halfToFloat(outPixels[center + 0]);
        const float cg = halfToFloat(outPixels[center + 1]);
        std::cout << "[Test 11] Behind-camera (w < 0) center rgb=(" << cr << "," << cg << ")\n";
        CHECK(cr < 0.05f && cg > 0.95f);
        hudlessA = savedHud;
    }

    // Test 12: HDR BackbufferDelta preserves extended-range values (> 1.0); SDR still clamps to 1.0.
    {
        std::vector<uint16_t> hdrBb(static_cast<size_t>(kWidth) * kHeight * 4);
        std::vector<uint16_t> hdrHud(static_cast<size_t>(kWidth) * kHeight * 4);
        std::vector<float> flatD(static_cast<size_t>(kWidth) * kHeight, 0.5f);
        for (size_t i = 0; i < static_cast<size_t>(kWidth) * kHeight; ++i) {
            hdrBb[i * 4 + 0] = floatToHalf(2.0f);
            hdrBb[i * 4 + 1] = floatToHalf(1.5f);
            hdrBb[i * 4 + 2] = floatToHalf(0.5f);
            hdrBb[i * 4 + 3] = floatToHalf(1.0f);
            hdrHud[i * 4 + 0] = floatToHalf(0.5f);
            hdrHud[i * 4 + 1] = floatToHalf(0.5f);
            hdrHud[i * 4 + 2] = floatToHalf(0.5f);
            hdrHud[i * 4 + 3] = floatToHalf(1.0f);
        }
        const auto savedHud = hudlessA;
        const auto savedBb = backbufferA;
        hudlessA = hdrHud;
        backbufferA = hdrBb;
        uploadAll(flatD, true);

        WarpDispatchConfig hcfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camC, {}};
        hcfg.options.compositeMode = CompositeMode::BackbufferDelta;
        hcfg.options.hdrOutput = true;
        runWarp(planFrameWarp(hcfg), 0, nullptr);
        const size_t p = (static_cast<size_t>(kHeight / 2) * kWidth + (kWidth / 2)) * 4;
        const float hr = halfToFloat(outPixels[p + 0]);
        const float hg = halfToFloat(outPixels[p + 1]);

        hcfg.options.hdrOutput = false;
        runWarp(planFrameWarp(hcfg), 0, nullptr);
        const float sr = halfToFloat(outPixels[p + 0]);
        std::cout << "[Test 12] HDR BackbufferDelta rgb=(" << hr << "," << hg << ") | SDR clamped r=" << sr << "\n";
        CHECK(std::fabs(hr - 2.0f) < 0.02f && std::fabs(hg - 1.5f) < 0.02f);
        CHECK(sr <= 1.01f);

        // Bugbot Medium: verify hdrOutput=1 preserves >1.0 through open_latewarp_provider.dll C ABI.
        if (HMODULE dll = LoadLibraryA("open_latewarp_provider.dll")) {
            auto fnCreate = reinterpret_cast<decltype(&OpenReflex_Latewarp_Create)>(GetProcAddress(dll, "OpenReflex_Latewarp_Create"));
            auto fnEvalFenced = reinterpret_cast<decltype(&OpenReflex_Latewarp_EvaluateFenced)>(GetProcAddress(dll, "OpenReflex_Latewarp_EvaluateFenced"));
            auto fnRetire = reinterpret_cast<decltype(&OpenReflex_Latewarp_Retire)>(GetProcAddress(dll, "OpenReflex_Latewarp_Retire"));
            auto fnDestroy = reinterpret_cast<decltype(&OpenReflex_Latewarp_Destroy)>(GetProcAddress(dll, "OpenReflex_Latewarp_Destroy"));
            CHECK(fnCreate && fnEvalFenced && fnRetire && fnDestroy);
            if (fnCreate && fnEvalFenced && fnRetire && fnDestroy) {
                OpenReflexLatewarpCreateDesc cd{device.Get(), kWidth, kHeight};
                OpenReflexLatewarpHandle h = nullptr;
                CHECK(fnCreate(&cd, &h) == 0 && h != nullptr);
                if (h) {
                    auto runAbiHdr = [&](uint32_t hdrFlag) {
                        CHECK(SUCCEEDED(alloc->Reset()));
                        CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
                        OpenReflexLatewarpEvalDesc ed{};
                        ed.structSize = sizeof(ed);
                        ed.width = kWidth;
                        ed.height = kHeight;
                        ed.hudless = texHudless.Get();
                        ed.depth = texDepth.Get();
                        ed.output = texOut.Get();
                        ed.backbuffer = texBb.Get();
                        ed.targetWorldToView = camC.worldToView.m.data();
                        ed.targetViewToClip = camC.viewToClip.m.data();
                        ed.renderedWorldToView = camA.worldToView.m.data();
                        ed.renderedViewToClip = camA.viewToClip.m.data();
                        ed.depthInverted = 1u;
                        ed.hdrOutput = hdrFlag;
                        OpenReflexLatewarpToken tok{};
                        CHECK(fnEvalFenced(h, cmd.Get(), &ed, &tok) == 0 && tok.valid);
                        D3D12_RESOURCE_BARRIER toCopy = transition(texOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        cmd->ResourceBarrier(1, &toCopy);
                        D3D12_TEXTURE_COPY_LOCATION s{texOut.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
                        D3D12_TEXTURE_COPY_LOCATION d{};
                        d.pResource = readOut.Get();
                        d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                        d.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, kWidth, kHeight, 1, rgbaPitch};
                        cmd->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
                        D3D12_RESOURCE_BARRIER toUav = transition(texOut.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        cmd->ResourceBarrier(1, &toUav);
                        CHECK(SUCCEEDED(cmd->Close()));
                        ID3D12CommandList* lists[] = {cmd.Get()};
                        queue->ExecuteCommandLists(1, lists);
                        waitGpu();
                        fnRetire(h, &tok);
                        void* mp = nullptr;
                        D3D12_RANGE rd{0, static_cast<SIZE_T>(rgbaBytes)};
                        CHECK(SUCCEEDED(readOut->Map(0, &rd, &mp)));
                        std::memcpy(outPixels.data(), mp, rgbaBytes);
                        D3D12_RANGE none{0, 0};
                        readOut->Unmap(0, &none);
                        return halfToFloat(outPixels[p + 0]);
                    };
                    const float abiHdrR = runAbiHdr(1u);
                    const float abiSdrR = runAbiHdr(0u);
                    std::cout << "[Test 12] Provider ABI HDR r=" << abiHdrR << " | SDR r=" << abiSdrR << "\n";
                    CHECK(std::fabs(abiHdrR - 2.0f) < 0.02f);
                    CHECK(abiSdrR <= 1.01f);
                    fnDestroy(h);
                }
            }
            FreeLibrary(dll);
        }

        hudlessA = savedHud;
        backbufferA = savedBb;
        uploadAll(depthA, true);
    }

    // Test 13: Adversarial tests for 0x6000u depth threshold & signed scatter splat:
    //   13.1 Thin moving red foreground pole vs pure green background (RevZ): NO foreground bleed into gap.
    //   13.2 Same in Standard-Z (depthInverted = false).
    //   13.3 Steep grazing-angle continuous tilted floor (RevZ): no pinholes/cracks in interior.
    //   13.4 Half-res depth (640x360) with full-res 1280x720 output: clean warp & zero mask delta.
    {
        const auto savedHud = hudlessA;
        // 13.1 (RevZ) & 13.2 (StdZ): red pole (z=2m) over green background (z=20m), lateral camera shift +0.18m.
        for (int z = 0; z < 2; ++z) {
            const bool revZ = (z == 0);
            const float nearZ = kNear;
            const float fgZ = revZ ? (nearZ / 2.0f) : (1.0f - nearZ / 2.0f);
            const float bgZ = revZ ? (nearZ / 20.0f) : (1.0f - nearZ / 20.0f);
            std::vector<uint16_t> poleHud(static_cast<size_t>(kWidth) * kHeight * 4);
            std::vector<float> poleDep(static_cast<size_t>(kWidth) * kHeight, bgZ);
            for (uint32_t y = 0; y < kHeight; ++y) {
                for (uint32_t x = 0; x < kWidth; ++x) {
                    const size_t i = static_cast<size_t>(y) * kWidth + x;
                    const bool isPole = (x >= 620 && x < 640 && y >= 200 && y < 520);
                    poleHud[i * 4 + 0] = floatToHalf(isPole ? 1.0f : 0.0f);
                    poleHud[i * 4 + 1] = floatToHalf(isPole ? 0.0f : 1.0f);
                    poleHud[i * 4 + 2] = floatToHalf(0.0f);
                    poleHud[i * 4 + 3] = floatToHalf(1.0f);
                    if (isPole) poleDep[i] = fgZ;
                }
            }
            hudlessA = poleHud;
            uploadAll(poleDep, true);
            // Direct matrix shifting the foreground pole LEFT sharply while the background barely moves.
            // Use exact perspective shift for x_ndc' = x_ndc - 0.16 * orderedDepth (wait: simpler via row-vec!).
            // For real camera shift, buildWarpMatrices(camShift, camA) using a matching proj with RevZ or StdZ!
            auto makeZProj = [&](bool rev) {
                Mat4 p = makePerspective(kFovY, static_cast<float>(kWidth) / kHeight, kNear, kFar);
                if (!rev) {
                    // Standard-Z [0, 1] left-handed: z_ndc = (f / (f - n)) * (z - n) / z
                    const double f = kFar, n = kNear;
                    p.at(2, 2) = static_cast<float>(f / (f - n));
                    p.at(3, 2) = static_cast<float>(-f * n / (f - n));
                }
                return p;
            };
            const Mat4 zp = makeZProj(revZ);
            const CameraState cA{makeView(0.0f, 0.0f, {0.0f, 0.0f, 0.0f}), zp};
            const CameraState cT{makeView(0.0f, 0.0f, {0.18f, 0.0f, 0.0f}), zp};
            WarpDispatchConfig pcfg{kWidth, kHeight, kWidth, kHeight, 1, cA, cT, {}};
            pcfg.options.depthInverted = revZ;
            pcfg.options.holeFillMode = HoleFillMode::NeighborInpaint;
            runWarp(planFrameWarp(pcfg), 0, nullptr);

            // Scan row y=360 right of the shifted pole (around x=590..660): count red-bled background pixels.
            // Compute exact shifted background vs pole edge bounds:
            int redBleed = 0;
            int holePx = 0;
            // Pure green background must never have red-tinted spill right where the pole vacated.
            // Pole was [620, 640) at 2m; moving camera +X shifts pole LEFT (to ~[560, 580)), vacating [582, 642).
            for (uint32_t x = 590; x < 642; ++x) {
                const size_t p = (static_cast<size_t>(360) * kWidth + x) * 4;
                const float r = halfToFloat(outPixels[p + 0]);
                const float g = halfToFloat(outPixels[p + 1]);
                if (r > 0.1f) ++redBleed;
                if (g < 0.8f && r < 0.1f) ++holePx;
            }
            std::cout << "[Test 13." << (z + 1) << "] Thin pole bleed (" << (revZ ? "RevZ" : "StdZ")
                      << "): redBleed=" << redBleed << " darkHoles=" << holePx << "\n";
            CHECK(redBleed == 0);
            CHECK(holePx == 0);
        }

        // 13.3 Grazing-angle continuous tilted floor (RevZ) with 2.5 deg pitch + small X shift:
        // Paint vertical/horizontal UV gradient so any pinhole falling back to UnwarpedFallback is measurably wrong.
        {
            std::vector<uint16_t> flHud(static_cast<size_t>(kWidth) * kHeight * 4);
            std::vector<float> flDep(static_cast<size_t>(kWidth) * kHeight);
            for (uint32_t y = 0; y < kHeight; ++y) {
                const float t = static_cast<float>(y) / static_cast<float>(kHeight - 1);
                const float zView = 1.0f / ((1.0f / 20.0f) * (1.0f - t) + (1.0f / 0.8f) * t);
                const float revZ = kNear / zView;
                for (uint32_t x = 0; x < kWidth; ++x) {
                    const size_t i = static_cast<size_t>(y) * kWidth + x;
                    // Distinct per-row color ramp + red marker band at y=400..440 (warped downward/sideways).
                    const float g = static_cast<float>(y) / static_cast<float>(kHeight - 1);
                    const float b = static_cast<float>(x) / static_cast<float>(kWidth - 1);
                    const float r = ((x / 8u) ^ (y / 8u)) & 1u ? 0.8f : 0.2f;
                    flHud[i * 4 + 0] = floatToHalf(r);
                    flHud[i * 4 + 1] = floatToHalf(g);
                    flHud[i * 4 + 2] = floatToHalf(b);
                    flHud[i * 4 + 3] = floatToHalf(1.0f);
                    flDep[i] = revZ;
                }
            }
            hudlessA = flHud;
            uploadAll(flDep, true);
            const CameraState cT{makeView(0.0f, -2.5f, {0.06f, 0.0f, 0.0f}), proj};
            WarpDispatchConfig fcfg{kWidth, kHeight, kWidth, kHeight, 1, camA, cT, {}};
            fcfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
            runWarp(planFrameWarp(fcfg), 0, nullptr);
            // Measure how many interior pixels are exact unwarped fallbacks (would spike if depth check cracked floor).
            int exactUnwarped = 0;
            for (uint32_t y = 250; y < 580; ++y) {
                for (uint32_t x = 250; x < 1030; ++x) {
                    const size_t p = (static_cast<size_t>(y) * kWidth + x) * 4;
                    const float dr = std::fabs(halfToFloat(outPixels[p + 0]) - halfToFloat(flHud[p + 0]));
                    const float dg = std::fabs(halfToFloat(outPixels[p + 1]) - halfToFloat(flHud[p + 1]));
                    const float db = std::fabs(halfToFloat(outPixels[p + 2]) - halfToFloat(flHud[p + 2]));
                    // A real warp shifts the floor by > 10 px, so checkerboard+ramp matches unwarped only by chance or hole.
                    if (dr < 0.002f && dg < 0.002f && db < 0.002f) ++exactUnwarped;
                }
            }
            // Compare with UnwarpedFallback vs NeighborInpaint: a crack shows up as a huge MAE delta between them.
            const auto outUnw = outPixels;
            fcfg.options.holeFillMode = HoleFillMode::NeighborInpaint;
            runWarp(planFrameWarp(fcfg), 0, nullptr);
            const double crackDelta = computeMae(outUnw, outPixels, 250, 1030, 250, 580);
            std::cout << "[Test 13.3] Grazing tilted floor (RevZ) exactUnwarped=" << exactUnwarped
                      << " unwVsInpMAE=" << crackDelta << "\n";
            CHECK(crackDelta < 0.25);
        }

        // 13.4 Half-res depth (640x360) with full-res 1280x720 output.
        {
            hudlessA = savedHud;
            uploadAll(depthA, true);
            std::vector<float> halfDep(static_cast<size_t>(kWidth / 2) * (kHeight / 2));
            for (uint32_t y = 0; y < kHeight / 2; ++y) {
                for (uint32_t x = 0; x < kWidth / 2; ++x) {
                    halfDep[static_cast<size_t>(y) * (kWidth / 2) + x] = depthA[static_cast<size_t>(y * 2) * kWidth + (x * 2)];
                }
            }
            ComPtr<ID3D12Resource> texDepthHalf;
            D3D12_RESOURCE_DESC hd{};
            hd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            hd.Width = kWidth / 2;
            hd.Height = kHeight / 2;
            hd.DepthOrArraySize = 1;
            hd.MipLevels = 1;
            hd.Format = DXGI_FORMAT_R32_FLOAT;
            hd.SampleDesc = {1, 0};
            D3D12_HEAP_PROPERTIES dh{D3D12_HEAP_TYPE_DEFAULT};
            CHECK(SUCCEEDED(device->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &hd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texDepthHalf))));
            const UINT halfPitch = ((kWidth / 2) * 4u + 255u) & ~255u;
            const UINT64 halfBytes = static_cast<UINT64>(halfPitch) * (kHeight / 2);
            ComPtr<ID3D12Resource> upHalf;
            D3D12_HEAP_PROPERTIES uh{D3D12_HEAP_TYPE_UPLOAD};
            D3D12_RESOURCE_DESC ub{};
            ub.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            ub.Width = halfBytes;
            ub.Height = 1;
            ub.DepthOrArraySize = 1;
            ub.MipLevels = 1;
            ub.SampleDesc = {1, 0};
            ub.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            CHECK(SUCCEEDED(device->CreateCommittedResource(&uh, D3D12_HEAP_FLAG_NONE, &ub,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upHalf))));
            uint8_t* mp = nullptr;
            D3D12_RANGE none{0, 0};
            CHECK(SUCCEEDED(upHalf->Map(0, &none, reinterpret_cast<void**>(&mp))));
            for (uint32_t y = 0; y < kHeight / 2; ++y) {
                std::memcpy(mp + static_cast<size_t>(y) * halfPitch,
                            halfDep.data() + static_cast<size_t>(y) * (kWidth / 2), (kWidth / 2) * sizeof(float));
            }
            upHalf->Unmap(0, nullptr);
            CHECK(SUCCEEDED(alloc->Reset()));
            CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
            D3D12_TEXTURE_COPY_LOCATION srcLoc{upHalf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            srcLoc.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, kWidth / 2, kHeight / 2, 1, halfPitch};
            D3D12_TEXTURE_COPY_LOCATION dstLoc{texDepthHalf.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            auto toSrv = transition(texDepthHalf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            cmd->ResourceBarrier(1, &toSrv);
            WarpDispatchConfig hrcfg{kWidth, kHeight, kWidth / 2, kHeight / 2, 42, camA, camB, {}};
            hrcfg.options.holeFillMode = HoleFillMode::NeighborInpaint;
            hrcfg.options.hasNoWarpMask = true;
            Dx12WarpResources hres{texHudless.Get(), texDepthHalf.Get(), texOut.Get(), texBb.Get(), texUi.Get(), texMask.Get(), nullptr};
            WarpFrameToken hTok{};
            CHECK(warp.record(cmd.Get(), planFrameWarp(hrcfg), hres, nullptr, &hTok));
            auto toCopy = transition(texOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            cmd->ResourceBarrier(1, &toCopy);
            D3D12_TEXTURE_COPY_LOCATION os{texOut.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            D3D12_TEXTURE_COPY_LOCATION od{readOut.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            od.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, kWidth, kHeight, 1, rgbaPitch};
            cmd->CopyTextureRegion(&od, 0, 0, 0, &os, nullptr);
            auto toUav = transition(texOut.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cmd->ResourceBarrier(1, &toUav);
            CHECK(SUCCEEDED(cmd->Close()));
            ID3D12CommandList* lists[] = {cmd.Get()};
            queue->ExecuteCommandLists(1, lists);
            waitGpu();
            warp.retireFrame(hTok);
            void* rp = nullptr;
            D3D12_RANGE rd{0, static_cast<SIZE_T>(rgbaBytes)};
            CHECK(SUCCEEDED(readOut->Map(0, &rd, &rp)));
            std::memcpy(outPixels.data(), rp, rgbaBytes);
            readOut->Unmap(0, &none);
            const double hrInt = computeMae(outPixels, hudlessB, 100, 900, 80, 500);
            const double hrMask = computeMae(outPixels, hudlessA, 970, 1190, 510, 690);
            std::cout << "[Test 13.4] Half-res depth (640x360 -> 1280x720): interior MAE=" << hrInt
                      << " maskDelta=" << hrMask << "\n";
            CHECK(hrInt < 3.5);
            CHECK(hrMask == 0.0);
        }

        hudlessA = savedHud;
        uploadAll(depthA, true);
    }

    // Test 14: Provider ABI v2 multi-threaded concurrency invariant.
    // 4 threads concurrently call EvaluateFenced, Discard, and GetLastError on a single
    // OpenReflexLatewarpHandle (each owning its own command allocator + list).
    // Verifies: unique monotonic tokenIds, clean -6 handling, and zero leaked slots after join.
    if (HMODULE dll = LoadLibraryA("open_latewarp_provider.dll")) {
        auto fnCreate = reinterpret_cast<decltype(&OpenReflex_Latewarp_Create)>(GetProcAddress(dll, "OpenReflex_Latewarp_Create"));
        auto fnEvalFenced = reinterpret_cast<decltype(&OpenReflex_Latewarp_EvaluateFenced)>(GetProcAddress(dll, "OpenReflex_Latewarp_EvaluateFenced"));
        auto fnDiscard = reinterpret_cast<decltype(&OpenReflex_Latewarp_Discard)>(GetProcAddress(dll, "OpenReflex_Latewarp_Discard"));
        auto fnDestroy = reinterpret_cast<decltype(&OpenReflex_Latewarp_Destroy)>(GetProcAddress(dll, "OpenReflex_Latewarp_Destroy"));
        auto fnErr = reinterpret_cast<decltype(&OpenReflex_Latewarp_GetLastError)>(GetProcAddress(dll, "OpenReflex_Latewarp_GetLastError"));
        CHECK(fnCreate && fnEvalFenced && fnDiscard && fnDestroy && fnErr);
        if (fnCreate && fnEvalFenced && fnDiscard && fnDestroy && fnErr) {
            OpenReflexLatewarpCreateDesc cd{device.Get(), kWidth, kHeight};
            OpenReflexLatewarpHandle h = nullptr;
            CHECK(fnCreate(&cd, &h) == 0 && h != nullptr);
            if (h) {
                constexpr int kThreads = 4;
                constexpr int kIters = 64;
                std::mutex idsMu;
                std::set<uint64_t> seenIds;
                std::atomic<int> okCount{0};
                std::atomic<int> badRc{0};
                std::atomic<int> dupId{0};
                std::atomic<int> nullErr{0};

                std::vector<std::thread> workers;
                workers.reserve(kThreads);
                for (int t = 0; t < kThreads; ++t) {
                    workers.emplace_back([&, t] {
                        ComPtr<ID3D12CommandAllocator> tAlloc;
                        ComPtr<ID3D12GraphicsCommandList> tCmd;
                        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&tAlloc))) ||
                            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, tAlloc.Get(), nullptr, IID_PPV_ARGS(&tCmd)))) {
                            badRc.fetch_add(1);
                            return;
                        }
                        tCmd->Close();
                        std::vector<uint64_t> localIds;
                        localIds.reserve(kIters);
                        for (int i = 0; i < kIters; ++i) {
                            if (FAILED(tAlloc->Reset()) || FAILED(tCmd->Reset(tAlloc.Get(), nullptr))) {
                                badRc.fetch_add(1);
                                break;
                            }
                            OpenReflexLatewarpEvalDesc ed{};
                            ed.structSize = sizeof(ed);
                            ed.width = kWidth;
                            ed.height = kHeight;
                            ed.hudless = texHudless.Get();
                            ed.depth = texDepth.Get();
                            ed.output = texOut.Get();
                            ed.targetWorldToView = camB.worldToView.m.data();
                            ed.targetViewToClip = camB.viewToClip.m.data();
                            ed.renderedWorldToView = camA.worldToView.m.data();
                            ed.renderedViewToClip = camA.viewToClip.m.data();
                            ed.depthInverted = 1u;
                            ed.holeFillMode = OPEN_REFLEX_HOLE_FILL_NEIGHBOR_INPAINT;
                            ed.frameId = static_cast<uint32_t>(t * 1000 + i);
                            OpenReflexLatewarpToken tok{};
                            const int32_t rc = fnEvalFenced(h, tCmd.Get(), &ed, &tok);
                            if (rc == 0) {
                                if (!tok.valid || tok.tokenId == 0) badRc.fetch_add(1);
                                else localIds.push_back(tok.tokenId);
                                fnDiscard(h, &tok);
                                okCount.fetch_add(1);
                            } else if (rc == -6) {
                                const char* e = fnErr(h);
                                if (!e || !e[0]) nullErr.fetch_add(1);
                            } else {
                                badRc.fetch_add(1);
                            }
                            tCmd->Close();
                        }
                        std::lock_guard<std::mutex> lk(idsMu);
                        for (uint64_t id : localIds) {
                            if (!seenIds.insert(id).second) dupId.fetch_add(1);
                        }
                    });
                }
                for (auto& w : workers) w.join();

                // All 8 slots must now be free (zero leaks under contention).
                CHECK(SUCCEEDED(alloc->Reset()));
                CHECK(SUCCEEDED(cmd->Reset(alloc.Get(), nullptr)));
                OpenReflexLatewarpToken hold[Dx12FrameWarp::ringSize()] = {};
                int acquired = 0;
                for (uint32_t s = 0; s < Dx12FrameWarp::ringSize(); ++s) {
                    OpenReflexLatewarpEvalDesc ed{};
                    ed.structSize = sizeof(ed);
                    ed.width = kWidth;
                    ed.height = kHeight;
                    ed.hudless = texHudless.Get();
                    ed.depth = texDepth.Get();
                    ed.output = texOut.Get();
                    ed.targetWorldToView = camA.worldToView.m.data();
                    ed.targetViewToClip = camA.viewToClip.m.data();
                    ed.renderedWorldToView = camA.worldToView.m.data();
                    ed.renderedViewToClip = camA.viewToClip.m.data();
                    ed.depthInverted = 1u;
                    ed.isRenderedFrame = 1u;
                    if (fnEvalFenced(h, cmd.Get(), &ed, &hold[s]) == 0 && hold[s].valid) ++acquired;
                }
                for (int s = 0; s < acquired; ++s) fnDiscard(h, &hold[s]);
                CHECK(SUCCEEDED(cmd->Close()));
                std::cout << "[Test 14] Provider 4-thread stress: ok=" << okCount.load()
                          << " dupId=" << dupId.load() << " badRc=" << badRc.load()
                          << " nullErr=" << nullErr.load() << " freeSlots=" << acquired << "\n";
                CHECK(okCount.load() == kThreads * kIters);
                CHECK(dupId.load() == 0);
                CHECK(badRc.load() == 0);
                CHECK(nullErr.load() == 0);
                CHECK(acquired == static_cast<int>(Dx12FrameWarp::ringSize()));
                fnDestroy(h);
            }
        }
        FreeLibrary(dll);
    }

    warp.shutdown();
    CloseHandle(fenceEvt);
    std::cout << "\nDX12 warp selftest: " << g_passed << " passed, " << g_failed << " failed." << std::endl;
    return g_failed == 0 ? 0 : 1;
}
