#include "open_reflex/vulkan_backend.hpp"
#include "temporal_benchmark.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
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
    if (exp <= 0) {
        return static_cast<uint16_t>(sign);
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

std::vector<uint32_t> loadSpirv(const std::string& path)
{
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        return {};
    }
    const auto sz = f.tellg();
    if (sz <= 0 || (sz % 4) != 0) {
        return {};
    }
    std::vector<uint32_t> words(static_cast<size_t>(sz) / 4);
    f.seekg(0, std::ios::beg);
    f.read(reinterpret_cast<char*>(words.data()), sz);
    return words;
}

// Row-vector LH perspective matrix (reversed-Z: near -> 1, far -> 0).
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

// Builds worldToView from yaw (Y), pitch (X), and camera world position.
Mat4 makeView(float yawDeg, float pitchDeg, Vec3 pos)
{
    const float cy = std::cos(yawDeg * (kPi / 180.0f));
    const float sy = std::sin(yawDeg * (kPi / 180.0f));
    const float cp = std::cos(pitchDeg * (kPi / 180.0f));
    const float sp = std::sin(pitchDeg * (kPi / 180.0f));

    // World->view rotation = Ry(-yaw) * Rx(-pitch) in row-vector convention.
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
    SceneSample best{0.18f, 0.25f, 0.38f, 0.0f}; // Sky

    auto consider = [&](float t, float r, float g, float b) {
        if (t > kNear && t < bestT) {
            bestT = t;
            const Vec4 worldHit{orig.x + dir.x * t, orig.y + dir.y * t, orig.z + dir.z * t, 1.0f};
            const Vec4 clip = transform(transform(worldHit, cam.worldToView), cam.viewToClip);
            best = {r, g, b, std::clamp(clip.z / clip.w, 0.0f, 1.0f)};
        }
    };

    // Floor plane at y = -2.0
    if (dir.y < -1e-5f) {
        const float t = (-2.0f - orig.y) / dir.y;
        const float hx = orig.x + dir.x * t;
        const float hz = orig.z + dir.z * t;
        const int checker = ((static_cast<int>(std::floor(hx * 0.8f)) + static_cast<int>(std::floor(hz * 0.8f))) & 1);
        const float shade = checker ? 0.72f : 0.28f;
        const float fog = std::clamp(t / 45.0f, 0.0f, 1.0f);
        consider(t,
                 shade * (1.0f - fog) + 0.18f * fog,
                 (shade * 0.96f) * (1.0f - fog) + 0.25f * fog,
                 (shade * 0.90f) * (1.0f - fog) + 0.38f * fog);
    }

    // Back wall at z = 14.0
    if (dir.z > 1e-5f) {
        const float t = (14.0f - orig.z) / dir.z;
        const float hx = orig.x + dir.x * t;
        const float hy = orig.y + dir.y * t;
        const int grid = ((static_cast<int>(std::floor(hx * 0.6f)) + static_cast<int>(std::floor(hy * 0.6f))) & 1);
        consider(t, grid ? 0.78f : 0.34f, grid ? 0.56f : 0.38f, grid ? 0.36f : 0.52f);
    }

    // Foreground pillar (causes real occlusion & disocclusion reveal)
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

uint32_t findMemType(const VkPhysicalDeviceMemoryProperties& props, uint32_t bits, VkMemoryPropertyFlags flags)
{
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) != 0u && (props.memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    return UINT32_MAX;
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

} // namespace

int main(int argc, char** argv)
{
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
        std::cout << "SKIP: Vulkan entrypoint loader missing." << std::endl;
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

    VkApplicationInfo appInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.apiVersion = std::min(loaderVersion, VK_API_VERSION_1_2);
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &appInfo;
    VkInstance instance = VK_NULL_HANDLE;
    if (createInstance(&ci, nullptr, &instance) != VK_SUCCESS) {
        std::cout << "SKIP: vkCreateInstance failed." << std::endl;
        return 77;
    }

    const auto instanceProc = [&](const char* name) { return getInstanceProcAddr(instance, name); };
    const auto vkDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(instanceProc("vkDestroyInstance"));
    const auto vkEnumeratePhysicalDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        instanceProc("vkEnumeratePhysicalDevices"));
    const auto vkGetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        instanceProc("vkGetPhysicalDeviceProperties"));
    const auto vkGetPhysicalDeviceQueueFamilyProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        instanceProc("vkGetPhysicalDeviceQueueFamilyProperties"));
    const auto vkGetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        instanceProc("vkGetPhysicalDeviceMemoryProperties"));
    const auto vkGetPhysicalDeviceFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
        instanceProc("vkGetPhysicalDeviceFeatures2"));
    const auto vkGetPhysicalDeviceFormatProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(
        instanceProc("vkGetPhysicalDeviceFormatProperties"));
    const auto vkGetPhysicalDeviceFormatProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(
        instanceProc("vkGetPhysicalDeviceFormatProperties2"));
    const auto enumerateDeviceExtensions = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        instanceProc("vkEnumerateDeviceExtensionProperties"));
    const auto vkCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(instanceProc("vkCreateDevice"));
    const auto vkGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(instanceProc("vkGetDeviceProcAddr"));

    uint32_t gpuCount = 0;
    vkEnumeratePhysicalDevices(instance, &gpuCount, nullptr);
    if (gpuCount == 0) {
        std::cout << "SKIP: No Vulkan GPUs available." << std::endl;
        vkDestroyInstance(instance, nullptr);
        return 77;
    }
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    vkEnumeratePhysicalDevices(instance, &gpuCount, gpus.data());

    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    uint32_t queueFamily = UINT32_MAX;
    bool gpuHasI64Atomics = false;
    VkBool32 extendedStorageFormats = VK_FALSE;
    VkBool32 formatlessWrites = VK_FALSE;
    VkPhysicalDeviceProperties gpuProps{};
    for (int pass = 0; pass < 2 && !gpu; ++pass) {
        const bool requireI64 = (pass == 0);
        for (auto candidate : gpus) {
            VkPhysicalDeviceShaderAtomicInt64Features i64{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES};
            VkPhysicalDeviceFeatures2 feats{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(candidate, &properties);
            if (properties.apiVersion < VK_API_VERSION_1_1) continue;
            if (appInfo.apiVersion >= VK_API_VERSION_1_2 && properties.apiVersion >= VK_API_VERSION_1_2) {
                feats.pNext = &i64;
            }
            vkGetPhysicalDeviceFeatures2(candidate, &feats);
            if (requireI64 && !i64.shaderBufferInt64Atomics) {
                continue;
            }
            uint32_t qCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &qCount, nullptr);
            std::vector<VkQueueFamilyProperties> qProps(qCount);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &qCount, qProps.data());
            for (uint32_t q = 0; q < qCount; ++q) {
                if (qProps[q].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                    gpu = candidate;
                    queueFamily = q;
                    gpuHasI64Atomics = (i64.shaderBufferInt64Atomics == VK_TRUE);
                    extendedStorageFormats = feats.features.shaderStorageImageExtendedFormats;
                    formatlessWrites = feats.features.shaderStorageImageWriteWithoutFormat;
                    vkGetPhysicalDeviceProperties(candidate, &gpuProps);
                    break;
                }
            }
            if (gpu) break;
        }
    }
    if (!gpu) {
        std::cout << "SKIP: No Vulkan GPU with a compute queue." << std::endl;
        vkDestroyInstance(instance, nullptr);
        return 77;
    }

    std::cout << "=== Open Reflex Vulkan GPU Selftest (" << kWidth << "x" << kHeight << ") ===" << std::endl;
    std::cout << "GPU: " << gpuProps.deviceName << " | int64Atomics=" << (gpuHasI64Atomics ? "YES" : "NO (32-bit fallback)")
              << " | maxSSBO=" << (gpuProps.limits.maxStorageBufferRange / (1024 * 1024)) << " MiB"
              << " | timestampPeriod=" << gpuProps.limits.timestampPeriod << " ns\n" << std::endl;

    float qPrio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &qPrio;

    VkPhysicalDeviceVulkan12Features vk12Enable{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    vk12Enable.shaderBufferInt64Atomics = gpuHasI64Atomics ? VK_TRUE : VK_FALSE;
    VkPhysicalDeviceFeatures coreFeatures{};
    coreFeatures.shaderInt64 = gpuHasI64Atomics ? VK_TRUE : VK_FALSE;
    coreFeatures.shaderStorageImageExtendedFormats = extendedStorageFormats;
    coreFeatures.shaderStorageImageWriteWithoutFormat = formatlessWrites;
    uint32_t extensionCount = 0;
    enumerateDeviceExtensions(gpu, nullptr, &extensionCount, nullptr);
    std::vector<VkExtensionProperties> extensions(extensionCount);
    enumerateDeviceExtensions(gpu, nullptr, &extensionCount, extensions.data());
    constexpr auto featureFlags2Extension = VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME;
    const bool hasFeatureFlags2 = std::any_of(extensions.begin(), extensions.end(), [&](const auto& extension) {
        return std::strcmp(extension.extensionName, featureFlags2Extension) == 0;
    });
    bool formatlessBgra8 = false;
    if (formatlessWrites && hasFeatureFlags2) {
        VkFormatProperties3KHR properties3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3_KHR};
        VkFormatProperties2 properties2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &properties3};
        vkGetPhysicalDeviceFormatProperties2(gpu, VK_FORMAT_B8G8R8A8_UNORM, &properties2);
        constexpr auto required = VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT_KHR |
                                  VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT_KHR;
        formatlessBgra8 = (properties3.optimalTilingFeatures & required) == required;
    }

    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = gpuHasI64Atomics ? &vk12Enable : nullptr;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &coreFeatures;
    dci.enabledExtensionCount = formatlessBgra8 ? 1u : 0u;
    dci.ppEnabledExtensionNames = formatlessBgra8 ? &featureFlags2Extension : nullptr;

    VkDevice device = VK_NULL_HANDLE;
    if (vkCreateDevice(gpu, &dci, nullptr, &device) != VK_SUCCESS) {
        std::cerr << "FAIL: vkCreateDevice failed" << std::endl;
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
    PFN_vkCreateQueryPool pCreateQP = nullptr;
    PFN_vkDestroyQueryPool pDestroyQP = nullptr;
    PFN_vkCmdResetQueryPool pResetQP = nullptr;
    PFN_vkCmdWriteTimestamp pWriteTS = nullptr;
    PFN_vkGetQueryPoolResults pGetQP = nullptr;

    gdpa(pDestroyDevice, "vkDestroyDevice");
    gdpa(pGetQueue, "vkGetDeviceQueue");
    gdpa(pCreatePool, "vkCreateCommandPool");
    gdpa(pDestroyPool, "vkDestroyCommandPool");
    gdpa(pAllocCmd, "vkAllocateCommandBuffers");
    gdpa(pBeginCmd, "vkBeginCommandBuffer");
    gdpa(pEndCmd, "vkEndCommandBuffer");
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
    gdpa(pCreateQP, "vkCreateQueryPool");
    gdpa(pDestroyQP, "vkDestroyQueryPool");
    gdpa(pResetQP, "vkCmdResetQueryPool");
    gdpa(pWriteTS, "vkCmdWriteTimestamp");
    gdpa(pGetQP, "vkGetQueryPoolResults");

    VkQueue queue = VK_NULL_HANDLE;
    pGetQueue(device, queueFamily, 0, &queue);

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = queueFamily;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    CHECK(pCreatePool(device, &cpci, nullptr, &cmdPool) == VK_SUCCESS);

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    CHECK(pAllocCmd(device, &cbai, &cmd) == VK_SUCCESS);

    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(gpu, &memProps);

    auto makeBuf = [&](VkDeviceSize size, VkBufferUsageFlags usage, GpuBuffer& b) {
        b.size = size;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = size;
        bci.usage = usage;
        CHECK(pCreateBuf(device, &bci, nullptr, &b.buffer) == VK_SUCCESS);
        VkMemoryRequirements req{};
        pGetBufReq(device, b.buffer, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = findMemType(memProps, req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        CHECK(pAllocMem(device, &ai, nullptr, &b.memory) == VK_SUCCESS);
        CHECK(pBindBuf(device, b.buffer, b.memory, 0) == VK_SUCCESS);
        CHECK(pMap(device, b.memory, 0, size, 0, &b.mapped) == VK_SUCCESS);
    };

    auto makeImg = [&](VkFormat fmt, VkImageUsageFlags usage, GpuImage& img) {
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = {kWidth, kHeight, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = usage;
        CHECK(pCreateImage(device, &ici, nullptr, &img.image) == VK_SUCCESS);
        VkMemoryRequirements req{};
        pGetImgReq(device, img.image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = findMemType(memProps, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        CHECK(pAllocMem(device, &ai, nullptr, &img.memory) == VK_SUCCESS);
        CHECK(pBindImg(device, img.image, img.memory, 0) == VK_SUCCESS);
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = img.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = fmt;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        CHECK(pCreateView(device, &vci, nullptr, &img.view) == VK_SUCCESS);
    };

    const VkImageUsageFlags srcUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    GpuImage imgHudless{}, imgDepth{}, imgUi{}, imgMask{}, imgBb{}, imgOut{};
    makeImg(VK_FORMAT_R16G16B16A16_SFLOAT, srcUsage, imgHudless);
    makeImg(VK_FORMAT_R32_SFLOAT, srcUsage, imgDepth);
    makeImg(VK_FORMAT_R16G16B16A16_SFLOAT, srcUsage, imgUi);
    makeImg(VK_FORMAT_R32_SFLOAT, srcUsage, imgMask);
    makeImg(VK_FORMAT_R16G16B16A16_SFLOAT, srcUsage, imgBb);
    makeImg(VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, imgOut);

    const VkDeviceSize rgbaBytes = static_cast<VkDeviceSize>(kWidth) * kHeight * 4 * sizeof(uint16_t);
    const VkDeviceSize f32Bytes = static_cast<VkDeviceSize>(kWidth) * kHeight * sizeof(float);
    GpuBuffer upHudless{}, upDepth{}, upUi{}, upMask{}, upBb{}, readOut{};
    makeBuf(rgbaBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, upHudless);
    makeBuf(f32Bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, upDepth);
    makeBuf(rgbaBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, upUi);
    makeBuf(f32Bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, upMask);
    makeBuf(rgbaBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, upBb);
    makeBuf(rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, readOut);
    constexpr VkDeviceSize externalMatrixOffset = 16;
    GpuBuffer externalMatrices{};
    makeBuf(externalMatrixOffset + sizeof(WarpMatrixBuffer), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, externalMatrices);

    // Load compiled SPIR-V shaders.
    const std::string spvDir = argc > 1 ? argv[1] : OPEN_REFLEX_SPV_DIR;
    const auto gatherSpv = loadSpirv(spvDir + "/latewarp_gather.comp.spv");
    const auto scatterSpv = loadSpirv(spvDir + "/latewarp_scatter.comp.spv");
    const auto resolveSpv = loadSpirv(spvDir + "/latewarp_resolve.comp.spv");
    const auto s32DepthSpv = loadSpirv(spvDir + "/latewarp_scatter32_depth.comp.spv");
    const auto s32CoordSpv = loadSpirv(spvDir + "/latewarp_scatter32_coord.comp.spv");
    const auto r32Spv = loadSpirv(spvDir + "/latewarp_resolve32.comp.spv");
    CHECK(!gatherSpv.empty() && !scatterSpv.empty() && !resolveSpv.empty());
    CHECK(!s32DepthSpv.empty() && !s32CoordSpv.empty() && !r32Spv.empty());

    VulkanFrameWarp warp;
    VulkanWarpCreateInfo wci{};
    wci.physicalDevice = gpu;
    wci.device = device;
    wci.getDeviceProcAddr = vkGetDeviceProcAddr;
    wci.getMemoryProperties = vkGetPhysicalDeviceMemoryProperties;
    wci.getPhysicalDeviceProperties = vkGetPhysicalDeviceProperties;
    wci.hasBufferInt64Atomics = gpuHasI64Atomics;
    wci.maxWidth = kWidth;
    wci.maxHeight = kHeight;
    wci.gatherSpirv = gatherSpv.data();
    wci.gatherSpirvSizeBytes = gatherSpv.size() * 4;
    wci.scatterSpirv = scatterSpv.data();
    wci.scatterSpirvSizeBytes = scatterSpv.size() * 4;
    wci.resolveSpirv = resolveSpv.data();
    wci.resolveSpirvSizeBytes = resolveSpv.size() * 4;
    wci.scatter32DepthSpirv = s32DepthSpv.data();
    wci.scatter32DepthSpirvSizeBytes = s32DepthSpv.size() * 4;
    wci.scatter32CoordSpirv = s32CoordSpv.data();
    wci.scatter32CoordSpirvSizeBytes = s32CoordSpv.size() * 4;
    wci.resolve32Spirv = r32Spv.data();
    wci.resolve32SpirvSizeBytes = r32Spv.size() * 4;
    if (!warp.init(wci)) {
        std::cerr << "FAIL: VulkanFrameWarp::init: " << warp.lastError() << std::endl;
        return 1;
    }

    // Generate Camera A (rendered), Camera B (large 4 deg yaw, -1.5 deg pitch, +12 cm X), and Camera C (1 deg yaw).
    const Mat4 proj = makePerspective(kFovY, static_cast<float>(kWidth) / kHeight, kNear, kFar);
    const Vec3 posA{0.0f, 0.0f, 0.0f};
    const Vec3 posB{0.12f, 0.0f, 0.0f};
    const CameraState camA{makeView(0.0f, 0.0f, posA), proj};
    const CameraState camB{makeView(4.0f, -1.5f, posB), proj};
    const CameraState camC{makeView(1.0f, 0.0f, posA), proj};

    std::vector<uint16_t> hudlessA, hudlessB, hudlessC;
    std::vector<float> depthA, depthB, depthC;
    renderCamera(camA, posA, hudlessA, depthA);
    renderCamera(camB, posB, hudlessB, depthB);
    renderCamera(camC, posA, hudlessC, depthC);

    // Build fixed UI overlay (crosshair + opaque corner bar) and no-warp mask (bottom-right box).
    std::vector<uint16_t> ui(static_cast<size_t>(kWidth) * kHeight * 4, 0);
    std::vector<float> mask(static_cast<size_t>(kWidth) * kHeight, 0.0f);
    std::vector<uint16_t> backbufferA = hudlessA;
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 0; x < kWidth; ++x) {
            const size_t idx = static_cast<size_t>(y) * kWidth + x;
            const bool opaqueHud = (x >= 40 && x < 220 && y >= 40 && y < 90);
            if (opaqueHud) {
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

    auto uploadAll = [&](const std::vector<float>& depthBuf) {
        std::memcpy(upHudless.mapped, hudlessA.data(), rgbaBytes);
        std::memcpy(upDepth.mapped, depthBuf.data(), f32Bytes);
        std::memcpy(upUi.mapped, ui.data(), rgbaBytes);
        std::memcpy(upMask.mapped, mask.data(), f32Bytes);
        std::memcpy(upBb.mapped, backbufferA.data(), rgbaBytes);

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        pBeginCmd(cmd, &bi);
        auto push = [&](GpuImage& img, GpuBuffer& buf) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            pBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {kWidth, kHeight, 1};
            pCopyBufToImg(cmd, buf.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            pBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        };
        push(imgHudless, upHudless);
        push(imgDepth, upDepth);
        push(imgUi, upUi);
        push(imgMask, upMask);
        push(imgBb, upBb);
        pEndCmd(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        CHECK(pSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        CHECK(pWaitIdle(queue) == VK_SUCCESS);
    };

    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpci.queryCount = 2;
    VkQueryPool queryPool = VK_NULL_HANDLE;
    CHECK(pCreateQP(device, &qpci, nullptr, &queryPool) == VK_SUCCESS);

    VulkanWarpViews views{};
    views.hudless = imgHudless.view;
    views.depth = imgDepth.view;
    views.ui = imgUi.view;
    views.noWarpMask = imgMask.view;
    views.backbuffer = imgBb.view;
    views.output = imgOut.view;

    std::vector<uint16_t> outPixels(static_cast<size_t>(kWidth) * kHeight * 4);
    auto runWarp = [&](const WarpPlan& plan, int benchIters, double* outMs,
                       const WarpMatrixBuffer* lateOverride = nullptr, bool gpuLatch = false) {
        auto frameViews = views;
        if (gpuLatch) {
            frameViews.matrixBuffer = externalMatrices.buffer;
            frameViews.matrixBufferOffset = externalMatrixOffset;
        }
        if ((plan.constants.flags & kWarpHasHistory) != 0u) {
            frameViews.historyHudless = imgBb.view;
            frameViews.historyDepth = imgMask.view;
        }
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        pBeginCmd(cmd, &bi);
        VkImageMemoryBarrier ob{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        ob.srcQueueFamilyIndex = ob.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ob.image = imgOut.image;
        ob.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        ob.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ob.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ob.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        pBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ob);

        WarpFrameToken lastTok{};
        if (benchIters > 0) {
            pResetQP(cmd, queryPool, 0, 2);
            pWriteTS(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queryPool, 0);
            for (int i = 0; i < benchIters; ++i) {
                WarpFrameToken tok{};
                CHECK(warp.record(cmd, plan, frameViews, &tok));
                warp.retireFrame(tok);
            }
            pWriteTS(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool, 1);
        } else {
            CHECK(warp.record(cmd, plan, frameViews, &lastTok));
        }

        ob.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        ob.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        ob.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        ob.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        pBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ob);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {kWidth, kHeight, 1};
        pCopyImgToBuf(cmd, imgOut.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readOut.buffer, 1, &r);
        pEndCmd(cmd);

        if (lateOverride) {
            if (gpuLatch) {
                CHECK(lastTok.usesExternalMatrix);
                CHECK(!warp.updateLateLatchMatrices(lastTok, *lateOverride));
                std::memcpy(static_cast<uint8_t*>(externalMatrices.mapped) + externalMatrixOffset,
                            lateOverride, sizeof(*lateOverride));
            } else {
                CHECK(warp.updateLateLatchMatrices(lastTok, *lateOverride));
            }
        }

        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        CHECK(pSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        CHECK(pWaitIdle(queue) == VK_SUCCESS);
        if (lastTok.valid) warp.retireFrame(lastTok);
        std::memcpy(outPixels.data(), readOut.mapped, rgbaBytes);

        if (outMs && benchIters > 0) {
            uint64_t ts[2] = {};
            CHECK(pGetQP(device, queryPool, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS);
            const double ns = static_cast<double>(ts[1] - ts[0]) * gpuProps.limits.timestampPeriod;
            *outMs = (ns * 1e-6) / static_cast<double>(benchIters);
        }
    };

    uploadAll(depthA);

    const double unwarpedC = computeMae(hudlessA, hudlessC, 0, kWidth, 0, kHeight);
    const double unwarpedB = computeMae(hudlessA, hudlessB, 0, kWidth, 0, kHeight);
    std::cout << std::fixed << std::setprecision(2);
    std::cout << "Baseline unwarped A vs C (1 deg): MAE = " << unwarpedC << " / 255\n";
    std::cout << "Baseline unwarped A vs B (4 deg + 12cm): MAE = " << unwarpedB << " / 255\n\n";

    // Test 1: Passthrough (identity camera)
    {
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
        const auto plan = planFrameWarp(cfg);
        CHECK(plan.path == WarpPath::Passthrough);
        runWarp(plan, 0, nullptr);
        const double mae = computeMae(outPixels, hudlessA, 0, kWidth, 0, kHeight);
        std::cout << "[Test 1] Passthrough MAE vs A: " << mae << "\n";
        CHECK(mae == 0.0);
    }

    // Test 2: Small rotation (1 deg -> Gather fast path)
    {
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camC, {}};
        const auto plan = planFrameWarp(cfg);
        CHECK(plan.path == WarpPath::Gather);
        double ms = 0.0;
        runWarp(plan, 200, &ms);
        const double mae = computeMae(outPixels, hudlessC, 0, kWidth, 0, kHeight);
        std::cout << "[Test 2] Gather (1 deg) MAE vs C: " << mae << " (unwarped " << unwarpedC << ") | GPU: " << std::setprecision(4) << ms << std::setprecision(2) << " ms\n";
        CHECK(mae < unwarpedC * 0.5);
    }

    // Test 3: Large rotation + translation (4 deg yaw, -1.5 deg pitch, +12 cm -> ScatterResolve)
    const char* fillNames[] = {"UnwarpedFallback", "EdgeDither", "NeighborInpaint"};
    const HoleFillMode fillModes[] = {HoleFillMode::UnwarpedFallback, HoleFillMode::EdgeDither, HoleFillMode::NeighborInpaint};
    std::vector<uint16_t> out64Inpaint;
    for (int m = 0; m < 3; ++m) {
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 42, camA, camB, {}};
        cfg.options.holeFillMode = fillModes[m];
        cfg.options.hasNoWarpMask = true;
        const auto plan = planFrameWarp(cfg);
        CHECK(plan.path == WarpPath::ScatterResolve);
        double ms = 0.0;
        runWarp(plan, 200, &ms);
        if (m == 2) out64Inpaint = outPixels;
        const double maeFull = computeMae(outPixels, hudlessB, 0, kWidth, 0, kHeight);
        const double maskErr = computeMae(outPixels, hudlessA, 970, 1190, 510, 690);
        const double maeInterior = computeMae(outPixels, hudlessB, 100, 900, 80, 500);
        std::cout << "[Test 3." << m << "] ScatterResolve (" << fillNames[m] << ") MAE full=" << maeFull
                  << " interior=" << maeInterior << " maskDelta=" << maskErr
                  << " | GPU: " << std::setprecision(4) << ms << std::setprecision(2) << " ms\n";
        CHECK(maeFull < unwarpedB * 0.65);
        CHECK(maskErr == 0.0);
    }

    // Test 4: Async late-latch matrix update (recorded with identity, overwritten before submit)
    {
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
        cfg.options.useAsyncMatrixBuffer = true;
        cfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
        const auto plan = planFrameWarp(cfg);
        CHECK(plan.path == WarpPath::ScatterResolve);
        WarpMatrixBuffer lateMats{};
        CHECK(buildWarpMatrices(camB, camA, lateMats));
        runWarp(plan, 0, nullptr, &lateMats);
        const double mae = computeMae(outPixels, hudlessB, 0, kWidth, 0, kHeight);
        std::cout << "[Test 4] Late-latch async matrix override MAE vs B: " << mae << "\n";
        CHECK(mae < unwarpedB * 0.65);
        const auto cpuLatchPixels = outPixels;
        runWarp(plan, 0, nullptr, &lateMats, true);
        CHECK(outPixels == cpuLatchPixels);
    }

    // Test 5: Standard-Z (non-inverted depth)
    {
        std::vector<float> stdDepth(depthA.size());
        for (size_t i = 0; i < depthA.size(); ++i) stdDepth[i] = 1.0f - depthA[i];
        uploadAll(stdDepth);
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camB, {}};
        cfg.options.depthInverted = false;
        cfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
        // Build matrices matching standard-Z: remap row/col 2 from [1,0] to [0,1].
        Mat4 zFlip = Mat4::identity();
        zFlip.m[10] = -1.0f;
        zFlip.m[14] = 1.0f;
        cfg.renderedCamera.viewToClip = multiply(proj, zFlip);
        cfg.targetCamera.viewToClip = multiply(proj, zFlip);
        const auto plan = planFrameWarp(cfg);
        runWarp(plan, 0, nullptr);
        const double mae = computeMae(outPixels, hudlessB, 0, kWidth, 0, kHeight);
        std::cout << "[Test 5] Standard-Z ScatterResolve MAE vs B: " << mae << "\n";
        CHECK(mae < unwarpedB * 0.65);
        uploadAll(depthA);
    }

    // Test 6: BackbufferDelta UI lock
    {
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camB, {}};
        cfg.options.compositeMode = CompositeMode::BackbufferDelta;
        cfg.options.hasUi = true;
        const auto plan = planFrameWarp(cfg);
        runWarp(plan, 0, nullptr);
        const double uiDelta = computeMae(outPixels, backbufferA, 45, 215, 45, 85);
        std::cout << "[Test 6] BackbufferDelta opaque UI delta: " << uiDelta << "\n";
        CHECK(uiDelta == 0.0);
    }

    // Test 7: 32-bit universal scatter fallback (zero int64 atomics)
    {
        VulkanFrameWarp warp32;
        auto wci32 = wci;
        wci32.forceScatter32 = true;
        CHECK(warp32.init(wci32) && warp32.usingScatter32());
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 42, camA, camB, {}};
        cfg.options.holeFillMode = HoleFillMode::NeighborInpaint;
        cfg.options.hasNoWarpMask = true;
        const auto plan = planFrameWarp(cfg);

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        pBeginCmd(cmd, &bi);
        VkImageMemoryBarrier ob{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        ob.srcQueueFamilyIndex = ob.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ob.image = imgOut.image;
        ob.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        ob.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ob.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ob.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        pBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ob);
        pResetQP(cmd, queryPool, 0, 2);
        pWriteTS(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queryPool, 0);
        for (int i = 0; i < 200; ++i) {
            WarpFrameToken tok{};
            CHECK(warp32.record(cmd, plan, views, &tok));
            warp32.retireFrame(tok);
        }
        pWriteTS(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool, 1);
        ob.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        ob.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        ob.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        ob.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        pBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ob);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {kWidth, kHeight, 1};
        pCopyImgToBuf(cmd, imgOut.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readOut.buffer, 1, &r);
        pEndCmd(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        CHECK(pSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        CHECK(pWaitIdle(queue) == VK_SUCCESS);
        std::memcpy(outPixels.data(), readOut.mapped, rgbaBytes);
        uint64_t ts[2] = {};
        CHECK(pGetQP(device, queryPool, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS);
        const double ms32 = (static_cast<double>(ts[1] - ts[0]) * gpuProps.limits.timestampPeriod * 1e-6) / 200.0;
        const double maeInt = computeMae(outPixels, hudlessB, 100, 900, 80, 500);
        const double maskErr = computeMae(outPixels, hudlessA, 970, 1190, 510, 690);
        const double parityErr = computeMae(outPixels, out64Inpaint, 0, kWidth, 0, kHeight);
        std::cout << "[Test 7] Scatter32 fallback (NeighborInpaint) interior MAE=" << maeInt
                  << " maskDelta=" << maskErr << " parity64=" << parityErr
                  << " | GPU: " << std::setprecision(4) << ms32 << std::setprecision(2) << " ms\n";
        CHECK(maeInt < 2.0);
        CHECK(maskErr == 0.0);
        CHECK(parityErr == 0.0);

        // Test 8: Near-plane depth boundary occlusion invariant (catches float32 depth-key wraparound).
        auto testNearPlane = [&](VulkanFrameWarp& w, bool revZ, const char* label) {
            std::vector<uint16_t> npHud(static_cast<size_t>(kWidth) * kHeight * 4);
            std::vector<float> npDepth(static_cast<size_t>(kWidth) * kHeight);
            const float fgD = revZ ? 1.0f : 0.0f;
            const float bgD = 0.5f;
            for (uint32_t y = 0; y < kHeight; ++y) {
                for (uint32_t x = 0; x < kWidth; ++x) {
                    const size_t i = static_cast<size_t>(y) * kWidth + x;
                    const bool fg = (x >= 600 && x < 640 && y >= 300 && y < 400);
                    npDepth[i] = fg ? fgD : bgD;
                    npHud[i * 4 + 0] = floatToHalf(fg ? 1.0f : 0.0f);
                    npHud[i * 4 + 1] = floatToHalf(fg ? 0.0f : 1.0f);
                    npHud[i * 4 + 2] = floatToHalf(0.0f);
                    npHud[i * 4 + 3] = floatToHalf(1.0f);
                }
            }
            const auto savedHud = hudlessA;
            hudlessA = npHud;
            uploadAll(npDepth);
            WarpDispatchConfig ncfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
            ncfg.options.useAsyncMatrixBuffer = true;
            ncfg.options.depthInverted = revZ;
            ncfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
            auto nplan = planFrameWarp(ncfg);
            WarpMatrixBuffer shear{};
            shear.targetToRendered = Mat4::identity();
            shear.renderedToTarget = Mat4::identity();
            // Shift fg (1.0 in RevZ, 0.0 in StdZ) by +0.02 NDC (+12.8 px right); bg (0.5) stays put.
            const float s = revZ ? 0.04f : -0.04f;
            shear.renderedToTarget.m[2 * 4 + 0] = s;
            shear.renderedToTarget.m[3 * 4 + 0] = -0.5f * s;

            VkCommandBufferBeginInfo nbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            pBeginCmd(cmd, &nbi);
            VkImageMemoryBarrier nob{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            nob.srcQueueFamilyIndex = nob.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            nob.image = imgOut.image;
            nob.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            nob.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            nob.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            nob.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            pBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &nob);
            WarpFrameToken nTok{};
            CHECK(w.record(cmd, nplan, views, &nTok));
            nob.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            nob.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            nob.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            nob.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            pBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &nob);
            pCopyImgToBuf(cmd, imgOut.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readOut.buffer, 1, &r);
            pEndCmd(cmd);
            CHECK(w.updateLateLatchMatrices(nTok, shear));
            CHECK(pSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
            CHECK(pWaitIdle(queue) == VK_SUCCESS);
            w.retireFrame(nTok);
            std::memcpy(outPixels.data(), readOut.mapped, rgbaBytes);

            const size_t probe = (static_cast<size_t>(350) * kWidth + 645) * 4;
            const float pr = halfToFloat(outPixels[probe + 0]);
            const float pg = halfToFloat(outPixels[probe + 1]);
            std::cout << "[Test 8] Near-plane " << label << " (" << (revZ ? "RevZ 1.0" : "StdZ 0.0")
                      << ") probe rgb=(" << pr << "," << pg << ")\n";
            CHECK(pr > 0.9f && pg < 0.1f);
            hudlessA = savedHud;
        };
        testNearPlane(warp, true, "Scatter64");
        testNearPlane(warp, false, "Scatter64");
        testNearPlane(warp32, true, "Scatter32");
        testNearPlane(warp32, false, "Scatter32");
        uploadAll(depthA);
        warp32.shutdown();
    }

    // Test 9: Multi-frame-in-flight UBO & descriptor set ring isolation (4 queued command buffers).
    {
        VkCommandBuffer mCmd[4] = {};
        VkCommandBufferAllocateInfo mbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        mbi.commandPool = cmdPool;
        mbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        mbi.commandBufferCount = 4;
        CHECK(pAllocCmd(device, &mbi, mCmd) == VK_SUCCESS);

        GpuBuffer mRead[4];
        const CameraState targets[4] = {camA, camC, camB, camA};
        const std::vector<uint16_t>* refs[4] = {&hudlessA, &hudlessC, &hudlessB, &hudlessA};
        const double maxMae[4] = {0.01, unwarpedC * 0.5, unwarpedB * 0.65, 0.01};

        WarpFrameToken mTok[4] = {};
        for (int i = 0; i < 4; ++i) {
            mRead[i] = {};
            makeBuf(rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, mRead[i]);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            pBeginCmd(mCmd[i], &bi);
            VkImageMemoryBarrier ob{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            ob.srcQueueFamilyIndex = ob.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ob.image = imgOut.image;
            ob.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            ob.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ob.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ob.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            pBarrier(mCmd[i], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ob);
            WarpDispatchConfig fcfg{kWidth, kHeight, kWidth, kHeight, static_cast<uint32_t>(i + 1), camA, targets[i], {}};
            fcfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
            CHECK(warp.record(mCmd[i], planFrameWarp(fcfg), views, &mTok[i]));
            ob.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            ob.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            ob.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            ob.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            pBarrier(mCmd[i], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ob);
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {kWidth, kHeight, 1};
            pCopyImgToBuf(mCmd[i], imgOut.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mRead[i].buffer, 1, &r);
            pEndCmd(mCmd[i]);
        }
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 4;
        si.pCommandBuffers = mCmd;
        CHECK(pSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        CHECK(pWaitIdle(queue) == VK_SUCCESS);
        for (int i = 0; i < 4; ++i) warp.retireFrame(mTok[i]);

        std::cout << "[Test 9] Multi-frame ring (4 queued cmd bufs):";
        for (int i = 0; i < 4; ++i) {
            std::memcpy(outPixels.data(), mRead[i].mapped, rgbaBytes);
            const double mae = computeMae(outPixels, *refs[i], 0, kWidth, 0, kHeight);
            std::cout << " f" << i << "=" << mae;
            CHECK(mae < maxMae[i]);
            if (mRead[i].mapped) pUnmap(device, mRead[i].memory);
            if (mRead[i].buffer) pDestroyBuf(device, mRead[i].buffer, nullptr);
            if (mRead[i].memory) pFreeMem(device, mRead[i].memory, nullptr);
        }
        std::cout << "\n";
    }

    // Test 10: 9th outstanding call rejected + discarded clear re-clears + 128 MiB limit check.
    {
        CHECK(warp.inFlightCount() == 0);
        WarpDispatchConfig fcfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camB, {}};
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        pBeginCmd(cmd, &bi);
        WarpFrameToken toks[VulkanFrameWarp::ringSize()] = {};
        for (uint32_t i = 0; i < VulkanFrameWarp::ringSize(); ++i) {
            CHECK(warp.record(cmd, planFrameWarp(fcfg), views, &toks[i]));
        }
        WarpFrameToken overflow{};
        CHECK(!warp.record(cmd, planFrameWarp(fcfg), views, &overflow));
        warp.discardFrame(toks[0]);
        CHECK(warp.record(cmd, planFrameWarp(fcfg), views, &overflow));
        warp.discardFrame(overflow);
        for (uint32_t i = 1; i < VulkanFrameWarp::ringSize(); ++i) warp.discardFrame(toks[i]);
        pEndCmd(cmd);
        CHECK(warp.inFlightCount() == 0);

        // Discarded clear command buffer must force re-clear on the next ScatterResolve.
        VulkanFrameWarp warpDisc;
        CHECK(warpDisc.init(wci));
        pBeginCmd(cmd, &bi);
        WarpFrameToken dropped{};
        CHECK(warpDisc.record(cmd, planFrameWarp(fcfg), views, &dropped));
        CHECK(dropped.clearedScatter);
        warpDisc.discardFrame(dropped);
        pEndCmd(cmd);
        pBeginCmd(cmd, &bi);
        WarpFrameToken next{};
        CHECK(warpDisc.record(cmd, planFrameWarp(fcfg), views, &next));
        CHECK(next.clearedScatter);
        pEndCmd(cmd);
        warpDisc.discardFrame(next);
        warpDisc.shutdown();

        // Compliant Vulkan 1.1 128 MiB maxStorageBufferRange must reject 8192x8192 (512 MiB).
        VulkanFrameWarp warpLim;
        auto wciLim = wci;
        wciLim.maxWidth = 8192;
        wciLim.maxHeight = 8192;
        wciLim.maxStorageBufferRange = 128ull * 1024ull * 1024ull;
        CHECK(!warpLim.init(wciLim));

        // High finding 4 invariants: Passthrough late-latch rejected & stale tokens ignored on recycled slot.
        pBeginCmd(cmd, &bi);
        WarpMatrixBuffer dummyMat{};
        WarpDispatchConfig pcfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
        WarpFrameToken passTok{};
        CHECK(warp.record(cmd, planFrameWarp(pcfg), views, &passTok));
        CHECK(!warp.updateLateLatchMatrices(passTok, dummyMat));
        warp.discardFrame(passTok);
        // Wrap the ring back onto passTok.slot with a fresh monotonic tokenId; stale passTok must be ignored.
        WarpFrameToken fillToks[VulkanFrameWarp::ringSize() - 1] = {};
        for (uint32_t i = 0; i < VulkanFrameWarp::ringSize() - 1; ++i) {
            CHECK(warp.record(cmd, planFrameWarp(fcfg), views, &fillToks[i]));
        }
        WarpFrameToken liveTok{};
        CHECK(warp.record(cmd, planFrameWarp(fcfg), views, &liveTok));
        CHECK(liveTok.tokenId != passTok.tokenId && liveTok.slot == passTok.slot);
        CHECK(!warp.updateLateLatchMatrices(passTok, dummyMat));
        warp.discardFrame(passTok);
        warp.retireFrame(passTok);
        CHECK(warp.inFlightCount() == VulkanFrameWarp::ringSize());
        warp.discardFrame(liveTok);
        for (auto& ft : fillToks) warp.discardFrame(ft);
        CHECK(warp.inFlightCount() == 0);
        // Bugbot Medium: outW == 0 or outH == 0 and null outToken must be rejected cleanly by record().
        {
            CHECK(!warp.record(cmd, planFrameWarp(pcfg), views, nullptr));
            WarpPlan zeroW = planFrameWarp(pcfg);
            zeroW.constants.outputSize[0] = 0;
            WarpFrameToken zTok{};
            CHECK(!warp.record(cmd, zeroW, views, &zTok) && !zTok.valid);
            WarpPlan zeroH = planFrameWarp(pcfg);
            zeroH.constants.outputSize[1] = 0;
            CHECK(!warp.record(cmd, zeroH, views, &zTok) && !zTok.valid);
            CHECK(warp.inFlightCount() == 0);
        }
        pEndCmd(cmd);

        std::cout << "[Test 10] Slot exhaustion, stale tokens, zero-dim, discard & 128 MiB SSBO limit: OK\n";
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
        uploadAll(bcDep);
        WarpMatrixBuffer negW{};
        negW.targetToRendered = Mat4::identity();
        negW.renderedToTarget = Mat4::identity();
        negW.renderedToTarget.m[2 * 4 + 3] = -2.0f;
        negW.renderedToTarget.m[0 * 4 + 0] = 0.0f;
        negW.renderedToTarget.m[1 * 4 + 1] = 0.0f;
        WarpDispatchConfig ncfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
        ncfg.options.useAsyncMatrixBuffer = true;
        ncfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
        runWarp(planFrameWarp(ncfg), 0, nullptr, &negW);
        const size_t center = (static_cast<size_t>(kHeight / 2) * kWidth + (kWidth / 2)) * 4;
        const float cr = halfToFloat(outPixels[center + 0]);
        const float cg = halfToFloat(outPixels[center + 1]);
        std::cout << "[Test 11] Behind-camera (w < 0) center rgb=(" << cr << "," << cg << ")\n";
        CHECK(cr < 0.05f && cg > 0.95f);
        hudlessA = savedHud;
    }

    // Test 12: HDR BackbufferDelta preserves values > 1.0; SDR clamps to 1.0.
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
        uploadAll(flatD);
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
        hudlessA = savedHud;
        backbufferA = savedBb;
        uploadAll(depthA);
    }

    // Test 13: Genuine Vulkan 1.1 device created WITHOUT shaderBufferInt64Atomics —
    // confirms auto 32-bit fallback AND executes a real NeighborInpaint render + readback on dev11.
    {
        VkPhysicalDeviceFeatures noI64Feats{};
        VkDeviceCreateInfo dci11{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci11.queueCreateInfoCount = 1;
        dci11.pQueueCreateInfos = &qci;
        dci11.pEnabledFeatures = &noI64Feats;
        VkDevice dev11 = VK_NULL_HANDLE;
        CHECK(vkCreateDevice(gpu, &dci11, nullptr, &dev11) == VK_SUCCESS);
        if (dev11) {
            auto gdpa11 = [&](auto& fn, const char* name) {
                fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(vkGetDeviceProcAddr(dev11, name));
            };
            PFN_vkDestroyDevice pDestroyDev11 = nullptr;
            PFN_vkGetDeviceQueue pGetQ11 = nullptr;
            PFN_vkCreateCommandPool pCreatePool11 = nullptr;
            PFN_vkDestroyCommandPool pDestroyPool11 = nullptr;
            PFN_vkAllocateCommandBuffers pAllocCmd11 = nullptr;
            PFN_vkBeginCommandBuffer pBeginCmd11 = nullptr;
            PFN_vkEndCommandBuffer pEndCmd11 = nullptr;
            PFN_vkQueueSubmit pSubmit11 = nullptr;
            PFN_vkQueueWaitIdle pWaitIdle11 = nullptr;
            PFN_vkCreateImage pCreateImg11 = nullptr;
            PFN_vkDestroyImage pDestroyImg11 = nullptr;
            PFN_vkCreateImageView pCreateView11 = nullptr;
            PFN_vkDestroyImageView pDestroyView11 = nullptr;
            PFN_vkGetImageMemoryRequirements pGetImgReq11 = nullptr;
            PFN_vkCreateBuffer pCreateBuf11 = nullptr;
            PFN_vkDestroyBuffer pDestroyBuf11 = nullptr;
            PFN_vkGetBufferMemoryRequirements pGetBufReq11 = nullptr;
            PFN_vkAllocateMemory pAllocMem11 = nullptr;
            PFN_vkFreeMemory pFreeMem11 = nullptr;
            PFN_vkBindImageMemory pBindImg11 = nullptr;
            PFN_vkBindBufferMemory pBindBuf11 = nullptr;
            PFN_vkMapMemory pMap11 = nullptr;
            PFN_vkUnmapMemory pUnmap11 = nullptr;
            PFN_vkCmdPipelineBarrier pBarrier11 = nullptr;
            PFN_vkCmdCopyBufferToImage pCopyB2I11 = nullptr;
            PFN_vkCmdCopyImageToBuffer pCopyI2B11 = nullptr;
            gdpa11(pDestroyDev11, "vkDestroyDevice");
            gdpa11(pGetQ11, "vkGetDeviceQueue");
            gdpa11(pCreatePool11, "vkCreateCommandPool");
            gdpa11(pDestroyPool11, "vkDestroyCommandPool");
            gdpa11(pAllocCmd11, "vkAllocateCommandBuffers");
            gdpa11(pBeginCmd11, "vkBeginCommandBuffer");
            gdpa11(pEndCmd11, "vkEndCommandBuffer");
            gdpa11(pSubmit11, "vkQueueSubmit");
            gdpa11(pWaitIdle11, "vkQueueWaitIdle");
            gdpa11(pCreateImg11, "vkCreateImage");
            gdpa11(pDestroyImg11, "vkDestroyImage");
            gdpa11(pCreateView11, "vkCreateImageView");
            gdpa11(pDestroyView11, "vkDestroyImageView");
            gdpa11(pGetImgReq11, "vkGetImageMemoryRequirements");
            gdpa11(pCreateBuf11, "vkCreateBuffer");
            gdpa11(pDestroyBuf11, "vkDestroyBuffer");
            gdpa11(pGetBufReq11, "vkGetBufferMemoryRequirements");
            gdpa11(pAllocMem11, "vkAllocateMemory");
            gdpa11(pFreeMem11, "vkFreeMemory");
            gdpa11(pBindImg11, "vkBindImageMemory");
            gdpa11(pBindBuf11, "vkBindBufferMemory");
            gdpa11(pMap11, "vkMapMemory");
            gdpa11(pUnmap11, "vkUnmapMemory");
            gdpa11(pBarrier11, "vkCmdPipelineBarrier");
            gdpa11(pCopyB2I11, "vkCmdCopyBufferToImage");
            gdpa11(pCopyI2B11, "vkCmdCopyImageToBuffer");

            VulkanFrameWarp warp11;
            auto wci11 = wci;
            wci11.device = dev11;
            wci11.hasBufferInt64Atomics = false;
            wci11.forceScatter32 = false; // Must auto-select 32-bit path!
            CHECK(warp11.init(wci11) && warp11.usingScatter32());

            VkQueue q11 = VK_NULL_HANDLE;
            pGetQ11(dev11, queueFamily, 0, &q11);
            VkCommandPoolCreateInfo cp11{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            cp11.queueFamilyIndex = queueFamily;
            cp11.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            VkCommandPool pool11 = VK_NULL_HANDLE;
            CHECK(pCreatePool11(dev11, &cp11, nullptr, &pool11) == VK_SUCCESS);
            VkCommandBufferAllocateInfo cba11{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cba11.commandPool = pool11;
            cba11.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cba11.commandBufferCount = 1;
            VkCommandBuffer cmd11 = VK_NULL_HANDLE;
            CHECK(pAllocCmd11(dev11, &cba11, &cmd11) == VK_SUCCESS);

            auto makeBuf11 = [&](VkDeviceSize size, VkBufferUsageFlags usage, GpuBuffer& b) {
                b.size = size;
                VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                bci.size = size;
                bci.usage = usage;
                CHECK(pCreateBuf11(dev11, &bci, nullptr, &b.buffer) == VK_SUCCESS);
                VkMemoryRequirements req{};
                pGetBufReq11(dev11, b.buffer, &req);
                VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                ai.allocationSize = req.size;
                ai.memoryTypeIndex = findMemType(memProps, req.memoryTypeBits,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                CHECK(pAllocMem11(dev11, &ai, nullptr, &b.memory) == VK_SUCCESS);
                CHECK(pBindBuf11(dev11, b.buffer, b.memory, 0) == VK_SUCCESS);
                CHECK(pMap11(dev11, b.memory, 0, size, 0, &b.mapped) == VK_SUCCESS);
            };
            auto makeImg11 = [&](VkFormat fmt, VkImageUsageFlags usage, GpuImage& img) {
                VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                ici.imageType = VK_IMAGE_TYPE_2D;
                ici.format = fmt;
                ici.extent = {kWidth, kHeight, 1};
                ici.mipLevels = 1;
                ici.arrayLayers = 1;
                ici.samples = VK_SAMPLE_COUNT_1_BIT;
                ici.tiling = VK_IMAGE_TILING_OPTIMAL;
                ici.usage = usage;
                CHECK(pCreateImg11(dev11, &ici, nullptr, &img.image) == VK_SUCCESS);
                VkMemoryRequirements req{};
                pGetImgReq11(dev11, img.image, &req);
                VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                ai.allocationSize = req.size;
                ai.memoryTypeIndex = findMemType(memProps, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                CHECK(pAllocMem11(dev11, &ai, nullptr, &img.memory) == VK_SUCCESS);
                CHECK(pBindImg11(dev11, img.image, img.memory, 0) == VK_SUCCESS);
                VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                iv.image = img.image;
                iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
                iv.format = fmt;
                iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                CHECK(pCreateView11(dev11, &iv, nullptr, &img.view) == VK_SUCCESS);
            };

            GpuImage h11{}, d11{}, m11{}, o11{};
            makeImg11(VK_FORMAT_R16G16B16A16_SFLOAT, srcUsage, h11);
            makeImg11(VK_FORMAT_R32_SFLOAT, srcUsage, d11);
            makeImg11(VK_FORMAT_R32_SFLOAT, srcUsage, m11);
            makeImg11(VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, o11);
            GpuBuffer uh11{}, ud11{}, um11{}, rd11{};
            makeBuf11(rgbaBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, uh11);
            makeBuf11(f32Bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, ud11);
            makeBuf11(f32Bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, um11);
            makeBuf11(rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, rd11);
            std::memcpy(uh11.mapped, hudlessA.data(), rgbaBytes);
            std::memcpy(ud11.mapped, depthA.data(), f32Bytes);
            std::memcpy(um11.mapped, mask.data(), f32Bytes);

            VkCommandBufferBeginInfo bi11{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            pBeginCmd11(cmd11, &bi11);
            auto push11 = [&](GpuImage& img, GpuBuffer& buf) {
                VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = img.image;
                b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                pBarrier11(cmd11, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
                VkBufferImageCopy r{};
                r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                r.imageExtent = {kWidth, kHeight, 1};
                pCopyB2I11(cmd11, buf.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
                b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                pBarrier11(cmd11, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            };
            push11(h11, uh11);
            push11(d11, ud11);
            push11(m11, um11);
            VkImageMemoryBarrier ob11{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            ob11.srcQueueFamilyIndex = ob11.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ob11.image = o11.image;
            ob11.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            ob11.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ob11.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ob11.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            pBarrier11(cmd11, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ob11);

            VulkanWarpViews v11{};
            v11.hudless = h11.view;
            v11.depth = d11.view;
            v11.noWarpMask = m11.view;
            v11.output = o11.view;
            WarpDispatchConfig cfg11{kWidth, kHeight, kWidth, kHeight, 42, camA, camB, {}};
            cfg11.options.holeFillMode = HoleFillMode::NeighborInpaint;
            cfg11.options.hasNoWarpMask = true;
            WarpFrameToken tok11{};
            CHECK(warp11.record(cmd11, planFrameWarp(cfg11), v11, &tok11) && tok11.valid && tok11.isScatter);

            ob11.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            ob11.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            ob11.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            ob11.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            pBarrier11(cmd11, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ob11);
            VkBufferImageCopy r11{};
            r11.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r11.imageExtent = {kWidth, kHeight, 1};
            pCopyI2B11(cmd11, o11.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rd11.buffer, 1, &r11);
            pEndCmd11(cmd11);
            VkSubmitInfo si11{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si11.commandBufferCount = 1;
            si11.pCommandBuffers = &cmd11;
            CHECK(pSubmit11(q11, 1, &si11, VK_NULL_HANDLE) == VK_SUCCESS);
            CHECK(pWaitIdle11(q11) == VK_SUCCESS);
            warp11.retireFrame(tok11);

            std::vector<uint16_t> out11(static_cast<size_t>(kWidth) * kHeight * 4);
            std::memcpy(out11.data(), rd11.mapped, rgbaBytes);
            const double maeInt11 = computeMae(out11, hudlessB, 100, 900, 80, 500);
            const double maskErr11 = computeMae(out11, hudlessA, 970, 1190, 510, 690);
            std::cout << "[Test 13] Vulkan 1.1 no-int64 device render: usingScatter32="
                      << (warp11.usingScatter32() ? "YES" : "NO")
                      << " interior MAE=" << maeInt11 << " maskDelta=" << maskErr11 << "\n";
            CHECK(maeInt11 < 2.5);
            CHECK(maskErr11 == 0.0);

            warp11.shutdown();
            auto killImg11 = [&](GpuImage& img) {
                if (img.view) pDestroyView11(dev11, img.view, nullptr);
                if (img.image) pDestroyImg11(dev11, img.image, nullptr);
                if (img.memory) pFreeMem11(dev11, img.memory, nullptr);
            };
            auto killBuf11 = [&](GpuBuffer& b) {
                if (b.mapped) pUnmap11(dev11, b.memory);
                if (b.buffer) pDestroyBuf11(dev11, b.buffer, nullptr);
                if (b.memory) pFreeMem11(dev11, b.memory, nullptr);
            };
            killImg11(h11); killImg11(d11); killImg11(m11); killImg11(o11);
            killBuf11(uh11); killBuf11(ud11); killBuf11(um11); killBuf11(rd11);
            pDestroyPool11(dev11, pool11, nullptr);
            if (pDestroyDev11) pDestroyDev11(dev11, nullptr);
        }
    }

    // Test 14: Typed UNORM outputs and record-time rejection of a view-format mismatch.
    for (VkFormat format : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_B8G8R8A8_UNORM}) {
        const bool bgra = format == VK_FORMAT_B8G8R8A8_UNORM;
        if (bgra && !formatlessBgra8) {
            std::cout << "[Test 14] BGRA8 formatless storage writes unavailable\n";
            continue;
        }
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(gpu, format, &properties);
        if ((properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) == 0) {
            std::cout << "[Test 14] Format " << format << " lacks storage support\n";
            continue;
        }
        const bool packed10 = format == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        const std::string suffix = packed10 ? ".rgb10_a2.spv" : (bgra ? ".bgra8.spv" : ".rgba8.spv");
        const auto gather = loadSpirv(spvDir + "/latewarp_gather.comp" + suffix);
        const auto resolve = loadSpirv(spvDir + "/latewarp_resolve.comp" + suffix);
        const auto resolve32 = loadSpirv(spvDir + "/latewarp_resolve32.comp" + suffix);
        auto variantInfo = wci;
        variantInfo.outputFormat = format;
        variantInfo.allowFormatlessBgra8 = bgra && formatlessBgra8;
        variantInfo.gatherSpirv = gather.data();
        variantInfo.gatherSpirvSizeBytes = gather.size() * sizeof(uint32_t);
        variantInfo.resolveSpirv = resolve.data();
        variantInfo.resolveSpirvSizeBytes = resolve.size() * sizeof(uint32_t);
        variantInfo.resolve32Spirv = resolve32.data();
        variantInfo.resolve32SpirvSizeBytes = resolve32.size() * sizeof(uint32_t);
        VulkanFrameWarp variant;
        const bool initialized = variant.init(variantInfo);
        CHECK(initialized);
        if (!initialized) continue;

        GpuImage unormOut{};
        makeImg(format, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, unormOut);
        auto variantViews = views;
        variantViews.output = unormOut.view;
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 1, camA, camA, {}};
        auto plan = planFrameWarp(cfg);
        for (auto path : {WarpPath::Gather, WarpPath::ScatterResolve}) {
            plan.path = path;
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            CHECK(pBeginCmd(cmd, &bi) == VK_SUCCESS);
            VkImageMemoryBarrier ob{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            ob.srcQueueFamilyIndex = ob.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ob.image = unormOut.image;
            ob.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            ob.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ob.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ob.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            pBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                     0, 0, nullptr, 0, nullptr, 1, &ob);
            WarpFrameToken token{};
            variantViews.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
            CHECK(!variant.record(cmd, plan, variantViews, &token) && !token.valid);
            variantViews.outputFormat = format;
            CHECK(variant.record(cmd, plan, variantViews, &token));
            ob.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            ob.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            ob.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            ob.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            pBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     0, 0, nullptr, 0, nullptr, 1, &ob);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {kWidth, kHeight, 1};
            pCopyImgToBuf(cmd, unormOut.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readOut.buffer, 1, &region);
            CHECK(pEndCmd(cmd) == VK_SUCCESS);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            CHECK(pSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
            CHECK(pWaitIdle(queue) == VK_SUCCESS);
            variant.retireFrame(token);

            const auto pixel = (static_cast<size_t>(kHeight / 2) * kWidth + kWidth / 2) * 4;
            uint32_t output = 0;
            std::memcpy(&output, static_cast<const uint8_t*>(readOut.mapped) + pixel, sizeof(output));
            const uint32_t bits = packed10 ? 10u : 8u;
            const uint32_t full = (1u << bits) - 1u;
            for (uint32_t channel = 0; channel < 3; ++channel) {
                const uint32_t storedChannel = bgra ? 2u - channel : channel;
                const auto sample = static_cast<int>((output >> (bits * storedChannel)) & full);
                const auto expected = static_cast<int>(std::lround(
                    std::clamp(halfToFloat(hudlessA[pixel + channel]), 0.0f, 1.0f) * full));
                CHECK(std::abs(sample - expected) <= 1);
            }
            CHECK((output >> (bits * 3)) == (packed10 ? 3u : 255u));
        }
        variant.shutdown();
        pDestroyView(device, unormOut.view, nullptr);
        pDestroyImage(device, unormOut.image, nullptr);
        pFreeMem(device, unormOut.memory, nullptr);
        std::cout << "[Test 14] Format " << format << " gather/scatter readback checked\n";
    }

    // Test 15: Recover a hidden stripe from history and reject it when its depth disagrees.
    {
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t i = static_cast<size_t>(y) * kWidth + x;
                const bool pole = x >= 618 && x < 642;
                hudlessA[i * 4] = floatToHalf(pole ? 1.0f : 0.0f);
                hudlessA[i * 4 + 1] = floatToHalf(pole ? 0.0f : 1.0f);
                hudlessA[i * 4 + 2] = floatToHalf(0.0f);
                hudlessA[i * 4 + 3] = floatToHalf(1.0f);
                backbufferA[i * 4] = floatToHalf(0.0f);
                backbufferA[i * 4 + 1] = floatToHalf(pole ? 0.0f : 1.0f);
                backbufferA[i * 4 + 2] = floatToHalf(pole ? 1.0f : 0.0f);
                backbufferA[i * 4 + 3] = floatToHalf(1.0f);
                depthA[i] = pole ? 0.8f : 0.2f;
                mask[i] = 0.2f;
            }
        }
        uploadAll(depthA);
        WarpDispatchConfig cfg{kWidth, kHeight, kWidth, kHeight, 0, camA, camA, {}};
        cfg.targetCamera.worldToView = makeView(0.0f, 0.0f, {0.08f, 0.0f, 0.0f});
        const auto spatialPlan = planFrameWarp(cfg);
        CHECK(spatialPlan.path == WarpPath::ScatterResolve);
        runWarp(spatialPlan, 0, nullptr);
        const auto spatial = outPixels;

        cfg.historyCamera = camA;
        const auto historyPlan = planFrameWarp(cfg);
        CHECK((historyPlan.constants.flags & kWarpHasHistory) != 0u);
        runWarp(historyPlan, 0, nullptr);
        uint32_t recovered = 0;
        for (size_t i = 2; i < outPixels.size(); i += 4) {
            if (halfToFloat(outPixels[i]) > 0.5f && spatial[i] == 0u) ++recovered;
        }
        CHECK(recovered > kHeight);
        cfg.historyConfidenceInAlpha = true;
        const auto confidencePlan = planFrameWarp(cfg);
        benchmarkTemporalFill(runWarp, spatialPlan, historyPlan, confidencePlan);
        runWarp(historyPlan, 0, nullptr);
        if (!warp.usingScatter32()) {
            const auto fastPath = outPixels;
            auto fallbackInfo = wci;
            fallbackInfo.forceScatter32 = true;
            CHECK(warp.init(fallbackInfo));
            runWarp(historyPlan, 0, nullptr);
            CHECK(outPixels == fastPath);
        }

        // The depth still matches. A moving object must not contribute stale
        // color when the caller marks its history unreliable.
        const auto trusted = outPixels;
        CHECK((confidencePlan.constants.flags & kWarpHistoryConfidence) != 0);
        runWarp(confidencePlan, 0, nullptr);
        CHECK(outPixels == trusted);
        for (size_t i = 3; i < backbufferA.size(); i += 4) backbufferA[i] = floatToHalf(0.5f);
        uploadAll(depthA);
        runWarp(confidencePlan, 0, nullptr);
        uint32_t partial = 0;
        for (size_t i = 2; i < outPixels.size(); i += 4) {
            if (halfToFloat(trusted[i]) > 0.5f && spatial[i] == 0u &&
                std::abs(halfToFloat(outPixels[i]) - 0.5f * halfToFloat(trusted[i])) < 0.001f) ++partial;
        }
        CHECK(partial == recovered);
        for (size_t i = 3; i < backbufferA.size(); i += 4) backbufferA[i] = 0;
        uploadAll(depthA);
        runWarp(confidencePlan, 0, nullptr);
        CHECK(outPixels == spatial);
        runWarp(historyPlan, 0, nullptr);
        CHECK(outPixels == trusted);
        for (size_t i = 3; i < backbufferA.size(); i += 4) backbufferA[i] = floatToHalf(1.0f);
        std::fill(mask.begin(), mask.end(), 0.8f);
        uploadAll(depthA);
        runWarp(historyPlan, 0, nullptr);
        CHECK(outPixels == spatial);

        // Built-in anchor color-consistency rejection (NO caller alpha mask):
        // Depth matches everywhere, but history background shifted color (0,1,0) -> (1,0.25,0).
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t i = static_cast<size_t>(y) * kWidth + x;
                const bool pole = x >= 618 && x < 642;
                backbufferA[i * 4 + 0] = floatToHalf(pole ? 0.0f : 1.0f);
                backbufferA[i * 4 + 1] = floatToHalf(pole ? 0.0f : 0.25f);
                backbufferA[i * 4 + 2] = floatToHalf(pole ? 1.0f : 0.0f);
                backbufferA[i * 4 + 3] = floatToHalf(1.0f);
            }
        }
        std::fill(mask.begin(), mask.end(), 0.2f);
        uploadAll(depthA);
        runWarp(historyPlan, 0, nullptr);
        CHECK(outPixels == spatial);
        // Small noise/exposure drift (< 0.15 relative error) must still recover trusted history.
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t i = static_cast<size_t>(y) * kWidth + x;
                const bool pole = x >= 618 && x < 642;
                backbufferA[i * 4 + 0] = floatToHalf(pole ? 0.0f : 0.0f);
                backbufferA[i * 4 + 1] = floatToHalf(pole ? 0.0f : 0.94f);
                backbufferA[i * 4 + 2] = floatToHalf(pole ? 1.0f : 0.0f);
                backbufferA[i * 4 + 3] = floatToHalf(1.0f);
            }
        }
        uploadAll(depthA);
        runWarp(historyPlan, 0, nullptr);
        uint32_t driftRecovered = 0;
        for (size_t i = 2; i < outPixels.size(); i += 4) {
            if (halfToFloat(trusted[i]) > 0.5f && spatial[i] == 0u &&
                std::abs(halfToFloat(outPixels[i]) - halfToFloat(trusted[i])) < 0.001f) ++driftRecovered;
        }
        CHECK(driftRecovered == recovered);
        std::cout << "[Test 15] Temporal fill recovered " << recovered << " blue pixels (color-shift rejected)\n";
    }

    // Test 16: Wide-hole (>15 px, ~36 px disocclusion band) depth-aware fallback on RevZ & StdZ
    // + 64-bit/32-bit parity check.
    {
        auto makeZProj = [&](bool rev) {
            Mat4 p = makePerspective(kFovY, static_cast<float>(kWidth) / kHeight, kNear, kFar);
            if (!rev) {
                const double f = kFar, n = kNear;
                p.at(2, 2) = static_cast<float>(f / (f - n));
                p.at(3, 2) = static_cast<float>(-f * n / (f - n));
            }
            return p;
        };
        auto zDepth = [](const Mat4& p, float zView) {
            const Vec4 clip = transform({0.0f, 0.0f, zView, 1.0f}, p);
            return clip.z / clip.w;
        };
        for (int z = 0; z < 2; ++z) {
            const bool revZ = (z == 0);
            const Mat4 zp = makeZProj(revZ);
            const float fgZ = zDepth(zp, 2.0f);
            const float bgZ = zDepth(zp, 25.0f);
            for (uint32_t y = 0; y < kHeight; ++y) {
                for (uint32_t x = 0; x < kWidth; ++x) {
                    const size_t i = static_cast<size_t>(y) * kWidth + x;
                    const bool isFg = (x >= 360 && x < 640);
                    hudlessA[i * 4 + 0] = floatToHalf(isFg ? 1.0f : 0.0f);
                    hudlessA[i * 4 + 1] = floatToHalf(isFg ? 0.0f : 1.0f);
                    hudlessA[i * 4 + 2] = floatToHalf(0.0f);
                    hudlessA[i * 4 + 3] = floatToHalf(1.0f);
                    depthA[i] = isFg ? fgZ : bgZ;
                }
            }
            uploadAll(depthA);
            const CameraState cA{makeView(0.0f, 0.0f, {0.0f, 0.0f, 0.0f}), zp};
            const CameraState cT{makeView(0.0f, 0.0f, {0.13f, 0.0f, 0.0f}), zp};
            WarpDispatchConfig wcfg{kWidth, kHeight, kWidth, kHeight, 1, cA, cT, {}};
            wcfg.options.depthInverted = revZ;
            wcfg.options.holeFillMode = HoleFillMode::UnwarpedFallback;
            runWarp(planFrameWarp(wcfg), 0, nullptr);
            int unwRed = 0;
            for (uint32_t x = 602; x < 636; ++x) {
                const size_t p = (static_cast<size_t>(360) * kWidth + x) * 4;
                if (halfToFloat(outPixels[p + 0]) > 0.9f) ++unwRed;
            }
            CHECK(unwRed > 25);

            wcfg.options.holeFillMode = HoleFillMode::NeighborInpaint;
            const auto widePlan = planFrameWarp(wcfg);
            runWarp(widePlan, 0, nullptr);
            int redBleed = 0;
            int darkHoles = 0;
            for (uint32_t y : {180u, 360u, 540u}) {
                for (uint32_t x = 602; x < 636; ++x) {
                    const size_t p = (static_cast<size_t>(y) * kWidth + x) * 4;
                    const float r = halfToFloat(outPixels[p + 0]);
                    const float g = halfToFloat(outPixels[p + 1]);
                    if (r > 0.1f) ++redBleed;
                    if (g < 0.8f && r < 0.1f) ++darkHoles;
                }
            }
            // Note: Test 15 may have switched `warp` to scatter32 when checking fast/fallback parity;
            // explicitly compare 64-bit (when supported) against 32-bit for exact wide-hole parity.
            double wideParity = 0.0;
            if (gpuHasI64Atomics) {
                const auto wide32 = outPixels;
                auto fastInfo = wci;
                fastInfo.forceScatter32 = false;
                CHECK(warp.init(fastInfo));
                runWarp(widePlan, 0, nullptr);
                wideParity = computeMae(outPixels, wide32, 0, kWidth, 0, kHeight);
                CHECK(wideParity == 0.0);
                auto fbInfo = wci;
                fbInfo.forceScatter32 = true;
                CHECK(warp.init(fbInfo));
            }
            std::cout << "[Test 16." << (z + 1) << "] Wide-hole 34px band (" << (revZ ? "RevZ" : "StdZ")
                      << "): unwRed=" << unwRed << " redBleed=" << redBleed
                      << " darkHoles=" << darkHoles << " parity64=" << wideParity << "\n";
            CHECK(redBleed == 0);
            CHECK(darkHoles == 0);
        }
    }

    // Test 17: Border out-of-bounds clamp & projection-jitter alignment (Passthrough, Gather, Scatter).
    {
        renderCamera(camA, posA, hudlessA, depthA);
        std::fill(mask.begin(), mask.end(), 0.0f);
        for (uint32_t y = 500; y < 700; ++y) {
            for (uint32_t x = 960; x < 1200; ++x) {
                mask[static_cast<size_t>(y) * kWidth + x] = 1.0f;
            }
        }
        uploadAll(depthA);
        auto applyJitter = [](Mat4 p, ProjectionJitterNdc j) {
            for (int r = 0; r < 4; ++r) {
                p.at(r, 0) = std::fma(j.x, p.at(r, 3), p.at(r, 0));
                p.at(r, 1) = std::fma(j.y, p.at(r, 3), p.at(r, 1));
            }
            return p;
        };
        const ProjectionJitterNdc jA{0.5f / static_cast<float>(kWidth), -0.5f / static_cast<float>(kHeight)};
        const ProjectionJitterNdc jB{-0.75f / static_cast<float>(kWidth), 0.25f / static_cast<float>(kHeight)};
        const CameraState camAJ{camA.worldToView, applyJitter(camA.viewToClip, jA)};
        const CameraState camAJ2{camA.worldToView, applyJitter(camA.viewToClip, jB)};
        const CameraState camCJ{camC.worldToView, applyJitter(camC.viewToClip, jB)};
        const CameraState camBJ{camB.worldToView, applyJitter(camB.viewToClip, jB)};

        WarpDispatchConfig jpCfg{kWidth, kHeight, kWidth, kHeight, 1, camAJ, camAJ2, {}};
        jpCfg.renderedProjectionJitter = jA;
        jpCfg.targetProjectionJitter = jB;
        const auto jpPlan = planFrameWarp(jpCfg);
        CHECK(jpPlan.valid && jpPlan.path == WarpPath::Passthrough);
        runWarp(jpPlan, 0, nullptr);
        CHECK(computeMae(outPixels, hudlessA, 0, kWidth, 0, kHeight) == 0.0);

        WarpDispatchConfig gRef{kWidth, kHeight, kWidth, kHeight, 1, camA, camC, {}};
        runWarp(planFrameWarp(gRef), 0, nullptr);
        const auto gRefOut = outPixels;
        WarpDispatchConfig gJit{kWidth, kHeight, kWidth, kHeight, 1, camAJ, camCJ, {}};
        gJit.renderedProjectionJitter = jA;
        gJit.targetProjectionJitter = jB;
        const auto gJitPlan = planFrameWarp(gJit);
        CHECK(gJitPlan.valid && gJitPlan.path == WarpPath::Gather);
        runWarp(gJitPlan, 0, nullptr);
        const double gJitMae = computeMae(outPixels, gRefOut, 0, kWidth, 0, kHeight);
        CHECK(gJitMae < 0.01);

        WarpDispatchConfig sRef{kWidth, kHeight, kWidth, kHeight, 42, camA, camB, {}};
        sRef.options.hasNoWarpMask = true;
        runWarp(planFrameWarp(sRef), 0, nullptr);
        const auto sRefOut = outPixels;
        WarpDispatchConfig sJit{kWidth, kHeight, kWidth, kHeight, 42, camAJ, camBJ, {}};
        sJit.options.hasNoWarpMask = true;
        sJit.renderedProjectionJitter = jA;
        sJit.targetProjectionJitter = jB;
        const auto sJitPlan = planFrameWarp(sJit);
        CHECK(sJitPlan.valid && sJitPlan.path == WarpPath::ScatterResolve);
        runWarp(sJitPlan, 0, nullptr);
        const double sJitMae = computeMae(outPixels, sRefOut, 0, kWidth, 0, kHeight);
        CHECK(sJitMae < 0.05);

        WarpDispatchConfig nanCfg = jpCfg;
        nanCfg.renderedProjectionJitter = {std::numeric_limits<float>::quiet_NaN(), 0.0f};
        CHECK(!planFrameWarp(nanCfg).valid);
        nanCfg = jpCfg;
        nanCfg.historyCamera = camA;
        nanCfg.historyProjectionJitter = {std::numeric_limits<float>::infinity(), 0.0f};
        CHECK(!planFrameWarp(nanCfg).valid);

        const CameraState camFar{makeView(15.0f, 0.0f, posA), proj};
        WarpDispatchConfig bCfg{kWidth, kHeight, kWidth, kHeight, 7, camA, camFar, {}};
        bCfg.options.hasNoWarpMask = true;
        runWarp(planFrameWarp(bCfg), 0, nullptr);
        int nonFinite = 0;
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                if (x == 0 || x == kWidth - 1 || y == 0 || y == kHeight - 1) {
                    const size_t p = (static_cast<size_t>(y) * kWidth + x) * 4;
                    for (int c = 0; c < 3; ++c) {
                        if (!std::isfinite(halfToFloat(outPixels[p + c]))) ++nonFinite;
                    }
                }
            }
        }
        const double bMaskErr = computeMae(outPixels, hudlessA, 970, 1190, 510, 690);
        std::cout << "[Test 17] Jitter (gMAE=" << gJitMae << " sMAE=" << sJitMae
                  << ") & border (nonFinite=" << nonFinite << " maskDelta=" << bMaskErr << ")\n";
        CHECK(nonFinite == 0);
        CHECK(bMaskErr == 0.0);
    }

    warp.shutdown();
    pDestroyQP(device, queryPool, nullptr);
    auto killImg = [&](GpuImage& img) {
        if (img.view) pDestroyView(device, img.view, nullptr);
        if (img.image) pDestroyImage(device, img.image, nullptr);
        if (img.memory) pFreeMem(device, img.memory, nullptr);
    };
    auto killBuf = [&](GpuBuffer& b) {
        if (b.mapped) pUnmap(device, b.memory);
        if (b.buffer) pDestroyBuf(device, b.buffer, nullptr);
        if (b.memory) pFreeMem(device, b.memory, nullptr);
    };
    killImg(imgHudless); killImg(imgDepth); killImg(imgUi); killImg(imgMask); killImg(imgBb); killImg(imgOut);
    killBuf(upHudless); killBuf(upDepth); killBuf(upUi); killBuf(upMask); killBuf(upBb); killBuf(readOut);
    killBuf(externalMatrices);
    pDestroyPool(device, cmdPool, nullptr);
    pDestroyDevice(device, nullptr);
    vkDestroyInstance(instance, nullptr);

    std::cout << "\nVulkan warp selftest: " << g_passed << " passed, " << g_failed << " failed." << std::endl;
    return g_failed == 0 ? 0 : 1;
}
