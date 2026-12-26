// Standalone real-GPU DX12 pre-input queue pacing benchmark and invariant verifier.
// Compares three scheduling modes across realistic variable GPU compute workloads:
//   Mode A: Uncapped back-to-back submission (baseline queue buildup)
//   Mode B: Fixed frame-cap only (post-submit/deadline cap, no pre-input GPU feedback lead)
//   Mode C: LatencyPacer closed-loop pre-input scheduling + Dx12QueueClock + WindowsDeadline
//
// CLI usage:
//   bench_dx12_pacer.exe [igpu] [frames=240] [hz=60]
// Exit codes:
//   0  - all benchmarks completed and hard invariants passed
//   77 - no suitable D3D12 hardware adapter available (skip)
//   1  - D3D12 error, timeout, or invariant failure

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "open_reflex/dx12_timing.hpp"
#include "open_reflex/latency_pacer.hpp"
#include "open_reflex/windows_deadline.hpp"

#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using open_reflex::Dx12QueueClock;
using open_reflex::LatencyPacer;
using open_reflex::WindowsDeadline;

namespace {

constexpr uint64_t kMs = 1000000ull;

constexpr char kWorkloadHlsl[] = R"(
RWStructuredBuffer<uint> gOut : register(u0);
cbuffer Params : register(b0) {
    uint iterations;
    uint seed;
    uint count;
    uint pad;
};
[numthreads(256, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= count) return;
    uint v = tid.x ^ seed;
    [loop]
    for (uint i = 0; i < iterations; ++i) {
        v = v * 1664525u + 1013904223u;
        v ^= (v >> 13);
    }
    gOut[tid.x] = v;
}
)";

struct WorkloadParams {
    uint32_t iterations;
    uint32_t seed;
    uint32_t count;
    uint32_t pad;
};

struct FrameSample {
    uint64_t inputNs = 0;
    uint64_t submitNs = 0;
    uint64_t gpuStartNs = 0;
    uint64_t gpuEndNs = 0;
    uint64_t retireCpuNs = 0;
    uint64_t frameIntervalNs = 0;
    uint32_t queueDepthAtSubmit = 0;
    bool timingAccepted = false;
};

struct ModeReport {
    std::string name;
    double targetHz = 0.0;
    size_t frames = 0;
    double wallMs = 0.0;
    double gpuBusyMs = 0.0;
    double gpuUtilPct = 0.0;
    double avgQueueDepth = 0.0;
    uint32_t maxQueueDepth = 0;
    double inputToGpuEndP50Ms = 0.0;
    double inputToGpuEndP95Ms = 0.0;
    double inputToGpuEndP99Ms = 0.0;
    double inputToRetireP95Ms = 0.0;
    double intervalMeanMs = 0.0;
    double intervalStdMs = 0.0;
    double intervalMaxJitterMs = 0.0;
    double gpuWorkMeanMs = 0.0;
    uint32_t acceptedTimings = 0;
    uint64_t gpuEpochResets = 0;
    bool needsRecalibration = false;
};

double percentileMs(std::vector<uint64_t> values, double pct)
{
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const double idx = (pct / 100.0) * static_cast<double>(values.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(idx));
    const size_t hi = std::min(lo + 1, values.size() - 1);
    const double t = idx - static_cast<double>(lo);
    const double ns = static_cast<double>(values[lo]) * (1.0 - t) +
                      static_cast<double>(values[hi]) * t;
    return ns * 1e-6;
}

double meanMs(const std::vector<uint64_t>& values)
{
    if (values.empty()) return 0.0;
    double sum = 0.0;
    for (uint64_t v : values) sum += static_cast<double>(v);
    return (sum / static_cast<double>(values.size())) * 1e-6;
}

double stdDevMs(const std::vector<uint64_t>& values, double mean)
{
    if (values.size() < 2) return 0.0;
    double acc = 0.0;
    for (uint64_t v : values) {
        const double d = static_cast<double>(v) * 1e-6 - mean;
        acc += d * d;
    }
    return std::sqrt(acc / static_cast<double>(values.size()));
}

void simulateCpuWork(const Dx12QueueClock& clock, uint64_t targetDurationNs)
{
    const uint64_t start = clock.nowNs();
    if (!start || !targetDurationNs) return;
    while (clock.nowNs() - start < targetDurationNs) {
        YieldProcessor();
    }
}

std::string wideToUtf8(const wchar_t* s)
{
    if (!s || !*s) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    return out;
}

struct GpuContext {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12RootSignature> rootSig;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> outputBuf;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12QueryHeap> queryHeap;
    ComPtr<ID3D12Resource> queryReadback;
    HANDLE fenceEvent = nullptr;
    uint64_t nextFenceValue = 1;
    uint64_t gpuFreq = 0;
    uint64_t cpuFreq = 0;
    uint32_t dispatchGroups = 256;
    std::string adapterName;

    static constexpr uint32_t kSlots = 4;
    struct Slot {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        uint64_t fenceValue = 0;
        uint64_t inputNs = 0;
        uint64_t submitNs = 0;
        uint32_t queueDepth = 0;
        size_t frameIdx = 0;
    };
    Slot slots[kSlots];

    ~GpuContext()
    {
        if (fenceEvent) CloseHandle(fenceEvent);
    }

    bool waitForFence(uint64_t value, DWORD timeoutMs = 10000) const
    {
        if (!fence || fence->GetCompletedValue() >= value) return true;
        if (fence->GetCompletedValue() == UINT64_MAX) return false;
        if (FAILED(fence->SetEventOnCompletion(value, fenceEvent))) return false;
        return WaitForSingleObject(fenceEvent, timeoutMs) == WAIT_OBJECT_0;
    }

    bool drain()
    {
        const uint64_t val = nextFenceValue++;
        if (FAILED(queue->Signal(fence.Get(), val))) return false;
        return waitForFence(val);
    }

    bool init(bool preferIgpu)
    {
        ComPtr<IDXGIFactory6> factory;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;

        const DXGI_GPU_PREFERENCE pref =
            preferIgpu ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                       : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
        for (UINT idx = 0;; ++idx) {
            ComPtr<IDXGIAdapter1> cand;
            if (factory->EnumAdapterByGpuPreference(idx, pref, IID_PPV_ARGS(&cand)) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(cand->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                continue;
            }
            ComPtr<ID3D12Device> dev;
            if (SUCCEEDED(D3D12CreateDevice(cand.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
                adapter = cand;
                device = dev;
                adapterName = wideToUtf8(desc.Description);
                break;
            }
        }
        if (!device) return false;

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return false;
        if (FAILED(queue->GetTimestampFrequency(&gpuFreq)) || !gpuFreq) return false;

        LARGE_INTEGER qpcFreq{};
        if (!QueryPerformanceFrequency(&qpcFreq) || qpcFreq.QuadPart <= 0) return false;
        cpuFreq = static_cast<uint64_t>(qpcFreq.QuadPart);

        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fenceEvent) return false;

        // Compile compute workload via d3dcompiler (no external DXC runtime dependency).
        ComPtr<ID3DBlob> csBlob, errBlob;
        HRESULT hr = D3DCompile(kWorkloadHlsl, std::strlen(kWorkloadHlsl), "workload.hlsl",
                                nullptr, nullptr, "main", "cs_5_0",
                                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &csBlob, &errBlob);
        if (FAILED(hr)) {
            if (errBlob) {
                std::cerr << "HLSL compile error: "
                          << static_cast<const char*>(errBlob->GetBufferPointer()) << std::endl;
            }
            return false;
        }

        // Root signature: 4 root constants (b0) + 1 root UAV (u0).
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 4;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[1].Descriptor.ShaderRegister = 0;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 2;
        rsDesc.pParameters = params;
        ComPtr<ID3DBlob> rsBlob, rsErr;
        if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr))) {
            return false;
        }
        if (FAILED(device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                               IID_PPV_ARGS(&rootSig)))) {
            return false;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = rootSig.Get();
        psoDesc.CS = {csBlob->GetBufferPointer(), csBlob->GetBufferSize()};
        if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso)))) return false;

        // Output buffer (256 threads * dispatchGroups uint32s).
        const uint64_t bufBytes = static_cast<uint64_t>(dispatchGroups) * 256ull * sizeof(uint32_t);
        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bufDesc{};
        bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufDesc.Width = bufBytes;
        bufDesc.Height = 1;
        bufDesc.DepthOrArraySize = 1;
        bufDesc.MipLevels = 1;
        bufDesc.SampleDesc.Count = 1;
        bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                                   D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&outputBuf)))) {
            return false;
        }

        // Timestamp query heap and readback buffer (2 timestamps per slot).
        D3D12_QUERY_HEAP_DESC qhDesc{};
        qhDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qhDesc.Count = kSlots * 2;
        if (FAILED(device->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(&queryHeap)))) return false;

        D3D12_HEAP_PROPERTIES readbackHeap{};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = kSlots * 2 * sizeof(uint64_t);
        rbDesc.Height = 1;
        rbDesc.DepthOrArraySize = 1;
        rbDesc.MipLevels = 1;
        rbDesc.SampleDesc.Count = 1;
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&queryReadback)))) {
            return false;
        }

        for (auto& s : slots) {
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                      IID_PPV_ARGS(&s.allocator))) ||
                FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 s.allocator.Get(), pso.Get(),
                                                 IID_PPV_ARGS(&s.list))) ||
                FAILED(s.list->Close())) {
                return false;
            }
        }
        return true;
    }

    bool submitSlot(uint32_t slotIdx, uint32_t iterations, uint32_t seed)
    {
        Slot& s = slots[slotIdx];
        if (FAILED(s.allocator->Reset()) || FAILED(s.list->Reset(s.allocator.Get(), pso.Get()))) {
            return false;
        }
        const uint32_t qBase = slotIdx * 2;
        s.list->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase);
        s.list->SetComputeRootSignature(rootSig.Get());
        WorkloadParams wp{iterations, seed, dispatchGroups * 256u, 0};
        s.list->SetComputeRoot32BitConstants(0, 4, &wp, 0);
        s.list->SetComputeRootUnorderedAccessView(1, outputBuf->GetGPUVirtualAddress());
        s.list->Dispatch(dispatchGroups, 1, 1);
        D3D12_RESOURCE_BARRIER uav{};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = outputBuf.Get();
        s.list->ResourceBarrier(1, &uav);
        s.list->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 1);
        s.list->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase, 2,
                                 queryReadback.Get(), qBase * sizeof(uint64_t));
        if (FAILED(s.list->Close())) return false;
        ID3D12CommandList* lists[] = {s.list.Get()};
        queue->ExecuteCommandLists(1, lists);
        s.fenceValue = nextFenceValue++;
        return SUCCEEDED(queue->Signal(fence.Get(), s.fenceValue));
    }

    bool readSlotTimestamps(uint32_t slotIdx, uint64_t& beginTicks, uint64_t& endTicks) const
    {
        const SIZE_T offset = static_cast<SIZE_T>(slotIdx) * 2 * sizeof(uint64_t);
        D3D12_RANGE range{offset, offset + 2 * sizeof(uint64_t)};
        void* data = nullptr;
        if (FAILED(queryReadback->Map(0, &range, &data)) || !data) return false;
        const auto* ticks = static_cast<const uint64_t*>(data) + (slotIdx * 2);
        beginTicks = ticks[0];
        endTicks = ticks[1];
        D3D12_RANGE none{};
        queryReadback->Unmap(0, &none);
        return endTicks > beginTicks;
    }

    // Calibrate iteration count so one dispatch takes approximately `targetMs` on this GPU.
    // Warm up GPU clocks first so Intel UHD / laptop dGPU turbo ramp doesn't skew calibration.
    uint32_t calibrateIterations(double targetMs)
    {
        for (int w = 0; w < 6; ++w) {
            if (!submitSlot(0, 2048, static_cast<uint32_t>(w))) break;
            if (!waitForFence(slots[0].fenceValue)) break;
        }
        uint32_t iters = 2048;
        for (int attempt = 0; attempt < 12; ++attempt) {
            // Take median of 3 dispatches to reject boost transitions and scheduler jitter.
            std::vector<double> samples;
            for (int s = 0; s < 3; ++s) {
                if (!submitSlot(0, iters, static_cast<uint32_t>(attempt * 4 + s))) return iters;
                if (!waitForFence(slots[0].fenceValue)) return iters;
                uint64_t b = 0, e = 0;
                if (!readSlotTimestamps(0, b, e)) return iters;
                samples.push_back(static_cast<double>(Dx12QueueClock::toNs(e - b, gpuFreq)) * 1e-6);
            }
            std::sort(samples.begin(), samples.end());
            const double actualMs = samples[1];
            if (actualMs < 0.05) {
                iters = std::min<uint32_t>(iters * 16u, 1u << 20);
                continue;
            }
            const double ratio = targetMs / actualMs;
            if (ratio >= 0.88 && ratio <= 1.12) return iters;
            const double next = std::clamp(static_cast<double>(iters) * ratio, 64.0, 2097152.0);
            iters = static_cast<uint32_t>(next);
        }
        return iters;
    }
};

enum class Mode {
    Uncapped,
    FixedCapOnly,
    ClosedLoopPreInput,
};

bool runMode(GpuContext& gpu, Mode mode, double targetHz, uint32_t baseIters,
             size_t warmupFrames, size_t measureFrames, ModeReport& out)
{
    if (!gpu.drain()) return false;

    Dx12QueueClock clock;
    if (!clock.calibrate(gpu.queue.Get())) return false;

    WindowsDeadline timer;
    LatencyPacer pacer;
    if (mode == Mode::FixedCapOnly || mode == Mode::ClosedLoopPreInput) {
        pacer.configure({targetHz, 4});
    } else {
        pacer.configure({0.0, 4});
    }

    const size_t totalFrames = warmupFrames + measureFrames;
    std::vector<FrameSample> samples(measureFrames);

    uint64_t submitted = 0;
    uint64_t retired = 0;
    uint64_t lastSubmitNs = 0;
    uint64_t lastSubmitMeasureNs = 0;
    uint64_t wallStartNs = 0;
    uint64_t wallEndNs = 0;
    uint32_t accepted = 0;

    auto retireReady = [&](bool waitOne) -> bool {
        const uint64_t completed = gpu.fence->GetCompletedValue();
        if (completed == UINT64_MAX) return false;
        if (waitOne && retired < submitted) {
            const uint32_t sIdx = static_cast<uint32_t>(retired % GpuContext::kSlots);
            if (!gpu.waitForFence(gpu.slots[sIdx].fenceValue)) return false;
        }
        const uint64_t nowCompleted = gpu.fence->GetCompletedValue();
        if (nowCompleted == UINT64_MAX) return false;
        while (retired < submitted) {
            const uint32_t sIdx = static_cast<uint32_t>(retired % GpuContext::kSlots);
            const auto& slot = gpu.slots[sIdx];
            if (slot.fenceValue > nowCompleted) break;

            uint64_t beginTicks = 0, endTicks = 0;
            const bool haveTicks = gpu.readSlotTimestamps(sIdx, beginTicks, endTicks);
            const uint64_t retireNs = clock.nowNs();
            bool recOk = false;
            if (haveTicks) {
                recOk = clock.record(pacer, slot.inputNs, slot.submitNs, beginTicks, endTicks);
            }
            if (slot.frameIdx >= warmupFrames && slot.frameIdx < totalFrames) {
                auto& dst = samples[slot.frameIdx - warmupFrames];
                dst.retireCpuNs = retireNs;
                dst.timingAccepted = recOk;
                if (haveTicks) {
                    const uint64_t durNs = Dx12QueueClock::toNs(endTicks - beginTicks, gpu.gpuFreq);
                    dst.gpuStartNs = slot.submitNs; // relative duration basis if skew adjusted
                    dst.gpuEndNs = 0;
                    // Reconstruct calibrated gpuEndNs using the clock's origin for reporting.
                    LARGE_INTEGER qpcFreq{};
                    QueryPerformanceFrequency(&qpcFreq);
                    uint64_t gpuOrig = 0, cpuOrig = 0;
                    if (SUCCEEDED(gpu.queue->GetClockCalibration(&gpuOrig, &cpuOrig)) &&
                        qpcFreq.QuadPart > 0) {
                        const uint64_t originNs = Dx12QueueClock::toNs(cpuOrig, gpu.cpuFreq);
                        const uint64_t bNs = beginTicks >= gpuOrig
                                                 ? originNs + Dx12QueueClock::toNs(beginTicks - gpuOrig, gpu.gpuFreq)
                                                 : originNs - Dx12QueueClock::toNs(gpuOrig - beginTicks, gpu.gpuFreq);
                        dst.gpuStartNs = bNs;
                        dst.gpuEndNs = bNs + durNs;
                    }
                    if (dst.gpuEndNs == 0) {
                        dst.gpuEndNs = slot.submitNs + durNs;
                    }
                }
                if (recOk) ++accepted;
            }
            ++retired;
        }
        return true;
    };

    const uint64_t loopGuardStart = clock.nowNs();
    while (retired < totalFrames) {
        if (clock.nowNs() - loopGuardStart > 60000ull * kMs) {
            std::cerr << "Benchmark timeout waiting for frames" << std::endl;
            return false;
        }
        if (!retireReady(false)) return false;

        if (submitted >= totalFrames) {
            if (retired < submitted && !retireReady(true)) return false;
            continue;
        }

        const uint32_t pending = static_cast<uint32_t>(submitted - retired);
        if (pending >= GpuContext::kSlots) {
            if (!retireReady(true)) return false;
            continue;
        }

        const uint64_t nowBeforeWait = clock.nowNs();
        if (mode == Mode::ClosedLoopPreInput) {
            uint64_t waitNs = pacer.computeSimulationWaitNs(nowBeforeWait, {pending, lastSubmitNs});
            if (waitNs > 0) {
                if (pending >= 2) {
                    if (!retireReady(true)) return false;
                } else {
                    waitNs = std::min<uint64_t>(waitNs, 100ull * kMs);
                    timer.waitUntil(nowBeforeWait + waitNs, [&]() { return clock.nowNs(); }, 250000ull);
                    if (!retireReady(false)) return false;
                }
            }
        } else if (mode == Mode::FixedCapOnly) {
            const uint64_t waitNs = pacer.computeWaitNs(nowBeforeWait);
            if (waitNs > 0) {
                timer.waitUntil(nowBeforeWait + waitNs, [&]() { return clock.nowNs(); }, 250000ull);
                if (!retireReady(false)) return false;
            }
        }

        // Sample input right before simulated CPU work.
        const uint64_t inputNs = clock.nowNs();
        if (submitted == warmupFrames) {
            wallStartNs = inputNs;
        }

        // Variable CPU work (~1.5 ms nominal, occasional 3.0 ms spike).
        const uint64_t cpuWorkNs = (submitted % 19 == 7) ? 3000000ull : 1500000ull;
        simulateCpuWork(clock, cpuWorkNs);

        // Variable GPU load (~92%..108% of baseIters, occasional spike to 120%).
        double scale = 0.92 + 0.04 * static_cast<double>(submitted % 5);
        if (submitted % 23 == 11) scale = 1.20;
        const uint32_t frameIters = std::max<uint32_t>(
            64u, static_cast<uint32_t>(static_cast<double>(baseIters) * scale));

        const uint32_t sIdx = static_cast<uint32_t>(submitted % GpuContext::kSlots);
        const uint32_t depthAtSubmit = static_cast<uint32_t>(submitted - retired);
        const uint64_t submitNs = clock.nowNs();

        auto& slot = gpu.slots[sIdx];
        slot.inputNs = inputNs;
        slot.submitNs = submitNs;
        slot.queueDepth = depthAtSubmit;
        slot.frameIdx = static_cast<size_t>(submitted);

        if (!gpu.submitSlot(sIdx, frameIters, static_cast<uint32_t>(submitted + 1))) {
            return false;
        }
        pacer.recordFrame(submitNs);
        lastSubmitNs = submitNs;

        if (submitted >= warmupFrames) {
            auto& dst = samples[submitted - warmupFrames];
            dst.inputNs = inputNs;
            dst.submitNs = submitNs;
            dst.queueDepthAtSubmit = depthAtSubmit;
            if (lastSubmitMeasureNs > 0) {
                dst.frameIntervalNs = submitNs - lastSubmitMeasureNs;
            }
            lastSubmitMeasureNs = submitNs;
        }
        ++submitted;
    }

    wallEndNs = clock.nowNs();
    // Re-check clock calibration after warmup/mode completes before resetting loop.
    const bool finalNeedsRecal = clock.needsRecalibration();
    // Wait out any remaining queued work cleanly.
    if (!gpu.drain()) return false;

    // Aggregate metrics.
    std::vector<uint64_t> inputToGpuEnd;
    std::vector<uint64_t> inputToRetire;
    std::vector<uint64_t> intervals;
    std::vector<uint64_t> gpuWorks;
    inputToGpuEnd.reserve(measureFrames);
    inputToRetire.reserve(measureFrames);
    intervals.reserve(measureFrames);
    gpuWorks.reserve(measureFrames);

    uint64_t totalGpuNs = 0;
    double depthSum = 0.0;
    uint32_t maxDepth = 0;
    double maxJitterMs = 0.0;
    const double targetPeriodMs = targetHz > 0.0 ? (1000.0 / targetHz) : 0.0;

    for (size_t i = 0; i < measureFrames; ++i) {
        const auto& s = samples[i];
        depthSum += static_cast<double>(s.queueDepthAtSubmit);
        maxDepth = std::max(maxDepth, s.queueDepthAtSubmit);
        if (s.gpuEndNs > s.gpuStartNs) {
            const uint64_t workNs = s.gpuEndNs - s.gpuStartNs;
            gpuWorks.push_back(workNs);
            totalGpuNs += workNs;
        }
        if (s.gpuEndNs > s.inputNs && s.gpuEndNs - s.inputNs < 2000ull * kMs) {
            inputToGpuEnd.push_back(s.gpuEndNs - s.inputNs);
        }
        if (s.retireCpuNs > s.inputNs && s.retireCpuNs - s.inputNs < 2000ull * kMs) {
            inputToRetire.push_back(s.retireCpuNs - s.inputNs);
        }
        if (i > 0 && s.frameIntervalNs > 0) {
            intervals.push_back(s.frameIntervalNs);
            if (targetPeriodMs > 0.0) {
                const double j = std::fabs(static_cast<double>(s.frameIntervalNs) * 1e-6 - targetPeriodMs);
                maxJitterMs = std::max(maxJitterMs, j);
            }
        }
    }

    out = {};
    out.name = mode == Mode::Uncapped
                   ? "A:Uncapped"
                   : (mode == Mode::FixedCapOnly ? "B:FixedCap" : "C:PreInput");
    out.targetHz = targetHz;
    out.frames = measureFrames;
    out.wallMs = wallEndNs > wallStartNs ? static_cast<double>(wallEndNs - wallStartNs) * 1e-6 : 0.0;
    out.gpuBusyMs = static_cast<double>(totalGpuNs) * 1e-6;
    out.gpuUtilPct = out.wallMs > 0.0 ? std::min(100.0, 100.0 * out.gpuBusyMs / out.wallMs) : 0.0;
    out.avgQueueDepth = measureFrames ? depthSum / static_cast<double>(measureFrames) : 0.0;
    out.maxQueueDepth = maxDepth;
    out.inputToGpuEndP50Ms = percentileMs(inputToGpuEnd, 50.0);
    out.inputToGpuEndP95Ms = percentileMs(inputToGpuEnd, 95.0);
    out.inputToGpuEndP99Ms = percentileMs(inputToGpuEnd, 99.0);
    out.inputToRetireP95Ms = percentileMs(inputToRetire, 95.0);
    out.intervalMeanMs = meanMs(intervals);
    out.intervalStdMs = stdDevMs(intervals, out.intervalMeanMs);
    out.intervalMaxJitterMs = maxJitterMs;
    out.gpuWorkMeanMs = meanMs(gpuWorks);
    out.acceptedTimings = accepted;
    out.gpuEpochResets = pacer.gpuEpochResets();
    out.needsRecalibration = finalNeedsRecal;
    return true;
}

void printReport(const ModeReport& r)
{
    std::cout << std::fixed << std::setprecision(2)
              << "  " << std::left << std::setw(11) << r.name
              << " | Q(avg/max)=" << r.avgQueueDepth << "/" << r.maxQueueDepth
              << " | GPU=" << std::setw(5) << r.gpuUtilPct << "% (" << r.gpuWorkMeanMs << "ms)"
              << " | Lat(p50/p95/p99)=" << r.inputToGpuEndP50Ms << "/"
              << r.inputToGpuEndP95Ms << "/" << r.inputToGpuEndP99Ms << " ms"
              << " | RetP95=" << r.inputToRetireP95Ms << " ms"
              << " | Int(mean/std/maxJ)=" << r.intervalMeanMs << "/"
              << r.intervalStdMs << "/" << r.intervalMaxJitterMs << " ms"
              << " | acc=" << r.acceptedTimings << "/" << r.frames
              << " rst=" << r.gpuEpochResets
              << " recal=" << (r.needsRecalibration ? 1 : 0)
              << std::endl;
}

} // namespace

int main(int argc, char** argv)
{
    bool preferIgpu = false;
    size_t measureFrames = 240;
    std::vector<double> rates = {60.0, 60000.0 / 1001.0};

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "igpu") {
            preferIgpu = true;
        } else if (arg.rfind("frames=", 0) == 0) {
            const int n = std::atoi(arg.c_str() + 7);
            if (n >= 32 && n <= 2000) measureFrames = static_cast<size_t>(n);
        } else if (arg.rfind("hz=", 0) == 0) {
            const double hz = std::atof(arg.c_str() + 3);
            if (std::isfinite(hz) && hz >= 24.0 && hz <= 360.0) {
                rates = {hz};
            }
        }
    }

    GpuContext gpu;
    if (!gpu.init(preferIgpu)) {
        std::cout << "bench_dx12_pacer: no suitable D3D12 hardware adapter found (skip)." << std::endl;
        return 77;
    }

    std::cout << "bench_dx12_pacer: adapter=\"" << gpu.adapterName
              << "\" gpuFreq=" << gpu.gpuFreq
              << " cpuFreq=" << gpu.cpuFreq
              << " frames=" << measureFrames << std::endl;

    // Target GPU work near ~85% of a 60 Hz frame (~14.2 ms) so Mode A builds a deep
    // GPU-bound queue while Mode B/C can cleanly pace at 60 / 59.94 Hz.
    // On slower iGPUs or fast dGPUs, calibrateIterations automatically scales to hit ~14.2 ms.
    int failed = 0;
    for (double hz : rates) {
    const double periodMs = 1000.0 / hz;
    const double targetGpuMs = periodMs * 0.85;
        const uint32_t baseIters = gpu.calibrateIterations(targetGpuMs);

        std::cout << "\n=== Target " << std::fixed << std::setprecision(2) << hz
                  << " Hz (period " << periodMs << " ms, target GPU ~" << targetGpuMs
                  << " ms, iters=" << baseIters << ") ===" << std::endl;

        ModeReport repA{}, repB{}, repC{};
        if (!runMode(gpu, Mode::Uncapped, hz, baseIters, 16, measureFrames, repA) ||
            !runMode(gpu, Mode::FixedCapOnly, hz, baseIters, 16, measureFrames, repB) ||
            !runMode(gpu, Mode::ClosedLoopPreInput, hz, baseIters, 16, measureFrames, repC)) {
            std::cerr << "FAIL: D3D12 benchmark execution error." << std::endl;
            return 1;
        }

        printReport(repA);
        printReport(repB);
        printReport(repC);

        // Hard invariant checks.
        auto checkInv = [&failed](bool cond, const char* msg) {
            if (!cond) {
                std::cerr << "FAIL INVARIANT: " << msg << std::endl;
                ++failed;
            }
        };

        checkInv(repC.acceptedTimings >= measureFrames * 9 / 10,
                 "Mode C accepted >= 90% of calibrated GPU timings");
        checkInv(!repC.needsRecalibration,
                 "Mode C clock remained calibrated (needsRecalibration == false)");
        checkInv(repC.gpuEpochResets == 0,
                 "Mode C had zero unexpected GPU epoch resets");
        checkInv(repC.inputToGpuEndP95Ms < repA.inputToGpuEndP95Ms,
                 "Mode C p95 input-to-GPU-finish latency strictly lower than Mode A (uncapped)");
        checkInv(repC.avgQueueDepth <= 1.25 && repC.maxQueueDepth <= 2,
                 "Mode C bounded queue depth (avg <= 1.25, max <= 2)");
        // Note: LatencyPacer::recordFrame() is invoked at submitNs in Mode C, so the fixed-cap
        // grid paces the *submit* time. When GPU work is ~0.85 * period and CPU work is ~1.5 ms,
        // Mode C's average interval tracks max(targetPeriod, gpuWork) within hardware boost drift.
        const double expectedFloorMs = std::min(periodMs, repC.gpuWorkMeanMs);
        checkInv(repC.intervalMeanMs >= expectedFloorMs * 0.90 &&
                     repC.intervalMeanMs <= std::max(periodMs, repC.gpuWorkMeanMs) * 1.25,
                 "Mode C mean frame interval matches target/workload period");
    }

    if (failed == 0) {
        std::cout << "\nbench_dx12_pacer: PASS (all invariants verified)." << std::endl;
        return 0;
    }
    std::cout << "\nbench_dx12_pacer: FAIL (" << failed << " invariant violation(s))." << std::endl;
    return 1;
}
