#ifndef WIN32_LEAN_AND_MEAN
#   define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#   define NOMINMAX
#endif

// Strictly black-box side-by-side benchmark comparing Open Reflex (Dx12FrameWarp)
// against NVIDIA Reflex 2 Frame Warp (nvngx_latewarp.dll) via the public NGX SDK.
// Zero inspection or redistribution of proprietary runtime internals.

#include "open_reflex/dx12_backend.hpp"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <nvsdk_ngx.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace open_reflex;

namespace {

constexpr unsigned long long kNgxAppId = 231313132ull;
constexpr NVSDK_NGX_Feature kLatewarpFeature = NVSDK_NGX_Feature_Reserved15;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kNear = 0.1f;
constexpr float kFar = 200.0f;
constexpr float kFovY = 60.0f * (kPi / 180.0f);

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
    // Thin vertical pole to stress sub-pixel/edge disocclusion behavior.
    hitAABB({-2.2f, -2.0f, 4.8f}, {-2.05f, 1.8f, 4.95f}, 0.95f, 0.85f, 0.20f);
    return best;
}

void renderCamera(uint32_t w, uint32_t h, const CameraState& cam, Vec3 camPos,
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
            const SceneSample s = traceScene(camPos, dir, cam);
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

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return b;
}

void setSubrect(NVSDK_NGX_Parameter* p, const char* key, uint32_t w, uint32_t h)
{
    char name[128];
    snprintf(name, sizeof(name), "%s.Subrect.Base.X", key); p->Set(name, 0u);
    snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key); p->Set(name, 0u);
    snprintf(name, sizeof(name), "%s.Subrect.Width", key);  p->Set(name, w);
    snprintf(name, sizeof(name), "%s.Subrect.Height", key); p->Set(name, h);
}

struct NgxLatewarp {
    ID3D12Device* dev = nullptr;
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* feat = nullptr;
    uint32_t fw = 0, fh = 0, fid = 0;
    bool inited = false;
    bool ok = false;

    bool init(ID3D12Device* device, IDXGIAdapter* adapter, const std::wstring& dllDir)
    {
        dev = device;
        std::wstring logDir = dllDir + L"\\..\\build\\ngx_logs";
        std::error_code ec;
        std::filesystem::create_directories(logDir, ec);
        const wchar_t* paths[] = {dllDir.c_str()};
        NVSDK_NGX_FeatureCommonInfo common{};
        common.PathListInfo.Path = paths;
        common.PathListInfo.Length = 1;
        common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
        if (!NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_Init(kNgxAppId, logDir.c_str(), device, &common, NVSDK_NGX_Version_API))) {
            return false;
        }
        inited = true;
        NVSDK_NGX_FeatureDiscoveryInfo info{};
        info.SDKVersion = NVSDK_NGX_Version_API;
        info.FeatureID = kLatewarpFeature;
        info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Application_Id;
        info.Identifier.v.ApplicationId = kNgxAppId;
        info.ApplicationDataPath = logDir.c_str();
        info.FeatureInfo = &common;
        NVSDK_NGX_FeatureRequirement req{};
        if (!NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_GetFeatureRequirements(adapter, &info, &req)) ||
            req.FeatureSupported != 0) {
            return false;
        }
        if (!NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_AllocateParameters(&params))) {
            return false;
        }
        ok = true;
        return true;
    }

    void releaseFeature()
    {
        if (feat) {
            NVSDK_NGX_D3D12_ReleaseFeature(feat);
            feat = nullptr;
        }
        fw = fh = 0;
    }

    void shutdown()
    {
        releaseFeature();
        if (params) {
            NVSDK_NGX_D3D12_DestroyParameters(params);
            params = nullptr;
        }
        if (inited) {
            NVSDK_NGX_D3D12_Shutdown1(dev);
            inited = false;
        }
        ok = false;
    }

    bool eval(ID3D12GraphicsCommandList* cmd, uint32_t w, uint32_t h,
              ID3D12Resource* hudless, ID3D12Resource* depth, ID3D12Resource* out,
              ID3D12Resource* bb, ID3D12Resource* ui, ID3D12Resource* mask,
              ID3D12Resource* matrixBuf, bool depthInv)
    {
        if (!ok) return false;
        if (!feat || fw != w || fh != h) {
            releaseFeature();
            params->Set("Latewarp.Output.Width", w);
            params->Set("Latewarp.Output.Height", h);
            if (!NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_CreateFeature(cmd, kLatewarpFeature, params, &feat))) {
                feat = nullptr;
                return false;
            }
            fw = w; fh = h;
        }
        params->Set("Latewarp.Backbuffer", bb);
        params->Set("Latewarp.HudlessColor", hudless);
        params->Set("Latewarp.UIColorAlpha", ui);
        params->Set("Depth", depth);
        params->Set("MotionVectors", static_cast<ID3D12Resource*>(nullptr));
        params->Set("Latewarp.NoWarpMask", mask);
        params->Set("Output", out);
        setSubrect(params, "Latewarp.Backbuffer", w, h);
        setSubrect(params, "Latewarp.HudlessColor", w, h);
        setSubrect(params, "Latewarp.UIColorAlpha", w, h);
        setSubrect(params, "Latewarp.Depth", w, h);
        setSubrect(params, "Latewarp.MV", w, h);
        setSubrect(params, "Latewarp.Output", w, h);
        setSubrect(params, "Latewarp.NoWarpMask", w, h);
        params->Set("Latewarp.MatrixBuffer", static_cast<void*>(matrixBuf));
        params->Set("Latewarp.DepthInverted", depthInv ? 1u : 0u);
        params->Set("Latewarp.EvalFlags", 0u);
        params->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
        params->Set("Latewarp.IsRenderedFrame", 0u);
        params->Set("Latewarp.FrameID", ++fid);
        return NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_EvaluateFeature(cmd, feat, params, nullptr));
    }
};

struct Scenario {
    const char* name;
    float yawDeg;
    float pitchDeg;
    float moveX;
    bool deltaComposite;
};

} // namespace

int main(int argc, char** argv)
{
    std::wstring ngxDir;
    bool run4k = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "4k") == 0) {
            run4k = true;
        } else if (std::strcmp(argv[i], "--ngx-dir") == 0 && i + 1 < argc) {
            const char* p = argv[++i];
            const int n = MultiByteToWideChar(CP_UTF8, 0, p, -1, nullptr, 0);
            if (n > 1) {
                ngxDir.resize(static_cast<size_t>(n - 1));
                MultiByteToWideChar(CP_UTF8, 0, p, -1, ngxDir.data(), n);
            }
        }
    }
    if (ngxDir.empty()) {
        wchar_t envBuf[MAX_PATH] = {};
        const DWORD len = GetEnvironmentVariableW(L"OPEN_REFLEX_NGX_DIR", envBuf, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            ngxDir.assign(envBuf, len);
        }
    }
    if (ngxDir.empty()) {
        std::cerr << "Usage: bench_vs_ngx --ngx-dir <path-to-nvngx_latewarp.dll-dir> [4k]\n"
                     "   or set OPEN_REFLEX_NGX_DIR.\n";
        return 1;
    }

    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 1;

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    DXGI_ADAPTER_DESC1 desc{};
    for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND; ++i) {
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { adapter.Reset(); continue; }
        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) break;
        adapter.Reset();
    }
    if (!device) { std::cerr << "No DX12 GPU found.\n"; return 1; }

    std::wcout << L"=== Open Reflex vs nvngx_latewarp.dll (Black-Box Benchmark) ===\n";
    std::wcout << L"GPU: " << desc.Description << L"\n\n";

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    UINT64 gpuFreq = 0;
    queue->GetTimestampFrequency(&gpuFreq);

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd));
    cmd->Close();

    ComPtr<ID3D12Fence> fence;
    UINT64 fenceVal = 0;
    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    auto waitGpu = [&]() {
        const UINT64 v = ++fenceVal;
        queue->Signal(fence.Get(), v);
        if (fence->GetCompletedValue() < v) {
            fence->SetEventOnCompletion(v, fenceEvt);
            WaitForSingleObject(fenceEvt, INFINITE);
        }
    };

    const std::string dxilDir = OPEN_REFLEX_DXIL_DIR;
    const auto gDxil = loadBinary(dxilDir + "/latewarp_gather.dxil");
    const auto sDxil = loadBinary(dxilDir + "/latewarp_scatter.dxil");
    const auto rDxil = loadBinary(dxilDir + "/latewarp_resolve.dxil");
    const auto s32d = loadBinary(dxilDir + "/latewarp_scatter32_depth.dxil");
    const auto s32c = loadBinary(dxilDir + "/latewarp_scatter32_coord.dxil");
    const auto r32 = loadBinary(dxilDir + "/latewarp_resolve32.dxil");

    NgxLatewarp ngx;
    const bool ngxAvailable = ngx.init(device.Get(), adapter.Get(), ngxDir);
    std::cout << "nvngx_latewarp.dll status: " << (ngxAvailable ? "READY" : "UNAVAILABLE (running Open Reflex only)") << "\n\n";

    struct Res { uint32_t w, h; int iters; const char* label; };
    std::vector<Res> resolutions = {
        {1280, 720, 100, "720p"},
        {1920, 1080, 80, "1080p"},
        {2560, 1440, 50, "1440p"},
    };
    if (run4k) resolutions.push_back({3840, 2160, 30, "4K"});

    const Scenario scenarios[] = {
        {"1deg_rot",      1.0f,  0.0f, 0.00f, false},
        {"4deg_parallax", 4.0f, -1.5f, 0.12f, false},
        {"8deg_flick",    8.0f,  2.0f, 0.25f, false},
        {"4deg_bb_delta", 4.0f, -1.5f, 0.12f, true},
    };

    D3D12_QUERY_HEAP_DESC qhd{};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = 2;
    ComPtr<ID3D12QueryHeap> qh;
    device->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qh));

    auto makeBuf = [&](UINT64 bytes, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = heap;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> r;
        device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    auto qrb = makeBuf(16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    auto matBuf = makeBuf(256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);

    for (const auto& resCfg : resolutions) {
        const uint32_t W = resCfg.w, H = resCfg.h;
        std::cout << "================ " << resCfg.label << " (" << W << "x" << H << ") ================\n";

        auto makeTex = [&](DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st) {
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = W; rd.Height = H; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.Format = fmt; rd.SampleDesc.Count = 1; rd.Flags = fl;
            ComPtr<ID3D12Resource> r;
            device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r));
            return r;
        };

        auto texHud  = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        auto texDep  = makeTex(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        auto texUi   = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        auto texMask = makeTex(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        auto texBb   = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        auto texOut  = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        const uint32_t rgbaPitch = ((W * 8u) + 255u) & ~255u;
        const uint32_t f32Pitch  = ((W * 4u) + 255u) & ~255u;
        const UINT64 rgbaBytes = static_cast<UINT64>(rgbaPitch) * H;
        const UINT64 f32Bytes  = static_cast<UINT64>(f32Pitch) * H;

        auto upHud  = makeBuf(rgbaBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto upDep  = makeBuf(f32Bytes,  D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto upUi   = makeBuf(rgbaBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto upMask = makeBuf(f32Bytes,  D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto upBb   = makeBuf(rgbaBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto rbOut  = makeBuf(rgbaBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

        Dx12FrameWarp warp;
        Dx12WarpCreateInfo wci{device.Get(), W, H, gDxil.data(), gDxil.size(), sDxil.data(), sDxil.size(),
                               rDxil.data(), rDxil.size(), s32d.data(), s32d.size(), s32c.data(), s32c.size(), r32.data(), r32.size(), false};
        if (!warp.init(wci)) { std::cerr << "Dx12FrameWarp init failed: " << warp.lastError() << "\n"; continue; }

        const Mat4 proj = makePerspective(kFovY, static_cast<float>(W) / H, kNear, kFar);
        const Vec3 posA{0.0f, 0.0f, 0.0f};
        const CameraState camA{makeView(0.0f, 0.0f, posA), proj};
        std::vector<uint16_t> hudA, ui(static_cast<size_t>(W) * H * 4, 0), bbA;
        std::vector<float> depA, mask(static_cast<size_t>(W) * H, 0.0f);
        renderCamera(W, H, camA, posA, hudA, depA);
        bbA = hudA;

        // Scaled UI box & weapon mask regions matching proportional screen coverage.
        const uint32_t ux0 = W / 32, ux1 = W * 5 / 32, uy0 = H / 18, uy1 = H * 2 / 18;
        const uint32_t mx0 = W * 3 / 4, mx1 = W * 15 / 16, my0 = H * 11 / 16, my1 = H * 15 / 16;
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const size_t i = static_cast<size_t>(y) * W + x;
                if (x >= ux0 && x < ux1 && y >= uy0 && y < uy1) {
                    ui[i * 4 + 0] = floatToHalf(0.1f); ui[i * 4 + 1] = floatToHalf(0.9f);
                    ui[i * 4 + 2] = floatToHalf(0.2f); ui[i * 4 + 3] = floatToHalf(1.0f);
                    bbA[i * 4 + 0] = floatToHalf(0.1f); bbA[i * 4 + 1] = floatToHalf(0.9f);
                    bbA[i * 4 + 2] = floatToHalf(0.2f);
                }
                if (x >= mx0 && x < mx1 && y >= my0 && y < my1) mask[i] = 1.0f;
            }
        }

        auto uploadTex = [&](ID3D12Resource* dst, ID3D12Resource* src, const void* data, uint32_t rowBytes, uint32_t pitch, DXGI_FORMAT fmt) {
            uint8_t* p = nullptr;
            D3D12_RANGE none{0, 0};
            src->Map(0, &none, reinterpret_cast<void**>(&p));
            for (uint32_t y = 0; y < H; ++y) {
                std::memcpy(p + static_cast<size_t>(y) * pitch,
                            static_cast<const uint8_t*>(data) + static_cast<size_t>(y) * rowBytes, rowBytes);
            }
            src->Unmap(0, nullptr);
            D3D12_TEXTURE_COPY_LOCATION d{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            D3D12_TEXTURE_COPY_LOCATION s{};
            s.pResource = src; s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            s.PlacedFootprint.Footprint = {fmt, W, H, 1, pitch};
            cmd->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        };

        alloc->Reset(); cmd->Reset(alloc.Get(), nullptr);
        uploadTex(texHud.Get(),  upHud.Get(),  hudA.data(), W * 8, rgbaPitch, DXGI_FORMAT_R16G16B16A16_FLOAT);
        uploadTex(texDep.Get(),  upDep.Get(),  depA.data(), W * 4, f32Pitch,  DXGI_FORMAT_R32_FLOAT);
        uploadTex(texUi.Get(),   upUi.Get(),   ui.data(),   W * 8, rgbaPitch, DXGI_FORMAT_R16G16B16A16_FLOAT);
        uploadTex(texMask.Get(), upMask.Get(), mask.data(), W * 4, f32Pitch,  DXGI_FORMAT_R32_FLOAT);
        uploadTex(texBb.Get(),   upBb.Get(),   bbA.data(),  W * 8, rgbaPitch, DXGI_FORMAT_R16G16B16A16_FLOAT);
        D3D12_RESOURCE_BARRIER sb[] = {
            transition(texHud.Get(),  D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            transition(texDep.Get(),  D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            transition(texUi.Get(),   D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            transition(texMask.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            transition(texBb.Get(),   D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        };
        cmd->ResourceBarrier(5, sb);
        cmd->Close();
        ID3D12CommandList* l1[] = {cmd.Get()};
        queue->ExecuteCommandLists(1, l1);
        waitGpu();

        std::vector<uint16_t> outPx(static_cast<size_t>(W) * H * 4);
        auto readOutput = [&]() {
            uint8_t* p = nullptr;
            D3D12_RANGE rd{0, static_cast<SIZE_T>(rgbaBytes)};
            rbOut->Map(0, &rd, reinterpret_cast<void**>(&p));
            for (uint32_t y = 0; y < H; ++y) {
                std::memcpy(outPx.data() + static_cast<size_t>(y) * W * 4,
                            p + static_cast<size_t>(y) * rgbaPitch, W * 8);
            }
            D3D12_RANGE none{0, 0};
            rbOut->Unmap(0, &none);
        };

        auto benchCall = [&](auto&& fn, double& outMs) -> bool {
            alloc->Reset(); cmd->Reset(alloc.Get(), nullptr);
            for (int w = 0; w < 10; ++w) { if (!fn()) return false; }
            cmd->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
            for (int i = 0; i < resCfg.iters; ++i) { if (!fn()) return false; }
            cmd->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
            cmd->ResolveQueryData(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, qrb.Get(), 0);
            D3D12_RESOURCE_BARRIER b1 = transition(texOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            cmd->ResourceBarrier(1, &b1);
            D3D12_TEXTURE_COPY_LOCATION s{texOut.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            D3D12_TEXTURE_COPY_LOCATION d{}; d.pResource = rbOut.Get(); d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            d.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, 1, rgbaPitch};
            cmd->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
            D3D12_RESOURCE_BARRIER b2 = transition(texOut.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cmd->ResourceBarrier(1, &b2);
            cmd->Close();
            ID3D12CommandList* l[] = {cmd.Get()};
            queue->ExecuteCommandLists(1, l);
            waitGpu();
            uint64_t ts[2] = {};
            void* p = nullptr;
            D3D12_RANGE rd{0, 16};
            qrb->Map(0, &rd, &p);
            std::memcpy(ts, p, 16);
            D3D12_RANGE none{0, 0};
            qrb->Unmap(0, &none);
            outMs = (static_cast<double>(ts[1] - ts[0]) * 1000.0 / static_cast<double>(gpuFreq)) / resCfg.iters;
            readOutput();
            return true;
        };

        std::cout << std::left << std::setw(15) << "Scenario" << std::setw(19) << "Implementation"
                  << std::right << std::setw(10) << "GPU ms" << std::setw(10) << "Full MAE"
                  << std::setw(10) << "Int MAE" << std::setw(10) << "Mask d" << std::setw(10) << "UI d" << "\n";
        std::cout << std::string(84, '-') << "\n";

        for (const auto& sc : scenarios) {
            const Vec3 posB{sc.moveX, 0.0f, 0.0f};
            const CameraState camB{makeView(sc.yawDeg, sc.pitchDeg, posB), proj};
            std::vector<uint16_t> hudB; std::vector<float> depB;
            renderCamera(W, H, camB, posB, hudB, depB);
            const double unwarped = computeMae(W, hudA, hudB, 0, W, 0, H);

            WarpMatrixBuffer mats{};
            buildWarpMatrices(camB, camA, mats);
            void* mp = nullptr; D3D12_RANGE none{0, 0};
            matBuf->Map(0, &none, &mp);
            std::memcpy(mp, &mats, sizeof(mats));
            matBuf->Unmap(0, nullptr);

            const uint32_t ix0 = W / 12, ix1 = W * 3 / 4, iy0 = H / 10, iy1 = H * 7 / 10;
            auto printRow = [&](const char* impl, double ms) {
                const double maeFull = computeMae(W, outPx, hudB, 0, W, 0, H);
                const double maeInt  = computeMae(W, outPx, hudB, ix0, ix1, iy0, iy1);
                const double mErr    = computeMae(W, outPx, sc.deltaComposite ? bbA : hudA, mx0 + 4, mx1 - 4, my0 + 4, my1 - 4);
                const double uErr    = sc.deltaComposite ? computeMae(W, outPx, bbA, ux0 + 4, ux1 - 4, uy0 + 4, uy1 - 4) : 0.0;
                std::cout << std::left << std::setw(15) << sc.name << std::setw(19) << impl
                          << std::right << std::fixed
                          << std::setw(10) << std::setprecision(4) << ms
                          << std::setw(10) << std::setprecision(2) << maeFull
                          << std::setw(10) << maeInt
                          << std::setw(10) << mErr
                          << std::setw(10) << uErr << "\n";
            };

            std::cout << std::left << std::setw(15) << sc.name << std::setw(19) << "(unwarped)"
                      << std::right << std::setw(10) << "-" << std::setw(10) << std::fixed << std::setprecision(2) << unwarped
                      << std::setw(10) << "-" << std::setw(10) << "-" << std::setw(10) << "-" << "\n";

            if (ngxAvailable) {
                double ngxMs = 0.0;
                const bool ok = benchCall([&]() {
                    return ngx.eval(cmd.Get(), W, H, texHud.Get(), texDep.Get(), texOut.Get(),
                                    sc.deltaComposite ? texBb.Get() : nullptr,
                                    sc.deltaComposite ? texUi.Get() : nullptr,
                                    texMask.Get(), matBuf.Get(), true);
                }, ngxMs);
                if (ok) printRow("nvngx_latewarp", ngxMs);
            }

            Dx12WarpResources wr{texHud.Get(), texDep.Get(), texOut.Get(),
                                 sc.deltaComposite ? texBb.Get() : nullptr,
                                 sc.deltaComposite ? texUi.Get() : nullptr,
                                 texMask.Get(), nullptr};
            const char* names[3] = {"OR_Unwarped", "OR_EdgeDither", "OR_Inpaint"};
            const HoleFillMode modes[3] = {HoleFillMode::UnwarpedFallback, HoleFillMode::EdgeDither, HoleFillMode::NeighborInpaint};
            for (int m = 0; m < 3; ++m) {
                WarpDispatchConfig cfg{W, H, W, H, 42, camA, camB, {}};
                cfg.options.holeFillMode = modes[m];
                cfg.options.hasNoWarpMask = true;
                cfg.options.hasUi = sc.deltaComposite;
                cfg.options.compositeMode = sc.deltaComposite ? CompositeMode::BackbufferDelta : CompositeMode::Plain;
                const auto plan = planFrameWarp(cfg);
                if (plan.path == WarpPath::Gather && m > 0) continue; // Gather ignores hole-fill mode
                double ms = 0.0;
                if (benchCall([&]() {
                        WarpFrameToken tok{};
                        const bool ok = warp.record(cmd.Get(), plan, wr, nullptr, &tok);
                        if (ok) warp.retireFrame(tok); // Identical constants repeated in one command list
                        return ok;
                    }, ms)) {
                    printRow(plan.path == WarpPath::Gather ? "OR_Gather" : names[m], ms);
                }
            }
            std::cout << "\n";
        }
        ngx.releaseFeature();
        waitGpu();
        warp.shutdown();
    }

    ngx.shutdown();
    CloseHandle(fenceEvt);
    return 0;
}
