#include "open_reflex/latewarp_provider_vk.h"
#include "open_reflex/math.hpp"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#if defined(_WIN32)
#   ifndef WIN32_LEAN_AND_MEAN
#       define WIN32_LEAN_AND_MEAN
#   endif
#   ifndef NOMINMAX
#       define NOMINMAX
#   endif
#   include <windows.h>
#else
#   include <dlfcn.h>
#endif

#ifndef OPEN_REFLEX_SPV_DIR
#   define OPEN_REFLEX_SPV_DIR "shaders"
#endif

using namespace open_reflex;

namespace {

constexpr uint32_t kWidth = 640;
constexpr uint32_t kHeight = 360;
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
    const uint32_t mant = bits & 0x7FFFFFu;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

std::vector<uint32_t> loadSpirv(const std::string& path)
{
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};
    const auto sz = f.tellg();
    if (sz <= 0 || (sz % 4) != 0) return {};
    std::vector<uint32_t> words(static_cast<size_t>(sz) / 4);
    f.seekg(0, std::ios::beg);
    f.read(reinterpret_cast<char*>(words.data()), sz);
    return words;
}

std::string resolveSpvDir(int argc, char** argv)
{
    if (argc > 1 && argv[1] && argv[1][0] != '\0') {
        return argv[1];
    }
    const std::string configured = OPEN_REFLEX_SPV_DIR;
    if (!loadSpirv(configured + "/latewarp_gather.comp.spv").empty()) {
        return configured;
    }
#if defined(_WIN32)
    wchar_t exePath[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::wstring ws(exePath, len);
        const size_t slash = ws.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            const std::wstring wdir = ws.substr(0, slash);
            const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, wdir.c_str(),
                                                    static_cast<int>(wdir.size()),
                                                    nullptr, 0, nullptr, nullptr);
            if (utf8Len > 0) {
                std::string dir(static_cast<size_t>(utf8Len), '\0');
                WideCharToMultiByte(CP_UTF8, 0, wdir.c_str(),
                                    static_cast<int>(wdir.size()),
                                    dir.data(), utf8Len, nullptr, nullptr);
                if (!loadSpirv(dir + "/shaders/latewarp_gather.comp.spv").empty()) {
                    return dir + "/shaders";
                }
            }
        }
    }
#endif
    return configured;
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
    rotY.m = {
         cy, 0, sy, 0,
          0, 1,  0, 0,
        -sy, 0, cy, 0,
          0, 0,  0, 1
    };
    Mat4 rotX{};
    rotX.m = {
        1,   0,  0, 0,
        0,  cp, sp, 0,
        0, -sp, cp, 0,
        0,   0,  0, 1
    };
    Mat4 trans{};
    trans.m[12] = -pos.x;
    trans.m[13] = -pos.y;
    trans.m[14] = -pos.z;
    return multiply(multiply(trans, rotY), rotX);
}

struct SceneSample {
    float r = 0, g = 0, b = 0;
    float depth = 0; // reversed-Z [0, 1]
};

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
        const float hx = orig.x + dir.x * t;
        const float hz = orig.z + dir.z * t;
        const int checker = ((static_cast<int>(std::floor(hx * 0.8f)) +
                              static_cast<int>(std::floor(hz * 0.8f))) & 1);
        const float shade = checker ? 0.72f : 0.28f;
        const float fog = std::clamp(t / 45.0f, 0.0f, 1.0f);
        consider(t,
                 shade * (1.0f - fog) + 0.18f * fog,
                 (shade * 0.96f) * (1.0f - fog) + 0.25f * fog,
                 (shade * 0.90f) * (1.0f - fog) + 0.38f * fog);
    }

    if (dir.z > 1e-5f) {
        const float t = (14.0f - orig.z) / dir.z;
        const float hx = orig.x + dir.x * t;
        const float hy = orig.y + dir.y * t;
        const int grid = ((static_cast<int>(std::floor(hx * 0.6f)) +
                           static_cast<int>(std::floor(hy * 0.6f))) & 1);
        consider(t, grid ? 0.78f : 0.34f, grid ? 0.56f : 0.38f, grid ? 0.36f : 0.52f);
    }

    auto hitAABB = [&](Vec3 bmin, Vec3 bmax, float cr, float cg, float cb) {
        float tmin = kNear;
        float tmax = bestT;
        for (int axis = 0; axis < 3; ++axis) {
            const float o = (axis == 0) ? orig.x : (axis == 1 ? orig.y : orig.z);
            const float d = (axis == 0) ? dir.x  : (axis == 1 ? dir.y  : dir.z);
            const float mn = (axis == 0) ? bmin.x : (axis == 1 ? bmin.y : bmin.z);
            const float mx = (axis == 0) ? bmax.x : (axis == 1 ? bmax.y : bmax.z);
            if (std::fabs(d) < 1e-6f) {
                if (o < mn || o > mx) return;
            } else {
                float t0 = (mn - o) / d;
                float t1 = (mx - o) / d;
                if (t0 > t1) std::swap(t0, t1);
                tmin = std::max(tmin, t0);
                tmax = std::min(tmax, t1);
                if (tmin > tmax) return;
            }
        }
        const float hx = orig.x + dir.x * tmin;
        const float hy = orig.y + dir.y * tmin;
        const float stripe = (std::sin(hy * 6.0f + hx * 4.0f) > 0.0f) ? 1.0f : 0.7f;
        consider(tmin, cr * stripe, cg * stripe, cb * stripe);
    };

    hitAABB({-1.1f, -2.0f, 3.8f}, {0.3f, 1.4f, 5.2f}, 0.85f, 0.25f, 0.20f);
    hitAABB({ 1.4f, -2.0f, 6.5f}, {2.6f, 0.9f, 7.8f}, 0.20f, 0.75f, 0.45f);
    return best;
}

void renderCamera(const CameraState& cam, Vec3 camPos,
                  std::vector<uint16_t>& outRgba16f,
                  std::vector<float>& outDepth)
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
            Vec3 dir{
                farW.x / farW.w - camPos.x,
                farW.y / farW.w - camPos.y,
                farW.z / farW.w - camPos.z
            };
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

uint32_t findMemType(const VkPhysicalDeviceMemoryProperties& props, uint32_t bits, VkMemoryPropertyFlags flags)
{
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) != 0u && (props.memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    return UINT32_MAX;
}

struct GpuImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
};

struct GpuBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
};

} // namespace

int main(int argc, char** argv)
{
    CHECK(OpenReflex_LatewarpVk_GetVersion() == OPEN_REFLEX_PROVIDER_VK_ABI_VERSION);

#if defined(_WIN32)
    const auto closeLibrary = [](void* library) { FreeLibrary(static_cast<HMODULE>(library)); };
    const auto symbol = [](void* library, const char* name) {
        return GetProcAddress(static_cast<HMODULE>(library), name);
    };
    std::unique_ptr<void, decltype(closeLibrary)> loader(LoadLibraryA("vulkan-1.dll"), closeLibrary);
#else
    const auto closeLibrary = [](void* library) { dlclose(library); };
    const auto symbol = [](void* library, const char* name) { return dlsym(library, name); };
#   if defined(__ANDROID__)
    constexpr const char* libraryName = "libvulkan.so";
#   else
    constexpr const char* libraryName = "libvulkan.so.1";
#   endif
    std::unique_ptr<void, decltype(closeLibrary)> loader(dlopen(libraryName, RTLD_NOW | RTLD_LOCAL), closeLibrary);
#endif
    if (!loader) {
        std::cout << "SKIP: Vulkan loader not found." << std::endl;
        return 77;
    }

    const auto getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        symbol(loader.get(), "vkGetInstanceProcAddr"));
    if (!getInstanceProcAddr) {
        std::cout << "SKIP: vkGetInstanceProcAddr missing." << std::endl;
        return 77;
    }
    const auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(
        getInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
    const auto enumerateVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        getInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
    uint32_t loaderVersion = VK_API_VERSION_1_0;
    if (!createInstance || !enumerateVersion || enumerateVersion(&loaderVersion) != VK_SUCCESS ||
        loaderVersion < VK_API_VERSION_1_1) {
        std::cout << "SKIP: Vulkan 1.1+ loader required." << std::endl;
        return 77;
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.apiVersion = std::min(loaderVersion, VK_API_VERSION_1_2);
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &appInfo;
    VkInstance instance = VK_NULL_HANDLE;
    if (createInstance(&ici, nullptr, &instance) != VK_SUCCESS) {
        std::cout << "SKIP: vkCreateInstance failed." << std::endl;
        return 77;
    }

    const auto instProc = [&](const char* name) { return getInstanceProcAddr(instance, name); };
    const auto vkDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(instProc("vkDestroyInstance"));
    const auto vkEnumPhys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(instProc("vkEnumeratePhysicalDevices"));
    const auto vkGetPhysProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(instProc("vkGetPhysicalDeviceProperties"));
    const auto vkGetPhysQ = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(instProc("vkGetPhysicalDeviceQueueFamilyProperties"));
    const auto vkGetPhysMem = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(instProc("vkGetPhysicalDeviceMemoryProperties"));
    const auto vkGetPhysFeats2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(instProc("vkGetPhysicalDeviceFeatures2"));
    const auto vkCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(instProc("vkCreateDevice"));
    const auto vkGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(instProc("vkGetDeviceProcAddr"));

    uint32_t gpuCount = 0;
    vkEnumPhys(instance, &gpuCount, nullptr);
    if (gpuCount == 0) {
        std::cout << "SKIP: No Vulkan GPUs available." << std::endl;
        vkDestroyInstance(instance, nullptr);
        return 77;
    }
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    vkEnumPhys(instance, &gpuCount, gpus.data());

    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    uint32_t queueFamily = UINT32_MAX;
    bool gpuHasI64Atomics = false;
    VkPhysicalDeviceProperties gpuProps{};
    for (int pass = 0; pass < 2 && !gpu; ++pass) {
        const bool requireI64 = (pass == 0);
        for (auto candidate : gpus) {
            VkPhysicalDeviceShaderAtomicInt64Features i64{};
            i64.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES;
            VkPhysicalDeviceFeatures2 feats{};
            feats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            VkPhysicalDeviceProperties props{};
            vkGetPhysProps(candidate, &props);
            if (props.apiVersion < VK_API_VERSION_1_1) continue;
            if (appInfo.apiVersion >= VK_API_VERSION_1_2 && props.apiVersion >= VK_API_VERSION_1_2) {
                feats.pNext = &i64;
            }
            vkGetPhysFeats2(candidate, &feats);
            if (requireI64 && !i64.shaderBufferInt64Atomics) continue;
            uint32_t qCount = 0;
            vkGetPhysQ(candidate, &qCount, nullptr);
            std::vector<VkQueueFamilyProperties> qProps(qCount);
            vkGetPhysQ(candidate, &qCount, qProps.data());
            for (uint32_t q = 0; q < qCount; ++q) {
                if (qProps[q].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                    gpu = candidate;
                    queueFamily = q;
                    gpuHasI64Atomics = (i64.shaderBufferInt64Atomics == VK_TRUE);
                    gpuProps = props;
                    break;
                }
            }
            if (gpu) break;
        }
    }
    if (!gpu) {
        std::cout << "SKIP: No Vulkan compute GPU available." << std::endl;
        vkDestroyInstance(instance, nullptr);
        return 77;
    }

    const std::string spvDir = resolveSpvDir(argc, argv);
    const auto gatherSpv = loadSpirv(spvDir + "/latewarp_gather.comp.spv");
    const auto scatterSpv = loadSpirv(spvDir + "/latewarp_scatter.comp.spv");
    const auto resolveSpv = loadSpirv(spvDir + "/latewarp_resolve.comp.spv");
    const auto s32DepthSpv = loadSpirv(spvDir + "/latewarp_scatter32_depth.comp.spv");
    const auto s32CoordSpv = loadSpirv(spvDir + "/latewarp_scatter32_coord.comp.spv");
    const auto r32Spv = loadSpirv(spvDir + "/latewarp_resolve32.comp.spv");
    if (gatherSpv.empty() || scatterSpv.empty() || resolveSpv.empty() ||
        s32DepthSpv.empty() || s32CoordSpv.empty() || r32Spv.empty()) {
        std::cerr << "FAIL: Missing SPIR-V shaders in " << spvDir << std::endl;
        vkDestroyInstance(instance, nullptr);
        return 1;
    }

    std::cout << "=== Open Reflex Vulkan C Provider ABI GPU Test (" << kWidth << "x" << kHeight << ") ===" << std::endl;
    std::cout << "GPU: " << gpuProps.deviceName
              << " | int64Atomics=" << (gpuHasI64Atomics ? "YES" : "NO")
              << " | spvDir=" << spvDir << std::endl;

    float qPrio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &qPrio;

    VkPhysicalDeviceVulkan12Features vk12{};
    vk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    vk12.shaderBufferInt64Atomics = gpuHasI64Atomics ? VK_TRUE : VK_FALSE;
    VkPhysicalDeviceFeatures coreFeats{};
    coreFeats.shaderInt64 = gpuHasI64Atomics ? VK_TRUE : VK_FALSE;

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = gpuHasI64Atomics ? &vk12 : nullptr;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &coreFeats;

    VkDevice device = VK_NULL_HANDLE;
    if (vkCreateDevice(gpu, &dci, nullptr, &device) != VK_SUCCESS) {
        std::cerr << "FAIL: vkCreateDevice failed" << std::endl;
        vkDestroyInstance(instance, nullptr);
        return 1;
    }

    auto gdpa = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(vkGetDeviceProcAddr(device, name));
    };
    PFN_vkDestroyDevice pDestroyDevice = nullptr;
    PFN_vkGetDeviceQueue pGetQueue = nullptr;
    PFN_vkCreateCommandPool pCreatePool = nullptr;
    PFN_vkDestroyCommandPool pDestroyPool = nullptr;
    PFN_vkAllocateCommandBuffers pAllocCmd = nullptr;
    PFN_vkBeginCommandBuffer pBeginCmd = nullptr;
    PFN_vkEndCommandBuffer pEndCmd = nullptr;
    PFN_vkResetCommandBuffer pResetCmd = nullptr;
    PFN_vkCreateFence pCreateFence = nullptr;
    PFN_vkDestroyFence pDestroyFence = nullptr;
    PFN_vkWaitForFences pWaitFences = nullptr;
    PFN_vkResetFences pResetFences = nullptr;
    PFN_vkQueueSubmit pSubmit = nullptr;
    PFN_vkQueueWaitIdle pWaitIdle = nullptr;
    PFN_vkCreateImage pCreateImage = nullptr;
    PFN_vkDestroyImage pDestroyImage = nullptr;
    PFN_vkCreateImageView pCreateView = nullptr;
    PFN_vkDestroyImageView pDestroyView = nullptr;
    PFN_vkGetImageMemoryRequirements pGetImgReq = nullptr;
    PFN_vkCreateBuffer pCreateBuf = nullptr;
    PFN_vkDestroyBuffer pDestroyBuf = nullptr;
    PFN_vkGetBufferMemoryRequirements pGetBufReq = nullptr;
    PFN_vkAllocateMemory pAllocMem = nullptr;
    PFN_vkFreeMemory pFreeMem = nullptr;
    PFN_vkBindImageMemory pBindImg = nullptr;
    PFN_vkBindBufferMemory pBindBuf = nullptr;
    PFN_vkMapMemory pMap = nullptr;
    PFN_vkUnmapMemory pUnmap = nullptr;
    PFN_vkCmdPipelineBarrier pBarrier = nullptr;
    PFN_vkCmdCopyBufferToImage pCopyBufToImg = nullptr;
    PFN_vkCmdCopyImageToBuffer pCopyImgToBuf = nullptr;

    gdpa(pDestroyDevice, "vkDestroyDevice");
    gdpa(pGetQueue, "vkGetDeviceQueue");
    gdpa(pCreatePool, "vkCreateCommandPool");
    gdpa(pDestroyPool, "vkDestroyCommandPool");
    gdpa(pAllocCmd, "vkAllocateCommandBuffers");
    gdpa(pBeginCmd, "vkBeginCommandBuffer");
    gdpa(pEndCmd, "vkEndCommandBuffer");
    gdpa(pResetCmd, "vkResetCommandBuffer");
    gdpa(pCreateFence, "vkCreateFence");
    gdpa(pDestroyFence, "vkDestroyFence");
    gdpa(pWaitFences, "vkWaitForFences");
    gdpa(pResetFences, "vkResetFences");
    gdpa(pSubmit, "vkQueueSubmit");
    gdpa(pWaitIdle, "vkQueueWaitIdle");
    gdpa(pCreateImage, "vkCreateImage");
    gdpa(pDestroyImage, "vkDestroyImage");
    gdpa(pCreateView, "vkCreateImageView");
    gdpa(pDestroyView, "vkDestroyImageView");
    gdpa(pGetImgReq, "vkGetImageMemoryRequirements");
    gdpa(pCreateBuf, "vkCreateBuffer");
    gdpa(pDestroyBuf, "vkDestroyBuffer");
    gdpa(pGetBufReq, "vkGetBufferMemoryRequirements");
    gdpa(pAllocMem, "vkAllocateMemory");
    gdpa(pFreeMem, "vkFreeMemory");
    gdpa(pBindImg, "vkBindImageMemory");
    gdpa(pBindBuf, "vkBindBufferMemory");
    gdpa(pMap, "vkMapMemory");
    gdpa(pUnmap, "vkUnmapMemory");
    gdpa(pBarrier, "vkCmdPipelineBarrier");
    gdpa(pCopyBufToImg, "vkCmdCopyBufferToImage");
    gdpa(pCopyImgToBuf, "vkCmdCopyImageToBuffer");

    VkQueue queue = VK_NULL_HANDLE;
    pGetQueue(device, queueFamily, 0, &queue);

    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.queueFamilyIndex = queueFamily;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    CHECK(pCreatePool(device, &cpci, nullptr, &cmdPool) == VK_SUCCESS);

    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    CHECK(pAllocCmd(device, &cbai, &cmd) == VK_SUCCESS);

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    CHECK(pCreateFence(device, &fci, nullptr, &fence) == VK_SUCCESS);

    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysMem(gpu, &memProps);

    auto makeBuf = [&](VkDeviceSize size, VkBufferUsageFlags usage, GpuBuffer& b) {
        b.size = size;
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = size;
        bci.usage = usage;
        CHECK(pCreateBuf(device, &bci, nullptr, &b.buffer) == VK_SUCCESS);
        VkMemoryRequirements req{};
        pGetBufReq(device, b.buffer, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = findMemType(memProps, req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        CHECK(pAllocMem(device, &ai, nullptr, &b.memory) == VK_SUCCESS);
        CHECK(pBindBuf(device, b.buffer, b.memory, 0) == VK_SUCCESS);
        CHECK(pMap(device, b.memory, 0, size, 0, &b.mapped) == VK_SUCCESS);
    };

    auto makeImg = [&](VkFormat fmt, VkImageUsageFlags usage, GpuImage& img) {
        VkImageCreateInfo ici2{};
        ici2.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici2.imageType = VK_IMAGE_TYPE_2D;
        ici2.format = fmt;
        ici2.extent = {kWidth, kHeight, 1};
        ici2.mipLevels = 1;
        ici2.arrayLayers = 1;
        ici2.samples = VK_SAMPLE_COUNT_1_BIT;
        ici2.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici2.usage = usage;
        CHECK(pCreateImage(device, &ici2, nullptr, &img.image) == VK_SUCCESS);
        VkMemoryRequirements req{};
        pGetImgReq(device, img.image, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = findMemType(memProps, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        CHECK(pAllocMem(device, &ai, nullptr, &img.memory) == VK_SUCCESS);
        CHECK(pBindImg(device, img.image, img.memory, 0) == VK_SUCCESS);
        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = img.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = fmt;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        CHECK(pCreateView(device, &vci, nullptr, &img.view) == VK_SUCCESS);
    };

    const VkImageUsageFlags srcUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    GpuImage imgHudless{}, imgDepth{}, imgMask{}, imgOut{};
    makeImg(VK_FORMAT_R16G16B16A16_SFLOAT, srcUsage, imgHudless);
    makeImg(VK_FORMAT_R32_SFLOAT, srcUsage, imgDepth);
    makeImg(VK_FORMAT_R32_SFLOAT, srcUsage, imgMask);
    makeImg(VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, imgOut);

    const VkDeviceSize rgbaBytes = static_cast<VkDeviceSize>(kWidth) * kHeight * 4 * sizeof(uint16_t);
    const VkDeviceSize f32Bytes = static_cast<VkDeviceSize>(kWidth) * kHeight * sizeof(float);
    GpuBuffer upHudless{}, upDepth{}, upMask{}, readOut{};
    makeBuf(rgbaBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, upHudless);
    makeBuf(f32Bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, upDepth);
    makeBuf(f32Bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, upMask);
    makeBuf(rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, readOut);

    // Render synthetic Camera A (rendered) and Camera B (large 4 deg yaw + translation).
    const Mat4 proj = makePerspective(kFovY, static_cast<float>(kWidth) / kHeight, kNear, kFar);
    const Vec3 posA{0.0f, 0.0f, 0.0f};
    const Vec3 posB{0.12f, 0.0f, 0.0f};
    const CameraState camA{makeView(0.0f, 0.0f, posA), proj};
    const CameraState camB{makeView(4.0f, -1.5f, posB), proj};

    std::vector<uint16_t> hudlessA, hudlessB;
    std::vector<float> depthA, depthB;
    renderCamera(camA, posA, hudlessA, depthA);
    renderCamera(camB, posB, hudlessB, depthB);

    // Bottom-right box locked by noWarpMask.
    const uint32_t maskX0 = kWidth - 180;
    const uint32_t maskX1 = kWidth - 30;
    const uint32_t maskY0 = kHeight - 130;
    const uint32_t maskY1 = kHeight - 30;
    std::vector<float> mask(static_cast<size_t>(kWidth) * kHeight, 0.0f);
    for (uint32_t y = maskY0; y < maskY1; ++y) {
        for (uint32_t x = maskX0; x < maskX1; ++x) {
            mask[static_cast<size_t>(y) * kWidth + x] = 1.0f;
        }
    }

    std::memcpy(upHudless.mapped, hudlessA.data(), static_cast<size_t>(rgbaBytes));
    std::memcpy(upDepth.mapped, depthA.data(), static_cast<size_t>(f32Bytes));
    std::memcpy(upMask.mapped, mask.data(), static_cast<size_t>(f32Bytes));

    auto barrierImg = [&](VkCommandBuffer cb, VkImage img, VkImageLayout oldL, VkImageLayout newL,
                          VkAccessFlags srcA, VkAccessFlags dstA,
                          VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = srcA;
        b.dstAccessMask = dstA;
        b.oldLayout = oldL;
        b.newLayout = newL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        pBarrier(cb, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
    };

    auto beginCmd = [&](VkCommandBuffer cb) {
        CHECK(pResetCmd(cb, 0) == VK_SUCCESS);
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        CHECK(pBeginCmd(cb, &bi) == VK_SUCCESS);
    };

    auto submitAndWait = [&](VkCommandBuffer cb) {
        CHECK(pEndCmd(cb) == VK_SUCCESS);
        CHECK(pResetFences(device, 1, &fence) == VK_SUCCESS);
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        CHECK(pSubmit(queue, 1, &si, fence) == VK_SUCCESS);
        CHECK(pWaitFences(device, 1, &fence, VK_TRUE, 5'000'000'000ull) == VK_SUCCESS);
    };

    // Upload inputs once into SHADER_READ_ONLY_OPTIMAL.
    beginCmd(cmd);
    for (VkImage im : {imgHudless.image, imgDepth.image, imgMask.image}) {
        barrierImg(cmd, im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   0, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    }
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kWidth, kHeight, 1};
    pCopyBufToImg(cmd, upHudless.buffer, imgHudless.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    pCopyBufToImg(cmd, upDepth.buffer, imgDepth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    pCopyBufToImg(cmd, upMask.buffer, imgMask.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    for (VkImage im : {imgHudless.image, imgDepth.image, imgMask.image}) {
        barrierImg(cmd, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }
    submitAndWait(cmd);

    auto makeCreateDesc = [&](bool force32) {
        OpenReflexLatewarpVkCreateDesc cd{};
        cd.structSize = sizeof(cd);
        cd.maxWidth = kWidth;
        cd.maxHeight = kHeight;
        cd.physicalDevice = gpu;
        cd.device = device;
        cd.getDeviceProcAddr = vkGetDeviceProcAddr;
        cd.getMemoryProperties = vkGetPhysMem;
        cd.getPhysicalDeviceProperties = vkGetPhysProps;
        cd.gatherSpirv = gatherSpv.data();
        cd.gatherSpirvSizeBytes = gatherSpv.size() * 4;
        cd.scatterSpirv = scatterSpv.data();
        cd.scatterSpirvSizeBytes = scatterSpv.size() * 4;
        cd.resolveSpirv = resolveSpv.data();
        cd.resolveSpirvSizeBytes = resolveSpv.size() * 4;
        cd.scatter32DepthSpirv = s32DepthSpv.data();
        cd.scatter32DepthSpirvSizeBytes = s32DepthSpv.size() * 4;
        cd.scatter32CoordSpirv = s32CoordSpv.data();
        cd.scatter32CoordSpirvSizeBytes = s32CoordSpv.size() * 4;
        cd.resolve32Spirv = r32Spv.data();
        cd.resolve32SpirvSizeBytes = r32Spv.size() * 4;
        cd.hasBufferInt64Atomics = gpuHasI64Atomics ? 1u : 0u;
        cd.forceScatter32 = force32 ? 1u : 0u;
        cd.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        return cd;
    };

    auto makeEvalDesc = [&](const CameraState& target, const CameraState& rendered,
                            bool isRenderedFrame, bool useMask) {
        OpenReflexLatewarpVkEvalDesc ev{};
        ev.structSize = sizeof(ev);
        ev.width = kWidth;
        ev.height = kHeight;
        ev.hudless = imgHudless.view;
        ev.depth = imgDepth.view;
        ev.output = imgOut.view;
        ev.noWarpMask = useMask ? imgMask.view : VK_NULL_HANDLE;
        ev.inputLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ev.outputLayout = VK_IMAGE_LAYOUT_GENERAL;
        ev.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        ev.targetWorldToView = target.worldToView.m.data();
        ev.targetViewToClip = target.viewToClip.m.data();
        ev.renderedWorldToView = rendered.worldToView.m.data();
        ev.renderedViewToClip = rendered.viewToClip.m.data();
        ev.depthInverted = 1u;
        ev.isRenderedFrame = isRenderedFrame ? 1u : 0u;
        ev.holeFillMode = OPEN_REFLEX_VK_HOLE_FILL_NEIGHBOR_INPAINT;
        return ev;
    };

    auto runEvalAndReadback = [&](OpenReflexLatewarpVkHandle handle,
                                  const OpenReflexLatewarpVkEvalDesc& ev,
                                  const OpenReflexLatewarpVkMatrices* lateLatch,
                                  std::vector<uint16_t>& outPixels,
                                  OpenReflexLatewarpVkToken* outTok = nullptr) {
        beginCmd(cmd);
        barrierImg(cmd, imgOut.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                   0, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        OpenReflexLatewarpVkToken tok{};
        const int32_t rc = OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok);
        CHECK(rc == 0);
        CHECK(tok.valid == 1u && tok.tokenId != 0u);
        if (lateLatch) {
            CHECK(OpenReflex_LatewarpVk_UpdateLateLatch(handle, &tok, lateLatch) == 0);
        }
        barrierImg(cmd, imgOut.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        pCopyImgToBuf(cmd, imgOut.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readOut.buffer, 1, &region);
        submitAndWait(cmd);
        OpenReflex_LatewarpVk_Retire(handle, &tok);
        if (outTok) *outTok = tok;

        outPixels.resize(static_cast<size_t>(kWidth) * kHeight * 4);
        std::memcpy(outPixels.data(), readOut.mapped, static_cast<size_t>(rgbaBytes));
    };

    OpenReflexLatewarpVkHandle handle64 = nullptr;
    OpenReflexLatewarpVkHandle handle32 = nullptr;
    const auto cd64 = makeCreateDesc(false);
    const auto cd32 = makeCreateDesc(true);
    CHECK(OpenReflex_LatewarpVk_Create(&cd64, &handle64) == 0 && handle64 != nullptr);
    CHECK(OpenReflex_LatewarpVk_Create(&cd32, &handle32) == 0 && handle32 != nullptr);

    WarpMatrixBuffer wb{};
    CHECK(buildWarpMatrices(camB, camA, wb));
    OpenReflexLatewarpVkMatrices lateLatch{};
    std::memcpy(lateLatch.targetToRendered, wb.targetToRendered.m.data(), sizeof(float) * 16);
    std::memcpy(lateLatch.renderedToTarget, wb.renderedToTarget.m.data(), sizeof(float) * 16);

    // 1. Late-latch: record with large warp placeholder (triggers ScatterResolve), patch exact camB->camA before submit.
    const CameraState camPlaceholder{makeView(6.0f, 0.0f, posA), proj};
    std::vector<uint16_t> out64, out32, outDirect, outPass, outMasked;
    OpenReflexLatewarpVkToken tok64{}, tok32{};
    runEvalAndReadback(handle64, makeEvalDesc(camPlaceholder, camA, false, false), &lateLatch, out64, &tok64);
    CHECK((tok64.flags & OPEN_REFLEX_VK_TOKEN_IS_SCATTER) != 0u);
    runEvalAndReadback(handle32, makeEvalDesc(camPlaceholder, camA, false, false), &lateLatch, out32, &tok32);
    CHECK((tok32.flags & OPEN_REFLEX_VK_TOKEN_IS_SCATTER) != 0u);

    // Direct (non-late-latched) parity check against late-latched output.
    runEvalAndReadback(handle64, makeEvalDesc(camB, camA, false, false), nullptr, outDirect);

    const double maeUnwarped = computeMae(hudlessA, hudlessB, 32, kWidth - 32, 24, kHeight - 24);
    const double maeWarped64 = computeMae(out64, hudlessB, 32, kWidth - 32, 24, kHeight - 24);
    const double maeLateLatchParity = computeMae(out64, outDirect, 0, kWidth, 0, kHeight);
    const double parity64 = computeMae(out64, out32, 0, kWidth, 0, kHeight);
    std::cout << std::fixed << std::setprecision(4)
              << "  Unwarped vs GT MAE=" << maeUnwarped
              << " | Warped64 vs GT MAE=" << maeWarped64
              << " | LateLatch parity=" << maeLateLatchParity
              << " | parity64 (64 vs 32)=" << parity64 << std::endl;
    CHECK(maeWarped64 < maeUnwarped * 0.25);
    CHECK(maeLateLatchParity == 0.0);
    CHECK(parity64 == 0.0);

    // 2. isRenderedFrame = 1 Passthrough invariant (MAE == 0).
    OpenReflexLatewarpVkToken tokPass{};
    runEvalAndReadback(handle64, makeEvalDesc(camB, camA, true, false), nullptr, outPass, &tokPass);
    CHECK((tokPass.flags & OPEN_REFLEX_VK_TOKEN_IS_PASSTHROUGH) != 0u);
    const double maePass = computeMae(outPass, hudlessA, 0, kWidth, 0, kHeight);
    std::cout << "  isRenderedFrame=1 passthrough MAE=" << maePass << std::endl;
    CHECK(maePass == 0.0);

    // 3. noWarpMask lock invariant.
    runEvalAndReadback(handle64, makeEvalDesc(camB, camA, false, true), nullptr, outMasked);
    const double maeLocked = computeMae(outMasked, hudlessA, maskX0 + 4, maskX1 - 4, maskY0 + 4, maskY1 - 4);
    const double maeUnmasked = computeMae(outMasked, hudlessA, 40, 260, 40, 200);
    std::cout << "  noWarpMask locked MAE=" << maeLocked << " | unmasked delta MAE=" << maeUnmasked << std::endl;
    CHECK(maeLocked == 0.0);
    CHECK(maeUnmasked > 15.0);

    // 4. 8-slot ring exhaustion (-6 on 9th live call) + Discard recovery (unsubmitted).
    {
        std::array<VkCommandBuffer, 9> ringCmds{};
        VkCommandBufferAllocateInfo rcbai{};
        rcbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        rcbai.commandPool = cmdPool;
        rcbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        rcbai.commandBufferCount = 9;
        CHECK(pAllocCmd(device, &rcbai, ringCmds.data()) == VK_SUCCESS);

        std::array<OpenReflexLatewarpVkToken, 8> ringTokens{};
        const auto ev = makeEvalDesc(camB, camA, false, false);
        for (uint32_t i = 0; i < 8; ++i) {
            beginCmd(ringCmds[i]);
            const int32_t rc = OpenReflex_LatewarpVk_EvaluateFenced(handle64, ringCmds[i], &ev, &ringTokens[i]);
            CHECK(rc == 0 && ringTokens[i].valid == 1u);
            CHECK(pEndCmd(ringCmds[i]) == VK_SUCCESS);
        }
        beginCmd(ringCmds[8]);
        OpenReflexLatewarpVkToken ninth{};
        CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle64, ringCmds[8], &ev, &ninth) == -6);
        CHECK(ninth.valid == 0u);
        CHECK(pEndCmd(ringCmds[8]) == VK_SUCCESS);

        // Discard unsubmitted slot 0 and verify slot recovery (and scatter re-clear if slot 0 carried a clear).
        const bool slot0ClearedScatter = (ringTokens[0].flags & OPEN_REFLEX_VK_TOKEN_CLEARED_SCATTER) != 0u;
        OpenReflex_LatewarpVk_Discard(handle64, &ringTokens[0]);
        beginCmd(ringCmds[8]);
        OpenReflexLatewarpVkToken recovered{};
        CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle64, ringCmds[8], &ev, &recovered) == 0);
        CHECK(recovered.valid == 1u && recovered.tokenId != ringTokens[0].tokenId);
        if (slot0ClearedScatter) {
            CHECK((recovered.flags & OPEN_REFLEX_VK_TOKEN_CLEARED_SCATTER) != 0u);
        }
        CHECK(pEndCmd(ringCmds[8]) == VK_SUCCESS);
        OpenReflex_LatewarpVk_Discard(handle64, &recovered);
        for (uint32_t i = 1; i < 8; ++i) {
            OpenReflex_LatewarpVk_Discard(handle64, &ringTokens[i]);
        }
    }

    // 5. Multi-thread concurrent EvaluateFenced / GetLastError stress (4 threads x 32 iterations).
    {
        constexpr int kThreads = 4;
        constexpr int kIters = 32;
        std::array<VkCommandPool, kThreads> pools{};
        std::array<VkCommandBuffer, kThreads> cmds{};
        for (int t = 0; t < kThreads; ++t) {
            CHECK(pCreatePool(device, &cpci, nullptr, &pools[t]) == VK_SUCCESS);
            VkCommandBufferAllocateInfo tcbai{};
            tcbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            tcbai.commandPool = pools[t];
            tcbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            tcbai.commandBufferCount = 1;
            CHECK(pAllocCmd(device, &tcbai, &cmds[t]) == VK_SUCCESS);
        }

        std::mutex idMu;
        std::set<uint64_t> seenIds;
        std::atomic<int> okCount{0};
        std::atomic<int> dupCount{0};
        std::atomic<int> badRcCount{0};
        std::atomic<int> nullErrCount{0};

        std::vector<std::thread> workers;
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&, t]() {
                const auto ev = makeEvalDesc(camB, camA, (t & 1) != 0, false);
                for (int i = 0; i < kIters; ++i) {
                    pResetCmd(cmds[t], 0);
                    VkCommandBufferBeginInfo bi{};
                    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                    pBeginCmd(cmds[t], &bi);

                    OpenReflexLatewarpVkToken tok{};
                    const int32_t rc = OpenReflex_LatewarpVk_EvaluateFenced(handle64, cmds[t], &ev, &tok);
                    pEndCmd(cmds[t]);

                    if (rc == 0) {
                        {
                            std::lock_guard<std::mutex> lock(idMu);
                            if (!seenIds.insert(tok.tokenId).second) {
                                dupCount.fetch_add(1);
                            }
                        }
                        okCount.fetch_add(1);
                        OpenReflex_LatewarpVk_Discard(handle64, &tok);
                    } else if (rc == -6) {
                        const char* err = OpenReflex_LatewarpVk_GetLastError(handle64);
                        if (!err || err[0] == '\0') nullErrCount.fetch_add(1);
                    } else {
                        const char* err = OpenReflex_LatewarpVk_GetLastError(handle64);
                        if (!err || err[0] == '\0') nullErrCount.fetch_add(1);
                        badRcCount.fetch_add(1);
                    }
                }
            });
        }
        for (auto& w : workers) w.join();

        // Confirm all 8 ring slots are completely free after stress test.
        std::array<OpenReflexLatewarpVkToken, 8> verifyToks{};
        uint32_t freeSlots = 0;
        const auto ev = makeEvalDesc(camB, camA, true, false);
        for (uint32_t i = 0; i < 8; ++i) {
            beginCmd(cmd);
            if (OpenReflex_LatewarpVk_EvaluateFenced(handle64, cmd, &ev, &verifyToks[i]) == 0) {
                ++freeSlots;
            }
            pEndCmd(cmd);
        }
        for (uint32_t i = 0; i < freeSlots; ++i) {
            OpenReflex_LatewarpVk_Discard(handle64, &verifyToks[i]);
        }

        std::cout << "  MT stress: ok=" << okCount.load() << " dupId=" << dupCount.load()
                  << " badRc=" << badRcCount.load() << " nullErr=" << nullErrCount.load()
                  << " freeSlots=" << freeSlots << std::endl;
        CHECK(okCount.load() > 0);
        CHECK(dupCount.load() == 0);
        CHECK(badRcCount.load() == 0);
        CHECK(nullErrCount.load() == 0);
        CHECK(freeSlots == 8u);

        for (auto p : pools) pDestroyPool(device, p, nullptr);
    }

    pWaitIdle(queue);
    OpenReflex_LatewarpVk_Destroy(handle64);
    OpenReflex_LatewarpVk_Destroy(handle32);

    auto freeBuf = [&](GpuBuffer& b) {
        if (b.mapped) pUnmap(device, b.memory);
        if (b.buffer) pDestroyBuf(device, b.buffer, nullptr);
        if (b.memory) pFreeMem(device, b.memory, nullptr);
    };
    auto freeImg = [&](GpuImage& im) {
        if (im.view) pDestroyView(device, im.view, nullptr);
        if (im.image) pDestroyImage(device, im.image, nullptr);
        if (im.memory) pFreeMem(device, im.memory, nullptr);
    };
    freeBuf(upHudless);
    freeBuf(upDepth);
    freeBuf(upMask);
    freeBuf(readOut);
    freeImg(imgHudless);
    freeImg(imgDepth);
    freeImg(imgMask);
    freeImg(imgOut);
    pDestroyFence(device, fence, nullptr);
    pDestroyPool(device, cmdPool, nullptr);
    pDestroyDevice(device, nullptr);
    vkDestroyInstance(instance, nullptr);

    std::cout << "test_latewarp_provider_vk_gpu: " << g_passed << " passed, "
              << g_failed << " failed" << std::endl;
    return g_failed == 0 ? 0 : 1;
}
