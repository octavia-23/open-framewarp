#ifndef WIN32_LEAN_AND_MEAN
#   define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#   define NOMINMAX
#endif

#include "optiscaler_bridge_vk.hpp"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

using namespace open_reflex::optiscaler::vk;

constexpr uint32_t kWidth = 320;
constexpr uint32_t kHeight = 180;
constexpr uint32_t kResizeWidth = 256;
constexpr uint32_t kResizeHeight = 144;
constexpr float kNear = 0.1f;
constexpr float kFar = 200.0f;
constexpr float kTanY = 0.57735027f; // tan(30 deg)
constexpr float kTanX = kTanY * (static_cast<float>(kWidth) / static_cast<float>(kHeight));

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

std::wstring exeDirectory()
{
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring path(buf, len);
    const size_t sep = path.find_last_of(L"\\/");
    return sep == std::wstring::npos ? L"." : path.substr(0, sep);
}

std::wstring resolveArgOrDefault(int argc, char** argv, int idx, const std::wstring& fallback)
{
    if (argc <= idx || !argv[idx] || !argv[idx][0]) return fallback;
    const int needed = MultiByteToWideChar(CP_UTF8, 0, argv[idx], -1, nullptr, 0);
    if (needed <= 1) return fallback;
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, argv[idx], -1, out.data(), needed);
    return out;
}

uint32_t findMemoryType(VkPhysicalDevice phys, uint32_t bits, VkMemoryPropertyFlags required)
{
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(phys, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) != 0u && (props.memoryTypes[i].propertyFlags & required) == required) {
            return i;
        }
    }
    return UINT32_MAX;
}

struct GpuImage {
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;

    bool create(VkPhysicalDevice phys, VkDevice dev, uint32_t w, uint32_t h, VkFormat fmt,
                VkImageUsageFlags usage, VkImageAspectFlags aspect)
    {
        destroy();
        device = dev;
        width = w;
        height = h;
        format = fmt;
        VkImageCreateInfo ii{};
        ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = fmt;
        ii.extent = {w, h, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = usage;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(dev, &ii, nullptr, &image) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(dev, image, &req);
        const uint32_t memIdx = findMemoryType(phys, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (memIdx == UINT32_MAX) return false;
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memIdx;
        if (vkAllocateMemory(dev, &ai, nullptr, &memory) != VK_SUCCESS ||
            vkBindImageMemory(dev, image, memory, 0) != VK_SUCCESS) {
            return false;
        }
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = fmt;
        vi.subresourceRange = {aspect, 0, 1, 0, 1};
        return vkCreateImageView(dev, &vi, nullptr, &view) == VK_SUCCESS;
    }

    void destroy()
    {
        if (device == VK_NULL_HANDLE) return;
        if (view != VK_NULL_HANDLE) vkDestroyImageView(device, view, nullptr);
        if (image != VK_NULL_HANDLE) vkDestroyImage(device, image, nullptr);
        if (memory != VK_NULL_HANDLE) vkFreeMemory(device, memory, nullptr);
        view = VK_NULL_HANDLE;
        image = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
        device = VK_NULL_HANDLE;
    }

    ~GpuImage() { destroy(); }
};

struct StagingBuffer {
    VkDevice device = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;

    bool create(VkPhysicalDevice phys, VkDevice dev, VkDeviceSize bytes, VkBufferUsageFlags usage)
    {
        destroy();
        device = dev;
        size = bytes;
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = bytes;
        bi.usage = usage;
        if (vkCreateBuffer(dev, &bi, nullptr, &buffer) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(dev, buffer, &req);
        const uint32_t memIdx = findMemoryType(
            phys, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (memIdx == UINT32_MAX) return false;
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memIdx;
        if (vkAllocateMemory(dev, &ai, nullptr, &memory) != VK_SUCCESS ||
            vkBindBufferMemory(dev, buffer, memory, 0) != VK_SUCCESS ||
            vkMapMemory(dev, memory, 0, bytes, 0, &mapped) != VK_SUCCESS) {
            return false;
        }
        return true;
    }

    void destroy()
    {
        if (device == VK_NULL_HANDLE) return;
        if (mapped) vkUnmapMemory(device, memory);
        if (buffer != VK_NULL_HANDLE) vkDestroyBuffer(device, buffer, nullptr);
        if (memory != VK_NULL_HANDLE) vkFreeMemory(device, memory, nullptr);
        mapped = nullptr;
        buffer = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
        device = VK_NULL_HANDLE;
    }

    ~StagingBuffer() { destroy(); }
};

void barrier(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
             VkImageLayout oldL, VkImageLayout newL,
             VkPipelineStageFlags srcS, VkAccessFlags srcA,
             VkPipelineStageFlags dstS, VkAccessFlags dstA)
{
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = srcA;
    b.dstAccessMask = dstA;
    b.oldLayout = oldL;
    b.newLayout = newL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
}

struct VulkanCtx {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    bool hasInt64Atomics = false;

    bool init()
    {
        VkApplicationInfo app{};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.pApplicationName = "test_optiscaler_bridge_vk";
        app.apiVersion = VK_API_VERSION_1_2;

        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app;
        if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) {
            app.apiVersion = VK_API_VERSION_1_1;
            if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
        }

        uint32_t count = 0;
        if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS || count == 0) return false;
        std::vector<VkPhysicalDevice> devs(count);
        vkEnumeratePhysicalDevices(instance, &count, devs.data());

        for (auto pd : devs) {
            VkPhysicalDeviceProperties p{};
            vkGetPhysicalDeviceProperties(pd, &p);
            uint32_t qfCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, nullptr);
            std::vector<VkQueueFamilyProperties> qfs(qfCount);
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, qfs.data());
            uint32_t chosen = UINT32_MAX;
            for (uint32_t i = 0; i < qfCount; ++i) {
                if ((qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                    (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
                    chosen = i;
                    break;
                }
            }
            if (chosen == UINT32_MAX) continue;
            if (phys == VK_NULL_HANDLE || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                phys = pd;
                queueFamily = chosen;
                if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) break;
            }
        }
        if (phys == VK_NULL_HANDLE) return false;

        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(phys, &props);
        VkPhysicalDeviceVulkan12Features v12{};
        v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        if (props.apiVersion >= VK_API_VERSION_1_2) {
            VkPhysicalDeviceFeatures2 f2{};
            f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            f2.pNext = &v12;
            vkGetPhysicalDeviceFeatures2(phys, &f2);
            hasInt64Atomics = (v12.shaderBufferInt64Atomics == VK_TRUE);
        }

        const float priority = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = queueFamily;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;

        VkPhysicalDeviceVulkan12Features enableV12{};
        enableV12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        enableV12.shaderBufferInt64Atomics = hasInt64Atomics ? VK_TRUE : VK_FALSE;

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        if (hasInt64Atomics) dci.pNext = &enableV12;
        if (vkCreateDevice(phys, &dci, nullptr, &device) != VK_SUCCESS) return false;
        vkGetDeviceQueue(device, queueFamily, 0, &queue);

        VkCommandPoolCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = queueFamily;
        if (vkCreateCommandPool(device, &pci, nullptr, &pool) != VK_SUCCESS) return false;

        std::cout << "GPU: " << props.deviceName
                  << " (int64Atomics=" << (hasInt64Atomics ? "1" : "0") << ")\n";
        return true;
    }

    VkCommandBuffer allocCmd() const
    {
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        if (vkAllocateCommandBuffers(device, &ai, &cmd) != VK_SUCCESS) return VK_NULL_HANDLE;
        return cmd;
    }

    bool submitAndWait(VkCommandBuffer cmd) const
    {
        VkFenceCreateInfo fi{};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkFence fence = VK_NULL_HANDLE;
        if (vkCreateFence(device, &fi, nullptr, &fence) != VK_SUCCESS) return false;
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        const bool ok = (vkQueueSubmit(queue, 1, &si, fence) == VK_SUCCESS) &&
                        (vkWaitForFences(device, 1, &fence, VK_TRUE, 5'000'000'000ULL) == VK_SUCCESS);
        vkDestroyFence(device, fence, nullptr);
        return ok;
    }

    void destroy()
    {
        if (device != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(device);
            if (pool != VK_NULL_HANDLE) vkDestroyCommandPool(device, pool, nullptr);
            vkDestroyDevice(device, nullptr);
        }
        if (instance != VK_NULL_HANDLE) vkDestroyInstance(instance, nullptr);
        pool = VK_NULL_HANDLE;
        device = VK_NULL_HANDLE;
        instance = VK_NULL_HANDLE;
    }

    ~VulkanCtx() { destroy(); }
};

struct SceneResources {
    GpuImage hudless;
    GpuImage backbuffer;
    GpuImage depth;
    StagingBuffer readback;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<float> expectedRgba;

    bool init(const VulkanCtx& ctx, uint32_t w, uint32_t h)
    {
        width = w;
        height = h;
        const VkDeviceSize colorBytes = static_cast<VkDeviceSize>(w) * h * 4u * sizeof(uint16_t);
        const VkDeviceSize depthBytes = static_cast<VkDeviceSize>(w) * h * sizeof(float);

        if (!hudless.create(ctx.phys, ctx.device, w, h, VK_FORMAT_R16G16B16A16_SFLOAT,
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT) ||
            !backbuffer.create(ctx.phys, ctx.device, w, h, VK_FORMAT_R16G16B16A16_SFLOAT,
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT) ||
            !depth.create(ctx.phys, ctx.device, w, h, VK_FORMAT_R32_SFLOAT,
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT) ||
            !readback.create(ctx.phys, ctx.device, colorBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            return false;
        }

        StagingBuffer colorStage;
        StagingBuffer depthStage;
        if (!colorStage.create(ctx.phys, ctx.device, colorBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
            !depthStage.create(ctx.phys, ctx.device, depthBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
            return false;
        }

        auto* colorHalf = static_cast<uint16_t*>(colorStage.mapped);
        auto* depthF = static_cast<float*>(depthStage.mapped);
        expectedRgba.resize(static_cast<size_t>(w) * h * 4u);

        // Simple deterministic test scene: gradient background + central foreground box (Reversed-Z).
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const bool inBox = (x >= w / 3 && x < (2 * w) / 3 && y >= h / 3 && y < (2 * h) / 3);
                const float r = inBox ? 0.9f : (static_cast<float>(x) / static_cast<float>(w));
                const float g = inBox ? 0.2f : (static_cast<float>(y) / static_cast<float>(h));
                const float b = inBox ? 0.15f : 0.35f;
                const float viewZ = inBox ? 4.0f : 20.0f;
                // Infinite reversed-Z: ndcZ = near / viewZ (matches projectionMatrix farZ=0).
                const float ndcZ = kNear / viewZ;
                const size_t i = static_cast<size_t>(y) * w + x;
                colorHalf[i * 4 + 0] = floatToHalf(r);
                colorHalf[i * 4 + 1] = floatToHalf(g);
                colorHalf[i * 4 + 2] = floatToHalf(b);
                colorHalf[i * 4 + 3] = floatToHalf(1.0f);
                depthF[i] = ndcZ;
                expectedRgba[i * 4 + 0] = halfToFloat(colorHalf[i * 4 + 0]);
                expectedRgba[i * 4 + 1] = halfToFloat(colorHalf[i * 4 + 1]);
                expectedRgba[i * 4 + 2] = halfToFloat(colorHalf[i * 4 + 2]);
                expectedRgba[i * 4 + 3] = halfToFloat(colorHalf[i * 4 + 3]);
            }
        }

        VkCommandBuffer cmd = ctx.allocCmd();
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);

        for (GpuImage* img : {&hudless, &backbuffer}) {
            barrier(cmd, img->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {w, h, 1};
            vkCmdCopyBufferToImage(cmd, colorStage.buffer, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            barrier(cmd, img->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        }

        barrier(cmd, depth.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy dRegion{};
        dRegion.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        dRegion.imageExtent = {w, h, 1};
        vkCmdCopyBufferToImage(cmd, depthStage.buffer, depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &dRegion);
        barrier(cmd, depth.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        vkEndCommandBuffer(cmd);
        const bool ok = ctx.submitAndWait(cmd);
        vkFreeCommandBuffers(ctx.device, ctx.pool, 1, &cmd);
        return ok;
    }

    std::vector<float> readOutputImage(const VulkanCtx& ctx, VkImage img)
    {
        VkCommandBuffer cmd = ctx.allocCmd();
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {width, height, 1};
        vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &region);
        barrier(cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        vkEndCommandBuffer(cmd);
        const bool ok = ctx.submitAndWait(cmd);
        vkFreeCommandBuffers(ctx.device, ctx.pool, 1, &cmd);
        if (!ok) return {};

        const auto* h = static_cast<const uint16_t*>(readback.mapped);
        std::vector<float> out(static_cast<size_t>(width) * height * 4u);
        for (size_t i = 0; i < out.size(); ++i) out[i] = halfToFloat(h[i]);
        return out;
    }
};

double computeRgbMae(const std::vector<float>& a, const std::vector<float>& b)
{
    if (a.size() != b.size() || a.empty()) return std::numeric_limits<double>::infinity();
    double sum = 0.0;
    size_t count = 0;
    for (size_t i = 0; i < a.size(); i += 4) {
        sum += std::abs(static_cast<double>(a[i + 0]) - b[i + 0]);
        sum += std::abs(static_cast<double>(a[i + 1]) - b[i + 1]);
        sum += std::abs(static_cast<double>(a[i + 2]) - b[i + 2]);
        count += 3;
    }
    return sum / static_cast<double>(count);
}

bool allFinite(const std::vector<float>& v)
{
    return !v.empty() && std::all_of(v.begin(), v.end(), [](float x) { return std::isfinite(x); });
}

Matrix makeYawView(float yawRad, const Axis& pos)
{
    const float c = std::cos(yawRad);
    const float s = std::sin(yawRad);
    std::array<Axis, 3> basis = {{{c, 0.0f, -s}, {0.0f, 1.0f, 0.0f}, {s, 0.0f, c}}};
    return viewMatrix(basis, pos);
}

} // namespace

int main(int argc, char** argv)
{
    const std::wstring defaultDir = exeDirectory();
    const std::wstring dllPath = resolveArgOrDefault(argc, argv, 1, defaultDir + L"\\open_latewarp_provider_vk.dll");
    const std::wstring spvDir = resolveArgOrDefault(argc, argv, 2, defaultDir + L"\\shaders");

    // 1. Camera math & handedness guard unit checks (no GPU needed).
    {
        std::array<Axis, 3> rh = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
        std::array<Axis, 3> lh = {{{-1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
        std::array<Axis, 3> bad = {{{1, 0, 0}, {1, 0, 0}, {0, 0, 1}}};
        CHECK(normalizeBasis(rh));
        CHECK(normalizeBasis(lh));
        CHECK(!normalizeBasis(bad));
        CHECK(sameHandedness(rh, rh));
        CHECK(!sameHandedness(rh, lh));
        Matrix proj{};
        CHECK(projectionMatrix(kTanX, kTanY, kNear, kFar, true, proj));
        CHECK(!projectionMatrix(0.0f, kTanY, kNear, kFar, true, proj));
        CHECK(!projectionMatrix(kTanX, kTanY, kNear, kNear, true, proj));
        CHECK(!projectionMatrix(std::numeric_limits<float>::quiet_NaN(), kTanY, kNear, kFar, true, proj));
    }

    // Resolve paths cleanly to absolute paths (LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR requires full paths).
    auto toAbsolutePath = [](const std::wstring& p) -> std::wstring {
        wchar_t full[MAX_PATH]{};
        const DWORD n = GetFullPathNameW(p.c_str(), MAX_PATH, full, nullptr);
        return (n > 0 && n < MAX_PATH) ? std::wstring(full, n) : p;
    };
    const std::wstring absDllPath = toAbsolutePath(dllPath);
    const std::wstring absSpvDir = toAbsolutePath(spvDir);

    VulkanCtx ctx;
    if (!ctx.init()) {
        std::cout << "SKIP: No usable Vulkan device/ICD found.\n";
        return 77;
    }

    // 2. load() negative & positive checks (64-bit fast path & forced 32-bit fallback).
    PresentBridgeVk bridgeBad;
    CHECK(!bridgeBad.load(L"C:\\nonexistent\\open_latewarp_provider_vk.dll", spvDir.c_str(),
                          ctx.phys, ctx.device, vkGetDeviceProcAddr,
                          vkGetPhysicalDeviceMemoryProperties, vkGetPhysicalDeviceProperties, ctx.hasInt64Atomics));
    CHECK(!bridgeBad.loaded());

    PresentBridgeVk bridge64;
    CHECK(bridge64.load(absDllPath.c_str(), absSpvDir.c_str(),
                        ctx.phys, ctx.device, vkGetDeviceProcAddr,
                        vkGetPhysicalDeviceMemoryProperties, vkGetPhysicalDeviceProperties, ctx.hasInt64Atomics));
    CHECK(bridge64.loaded());

    PresentBridgeVk bridge32;
    CHECK(bridge32.load(absDllPath.c_str(), absSpvDir.c_str(),
                        ctx.phys, ctx.device, vkGetDeviceProcAddr,
                        vkGetPhysicalDeviceMemoryProperties, vkGetPhysicalDeviceProperties, false));
    CHECK(bridge32.loaded());

    SceneResources scene;
    CHECK(scene.init(ctx, kWidth, kHeight));

    Matrix proj{};
    CHECK(projectionMatrix(kTanX, kTanY, kNear, 0.0f, true, proj));
    const Matrix srcView = makeYawView(0.0f, {0, 0, 0});
    const Matrix idTargetView = makeYawView(0.0f, {0, 0, 0});
    const Matrix panTargetView = makeYawView(0.04f, {0.15f, 0.0f, 0.0f});

    auto runSingle = [&](PresentBridgeVk& bridge, size_t slot, const SceneResources& sc,
                         const Matrix& targetView, uint32_t frameId,
                         std::vector<float>& outPixels) -> bool {
        VkCommandBuffer cmd = ctx.allocCmd();
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);

        PresentFrameVk frame{};
        frame.backbuffer = sc.backbuffer.view;
        frame.hudless = sc.hudless.view;
        frame.depth = sc.depth.view;
        frame.inputLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        frame.width = sc.width;
        frame.height = sc.height;
        frame.depthWidth = sc.width;
        frame.depthHeight = sc.height;
        frame.renderedWorldToView = srcView.data();
        frame.targetWorldToView = targetView.data();
        frame.viewToClip = proj.data();
        frame.frameId = frameId;
        frame.invertedDepth = true;
        frame.hdrOutput = true;

        const bool recOk = bridge.record(cmd, slot, frame);
        vkEndCommandBuffer(cmd);
        if (!recOk) {
            vkFreeCommandBuffers(ctx.device, ctx.pool, 1, &cmd);
            return false;
        }
        const bool subOk = ctx.submitAndWait(cmd);
        vkFreeCommandBuffers(ctx.device, ctx.pool, 1, &cmd);
        bridge.retireSlot(slot);
        if (!subOk) return false;
        outPixels = const_cast<SceneResources&>(sc).readOutputImage(ctx, bridge.outputImage(slot));
        return allFinite(outPixels);
    };

    // 3. Identity pose invariant & 64-bit vs forced 32-bit parity on real pan+parallax warp.
    std::vector<float> id64, id32, pan64, pan32;
    CHECK(runSingle(bridge64, 0, scene, idTargetView, 1, id64));
    CHECK(runSingle(bridge32, 0, scene, idTargetView, 1, id32));
    const double idMae64 = computeRgbMae(id64, scene.expectedRgba);
    const double idMae32 = computeRgbMae(id32, scene.expectedRgba);
    std::cout << "Identity MAE: 64-bit=" << idMae64 << " 32-bit=" << idMae32 << "\n";
    CHECK(idMae64 < 1e-4);
    CHECK(idMae32 < 1e-4);

    CHECK(runSingle(bridge64, 1, scene, panTargetView, 2, pan64));
    CHECK(runSingle(bridge32, 1, scene, panTargetView, 2, pan32));
    const double panDelta = computeRgbMae(pan64, scene.expectedRgba);
    const double parity64 = computeRgbMae(pan64, pan32);
    std::cout << "Pan+parallax: deltaVsUnwarped=" << panDelta << " parity64=" << parity64 << "\n";
    CHECK(panDelta > 0.01);
    CHECK(parity64 == 0.0);

    // 4. Multi-slot pipelined recording across all 4 slots + busy-slot guard + resize refusal.
    {
        std::array<VkCommandBuffer, PresentBridgeVk::kMaxSlots> cmds{};
        for (size_t s = 0; s < PresentBridgeVk::kMaxSlots; ++s) {
            cmds[s] = ctx.allocCmd();
            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cmds[s], &bi);
            PresentFrameVk frame{};
            frame.backbuffer = scene.backbuffer.view;
            frame.hudless = scene.hudless.view;
            frame.depth = scene.depth.view;
            frame.width = scene.width;
            frame.height = scene.height;
            frame.renderedWorldToView = srcView.data();
            frame.targetWorldToView = panTargetView.data();
            frame.viewToClip = proj.data();
            frame.frameId = static_cast<uint32_t>(10 + s);
            frame.invertedDepth = true;
            frame.hdrOutput = true;
            CHECK(bridge64.record(cmds[s], s, frame));
            CHECK(bridge64.outputImage(s) != VK_NULL_HANDLE);
            // Busy slot must reject double-record without corrupting state.
            CHECK(!bridge64.record(cmds[s], s, frame));
            vkEndCommandBuffer(cmds[s]);
        }

        // Simulate resize while slots are busy: record() at new dims MUST fail safely.
        SceneResources smallScene;
        CHECK(smallScene.init(ctx, kResizeWidth, kResizeHeight));
        {
            VkCommandBuffer tmpCmd = ctx.allocCmd();
            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            vkBeginCommandBuffer(tmpCmd, &bi);
            PresentFrameVk smallFrame{};
            smallFrame.backbuffer = smallScene.backbuffer.view;
            smallFrame.hudless = smallScene.hudless.view;
            smallFrame.depth = smallScene.depth.view;
            smallFrame.width = kResizeWidth;
            smallFrame.height = kResizeHeight;
            smallFrame.renderedWorldToView = srcView.data();
            smallFrame.targetWorldToView = panTargetView.data();
            smallFrame.viewToClip = proj.data();
            smallFrame.frameId = 99;
            smallFrame.invertedDepth = true;
            smallFrame.hdrOutput = true;
            CHECK(!bridge64.record(tmpCmd, 0, smallFrame));
            vkEndCommandBuffer(tmpCmd);
            vkFreeCommandBuffers(ctx.device, ctx.pool, 1, &tmpCmd);
        }

        // Discard slots 0..3 as if submit failed, then verify 16 consecutive cycles don't leak tokens.
        for (size_t s = 0; s < PresentBridgeVk::kMaxSlots; ++s) {
            bridge64.discardSlot(s);
            vkFreeCommandBuffers(ctx.device, ctx.pool, 1, &cmds[s]);
        }
        for (uint32_t iter = 0; iter < 16; ++iter) {
            VkCommandBuffer tmpCmd = ctx.allocCmd();
            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            vkBeginCommandBuffer(tmpCmd, &bi);
            PresentFrameVk frame{};
            frame.backbuffer = scene.backbuffer.view;
            frame.hudless = scene.hudless.view;
            frame.depth = scene.depth.view;
            frame.width = scene.width;
            frame.height = scene.height;
            frame.renderedWorldToView = srcView.data();
            frame.targetWorldToView = panTargetView.data();
            frame.viewToClip = proj.data();
            frame.frameId = 200u + iter;
            frame.invertedDepth = true;
            frame.hdrOutput = true;
            const size_t s = iter % PresentBridgeVk::kMaxSlots;
            CHECK(bridge64.record(tmpCmd, s, frame));
            vkEndCommandBuffer(tmpCmd);
            bridge64.discardSlot(s);
            vkFreeCommandBuffers(ctx.device, ctx.pool, 1, &tmpCmd);
        }

        // Proper resize after idle via resetProvider() + verify real resized pixels.
        vkDeviceWaitIdle(ctx.device);
        bridge64.resetProvider();
        CHECK(bridge64.outputImage(0) == VK_NULL_HANDLE);
        std::vector<float> resizedOut;
        CHECK(runSingle(bridge64, 0, smallScene, idTargetView, 300, resizedOut));
        CHECK(computeRgbMae(resizedOut, smallScene.expectedRgba) < 1e-4);

        // Input validation guards.
        {
            VkCommandBuffer tmpCmd = ctx.allocCmd();
            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            vkBeginCommandBuffer(tmpCmd, &bi);
            PresentFrameVk bad{};
            bad.backbuffer = smallScene.backbuffer.view;
            bad.hudless = smallScene.hudless.view;
            bad.depth = smallScene.depth.view;
            bad.width = smallScene.width;
            bad.height = smallScene.height;
            bad.renderedWorldToView = srcView.data();
            bad.targetWorldToView = panTargetView.data();
            bad.viewToClip = proj.data();
            bad.inputLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; // unsupported
            CHECK(!bridge64.record(tmpCmd, 0, bad));
            bad.inputLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            bad.targetWorldToView = nullptr;
            CHECK(!bridge64.record(tmpCmd, 0, bad));
            bad.targetWorldToView = panTargetView.data();
            bad.depth = smallScene.hudless.view; // aliasing
            CHECK(!bridge64.record(tmpCmd, 0, bad));
            bad.depth = smallScene.depth.view;
            Matrix nanView = panTargetView;
            nanView[0] = std::numeric_limits<float>::quiet_NaN();
            bad.targetWorldToView = nanView.data();
            CHECK(!bridge64.record(tmpCmd, 0, bad));
            vkEndCommandBuffer(tmpCmd);
            vkFreeCommandBuffers(ctx.device, ctx.pool, 1, &tmpCmd);
        }
    }

    bridge64.shutdown();
    bridge32.shutdown();

    std::cout << "test_optiscaler_bridge_vk: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
