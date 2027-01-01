#include "open_reflex/latewarp_provider_vk.h"
#include "open_reflex/math.hpp"
#include "open_reflex/vulkan_backend.hpp"
#include "winlator_framewarp_shim.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace open_reflex;
using namespace open_reflex::winlator;

namespace {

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

// ---------------------------------------------------------------------------
// Mock Vulkan dispatch & state (no physical GPU or loader required)
// ---------------------------------------------------------------------------

struct MockBarrierCall {
    VkPipelineStageFlags srcStageMask = 0;
    VkPipelineStageFlags dstStageMask = 0;
    std::vector<VkImageMemoryBarrier> imageBarriers;
};

struct MockVulkanState {
    std::vector<uint8_t> uboStorage;
    uint32_t dispatchCount = 0;
    uint32_t fillBufferCount = 0;
    uint32_t copyBufferCount = 0;
    uint32_t createPipelineCount = 0;
    uint32_t destroyPipelineCount = 0;
    uint32_t allocMemCount = 0;
    uint32_t freeMemCount = 0;
    uint32_t createBufferCount = 0;
    uint32_t destroyBufferCount = 0;
    std::vector<MockBarrierCall> barriers;
    VkDeviceSize maxStorageBufferRange = 256ull * 1024ull * 1024ull;

    std::array<uint8_t, 256> dummySsbo{};
    uint64_t nextHandle = 0x1000;

    void reset()
    {
        uboStorage.clear();
        dispatchCount = 0;
        fillBufferCount = 0;
        copyBufferCount = 0;
        createPipelineCount = 0;
        destroyPipelineCount = 0;
        allocMemCount = 0;
        freeMemCount = 0;
        createBufferCount = 0;
        destroyBufferCount = 0;
        barriers.clear();
        maxStorageBufferRange = 256ull * 1024ull * 1024ull;
        nextHandle = 0x1000;
    }
};

MockVulkanState g_mock;

template <typename T>
T makeMockHandle(uint64_t id)
{
    return reinterpret_cast<T>(static_cast<uintptr_t>(id));
}

VKAPI_ATTR void VKAPI_CALL mockGetMemProps(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* props)
{
    *props = {};
    props->memoryTypeCount = 2;
    props->memoryTypes[0].propertyFlags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    props->memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
}

VKAPI_ATTR void VKAPI_CALL mockGetPhysProps(VkPhysicalDevice, VkPhysicalDeviceProperties* props)
{
    *props = {};
    props->limits.maxStorageBufferRange = static_cast<uint32_t>(
        g_mock.maxStorageBufferRange > 0xFFFFFFFFull ? 0xFFFFFFFFull : g_mock.maxStorageBufferRange);
}

VKAPI_ATTR VkResult VKAPI_CALL mockCreateSampler(VkDevice, const VkSamplerCreateInfo*,
                                                 const VkAllocationCallbacks*, VkSampler* out)
{
    *out = makeMockHandle<VkSampler>(g_mock.nextHandle++);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mockDestroySampler(VkDevice, VkSampler, const VkAllocationCallbacks*) {}

VKAPI_ATTR VkResult VKAPI_CALL mockCreateDSL(VkDevice, const VkDescriptorSetLayoutCreateInfo*,
                                             const VkAllocationCallbacks*, VkDescriptorSetLayout* out)
{
    *out = makeMockHandle<VkDescriptorSetLayout>(g_mock.nextHandle++);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mockDestroyDSL(VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks*) {}

VKAPI_ATTR VkResult VKAPI_CALL mockCreatePL(VkDevice, const VkPipelineLayoutCreateInfo*,
                                            const VkAllocationCallbacks*, VkPipelineLayout* out)
{
    *out = makeMockHandle<VkPipelineLayout>(g_mock.nextHandle++);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mockDestroyPL(VkDevice, VkPipelineLayout, const VkAllocationCallbacks*) {}

VKAPI_ATTR VkResult VKAPI_CALL mockCreateShaderModule(VkDevice, const VkShaderModuleCreateInfo*,
                                                      const VkAllocationCallbacks*, VkShaderModule* out)
{
    *out = makeMockHandle<VkShaderModule>(g_mock.nextHandle++);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mockDestroyShaderModule(VkDevice, VkShaderModule, const VkAllocationCallbacks*) {}

VKAPI_ATTR VkResult VKAPI_CALL mockCreateComputePipelines(VkDevice, VkPipelineCache, uint32_t count,
                                                          const VkComputePipelineCreateInfo*,
                                                          const VkAllocationCallbacks*, VkPipeline* out)
{
    for (uint32_t i = 0; i < count; ++i) {
        out[i] = makeMockHandle<VkPipeline>(g_mock.nextHandle++);
        ++g_mock.createPipelineCount;
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mockDestroyPipeline(VkDevice, VkPipeline, const VkAllocationCallbacks*)
{
    ++g_mock.destroyPipelineCount;
}

VKAPI_ATTR VkResult VKAPI_CALL mockCreateDescPool(VkDevice, const VkDescriptorPoolCreateInfo*,
                                                  const VkAllocationCallbacks*, VkDescriptorPool* out)
{
    *out = makeMockHandle<VkDescriptorPool>(g_mock.nextHandle++);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mockDestroyDescPool(VkDevice, VkDescriptorPool, const VkAllocationCallbacks*) {}

VKAPI_ATTR VkResult VKAPI_CALL mockAllocDescSets(VkDevice, const VkDescriptorSetAllocateInfo* info,
                                                 VkDescriptorSet* out)
{
    for (uint32_t i = 0; i < info->descriptorSetCount; ++i) {
        out[i] = makeMockHandle<VkDescriptorSet>(g_mock.nextHandle++);
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mockUpdateDescSets(VkDevice, uint32_t, const VkWriteDescriptorSet*,
                                              uint32_t, const VkCopyDescriptorSet*) {}

constexpr uint64_t kUboBufferId = 0xBEEF0001ull;
constexpr uint64_t kSsboBufferId = 0xBEEF0002ull;
constexpr uint64_t kUboMemId = 0xCAFE0001ull;
constexpr uint64_t kSsboMemId = 0xCAFE0002ull;

VKAPI_ATTR VkResult VKAPI_CALL mockCreateBuffer(VkDevice, const VkBufferCreateInfo* info,
                                                const VkAllocationCallbacks*, VkBuffer* out)
{
    const bool isUbo = (info->usage & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) != 0;
    if (isUbo) {
        g_mock.uboStorage.assign(static_cast<size_t>(info->size), 0u);
        *out = makeMockHandle<VkBuffer>(kUboBufferId);
    } else {
        *out = makeMockHandle<VkBuffer>(kSsboBufferId);
    }
    ++g_mock.createBufferCount;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mockDestroyBuffer(VkDevice, VkBuffer, const VkAllocationCallbacks*)
{
    ++g_mock.destroyBufferCount;
}

VKAPI_ATTR void VKAPI_CALL mockGetBufMemReq(VkDevice, VkBuffer buf, VkMemoryRequirements* req)
{
    *req = {};
    const bool isUbo = (reinterpret_cast<uintptr_t>(buf) == kUboBufferId);
    req->size = isUbo ? g_mock.uboStorage.size() : 64ull * 1024ull;
    req->alignment = 256;
    req->memoryTypeBits = isUbo ? 0x1u : 0x2u;
}

VKAPI_ATTR VkResult VKAPI_CALL mockAllocMem(VkDevice, const VkMemoryAllocateInfo* info,
                                            const VkAllocationCallbacks*, VkDeviceMemory* out)
{
    *out = makeMockHandle<VkDeviceMemory>(info->memoryTypeIndex == 0 ? kUboMemId : kSsboMemId);
    ++g_mock.allocMemCount;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mockFreeMem(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*)
{
    ++g_mock.freeMemCount;
}
VKAPI_ATTR VkResult VKAPI_CALL mockBindBufMem(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize)
{
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL mockMapMem(VkDevice, VkDeviceMemory mem, VkDeviceSize offset,
                                          VkDeviceSize, VkMemoryMapFlags, void** ppData)
{
    if (reinterpret_cast<uintptr_t>(mem) == kUboMemId) {
        *ppData = g_mock.uboStorage.data() + offset;
    } else {
        *ppData = g_mock.dummySsbo.data();
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mockUnmapMem(VkDevice, VkDeviceMemory) {}

VKAPI_ATTR void VKAPI_CALL mockCmdBindPipeline(VkCommandBuffer, VkPipelineBindPoint, VkPipeline) {}
VKAPI_ATTR void VKAPI_CALL mockCmdBindDescSets(VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout,
                                               uint32_t, uint32_t, const VkDescriptorSet*,
                                               uint32_t, const uint32_t*) {}
VKAPI_ATTR void VKAPI_CALL mockCmdDispatch(VkCommandBuffer, uint32_t, uint32_t, uint32_t)
{
    ++g_mock.dispatchCount;
}
VKAPI_ATTR void VKAPI_CALL mockCmdFillBuffer(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t)
{
    ++g_mock.fillBufferCount;
}
VKAPI_ATTR void VKAPI_CALL mockCmdCopyBuffer(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy*)
{
    ++g_mock.copyBufferCount;
}
VKAPI_ATTR void VKAPI_CALL mockCmdPipelineBarrier(VkCommandBuffer,
                                                  VkPipelineStageFlags srcStage,
                                                  VkPipelineStageFlags dstStage,
                                                  VkDependencyFlags,
                                                  uint32_t, const VkMemoryBarrier*,
                                                  uint32_t, const VkBufferMemoryBarrier*,
                                                  uint32_t imageBarrierCount,
                                                  const VkImageMemoryBarrier* imageBarriers)
{
    MockBarrierCall call{};
    call.srcStageMask = srcStage;
    call.dstStageMask = dstStage;
    if (imageBarriers && imageBarrierCount > 0) {
        call.imageBarriers.assign(imageBarriers, imageBarriers + imageBarrierCount);
    }
    g_mock.barriers.push_back(std::move(call));
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mockGetDeviceProcAddr(VkDevice, const char* name)
{
    const std::string n(name);
#define MAP(str, fn) if (n == (str)) return reinterpret_cast<PFN_vkVoidFunction>(&(fn))
    MAP("vkCreateSampler", mockCreateSampler);
    MAP("vkDestroySampler", mockDestroySampler);
    MAP("vkCreateDescriptorSetLayout", mockCreateDSL);
    MAP("vkDestroyDescriptorSetLayout", mockDestroyDSL);
    MAP("vkCreatePipelineLayout", mockCreatePL);
    MAP("vkDestroyPipelineLayout", mockDestroyPL);
    MAP("vkCreateShaderModule", mockCreateShaderModule);
    MAP("vkDestroyShaderModule", mockDestroyShaderModule);
    MAP("vkCreateComputePipelines", mockCreateComputePipelines);
    MAP("vkDestroyPipeline", mockDestroyPipeline);
    MAP("vkCreateDescriptorPool", mockCreateDescPool);
    MAP("vkDestroyDescriptorPool", mockDestroyDescPool);
    MAP("vkAllocateDescriptorSets", mockAllocDescSets);
    MAP("vkUpdateDescriptorSets", mockUpdateDescSets);
    MAP("vkCreateBuffer", mockCreateBuffer);
    MAP("vkDestroyBuffer", mockDestroyBuffer);
    MAP("vkGetBufferMemoryRequirements", mockGetBufMemReq);
    MAP("vkAllocateMemory", mockAllocMem);
    MAP("vkFreeMemory", mockFreeMem);
    MAP("vkBindBufferMemory", mockBindBufMem);
    MAP("vkMapMemory", mockMapMem);
    MAP("vkUnmapMemory", mockUnmapMem);
    MAP("vkCmdBindPipeline", mockCmdBindPipeline);
    MAP("vkCmdBindDescriptorSets", mockCmdBindDescSets);
    MAP("vkCmdDispatch", mockCmdDispatch);
    MAP("vkCmdFillBuffer", mockCmdFillBuffer);
    MAP("vkCmdCopyBuffer", mockCmdCopyBuffer);
    MAP("vkCmdPipelineBarrier", mockCmdPipelineBarrier);
#undef MAP
    return nullptr;
}

const uint32_t kFakeSpirv[4] = {0x07230203u, 0x00010300u, 0u, 0u};

OpenReflexLatewarpVkCreateDesc makeValidCreateDesc()
{
    OpenReflexLatewarpVkCreateDesc ci{};
    ci.structSize = sizeof(ci);
    ci.maxWidth = 1280;
    ci.maxHeight = 720;
    ci.physicalDevice = makeMockHandle<VkPhysicalDevice>(0x101);
    ci.device = makeMockHandle<VkDevice>(0x202);
    ci.getDeviceProcAddr = &mockGetDeviceProcAddr;
    ci.getMemoryProperties = &mockGetMemProps;
    ci.getPhysicalDeviceProperties = &mockGetPhysProps;
    ci.gatherSpirv = kFakeSpirv;
    ci.gatherSpirvSizeBytes = sizeof(kFakeSpirv);
    ci.scatterSpirv = kFakeSpirv;
    ci.scatterSpirvSizeBytes = sizeof(kFakeSpirv);
    ci.resolveSpirv = kFakeSpirv;
    ci.resolveSpirvSizeBytes = sizeof(kFakeSpirv);
    ci.scatter32DepthSpirv = kFakeSpirv;
    ci.scatter32DepthSpirvSizeBytes = sizeof(kFakeSpirv);
    ci.scatter32CoordSpirv = kFakeSpirv;
    ci.scatter32CoordSpirvSizeBytes = sizeof(kFakeSpirv);
    ci.resolve32Spirv = kFakeSpirv;
    ci.resolve32SpirvSizeBytes = sizeof(kFakeSpirv);
    ci.hasBufferInt64Atomics = 1u;
    ci.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    return ci;
}

Mat4 makeYawView(float yawDeg)
{
    const float rad = yawDeg * (3.14159265358979323846f / 180.0f);
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    Mat4 m = Mat4::identity();
    m.at(0, 0) = c;
    m.at(0, 2) = s;
    m.at(2, 0) = -s;
    m.at(2, 2) = c;
    return m;
}

Mat4 makePersp()
{
    Mat4 p{};
    p.m = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.777f, 0.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 0.1f, 0.0f,
    };
    return p;
}

OpenReflexLatewarpVkEvalDesc makeValidEvalDesc(const Mat4& targetV,
                                               const Mat4& renderedV,
                                               const Mat4& proj)
{
    OpenReflexLatewarpVkEvalDesc ev{};
    ev.structSize = sizeof(ev);
    ev.width = 1280;
    ev.height = 720;
    ev.hudless = makeMockHandle<VkImageView>(0x11);
    ev.depth = makeMockHandle<VkImageView>(0x22);
    ev.output = makeMockHandle<VkImageView>(0x33);
    ev.inputLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ev.outputLayout = VK_IMAGE_LAYOUT_GENERAL;
    ev.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    ev.targetWorldToView = targetV.m.data();
    ev.targetViewToClip = proj.m.data();
    ev.renderedWorldToView = renderedV.m.data();
    ev.renderedViewToClip = proj.m.data();
    ev.depthInverted = 1u;
    ev.holeFillMode = OPEN_REFLEX_VK_HOLE_FILL_NEIGHBOR_INPAINT;
    return ev;
}

// ---------------------------------------------------------------------------
// Test suites
// ---------------------------------------------------------------------------

void testFormatSelection()
{
    const FormatCapabilities noCaps{};
    FormatCapabilities fullBgraCaps{};
    fullBgraCaps.deviceStorageWriteWithoutFormat = true;
    fullBgraCaps.bgra8OptimalFormatFeatures2 =
        kFeature2StorageImageBit | kFeature2StorageWriteWithoutFormatBit;

    FormatCapabilities missingDeviceFeature = fullBgraCaps;
    missingDeviceFeature.deviceStorageWriteWithoutFormat = false;

    FormatCapabilities missingStorageImage = fullBgraCaps;
    missingStorageImage.bgra8OptimalFormatFeatures2 = kFeature2StorageWriteWithoutFormatBit;

    FormatCapabilities missingWriteNoFmt = fullBgraCaps;
    missingWriteNoFmt.bgra8OptimalFormatFeatures2 = kFeature2StorageImageBit;

    const auto rgba16 = selectSwapchainFormat(VK_FORMAT_R16G16B16A16_SFLOAT, noCaps);
    CHECK(rgba16.supported && rgba16.variant == ShaderVariant::Rgba16f && !rgba16.allowFormatlessBgra8);

    const auto rgba8 = selectSwapchainFormat(VK_FORMAT_R8G8B8A8_UNORM, noCaps);
    CHECK(rgba8.supported && rgba8.variant == ShaderVariant::Rgba8 && !rgba8.allowFormatlessBgra8);

    const auto rgb10 = selectSwapchainFormat(VK_FORMAT_A2B10G10R10_UNORM_PACK32, noCaps);
    CHECK(rgb10.supported && rgb10.variant == ShaderVariant::Rgb10A2 && !rgb10.allowFormatlessBgra8);

    // BGRA8 capability gating
    CHECK(!selectSwapchainFormat(VK_FORMAT_B8G8R8A8_UNORM, noCaps).supported);
    CHECK(!selectSwapchainFormat(VK_FORMAT_B8G8R8A8_UNORM, missingDeviceFeature).supported);
    CHECK(!selectSwapchainFormat(VK_FORMAT_B8G8R8A8_UNORM, missingStorageImage).supported);
    CHECK(!selectSwapchainFormat(VK_FORMAT_B8G8R8A8_UNORM, missingWriteNoFmt).supported);
    const auto bgraOk = selectSwapchainFormat(VK_FORMAT_B8G8R8A8_UNORM, fullBgraCaps);
    CHECK(bgraOk.supported && bgraOk.variant == ShaderVariant::Bgra8Formatless && bgraOk.allowFormatlessBgra8);

    // Reject unsupported/sRGB formats
    CHECK(!selectSwapchainFormat(VK_FORMAT_UNDEFINED, fullBgraCaps).supported);
    CHECK(!selectSwapchainFormat(VK_FORMAT_R8_UNORM, fullBgraCaps).supported);
    CHECK(!selectSwapchainFormat(VK_FORMAT_B8G8R8A8_SRGB, fullBgraCaps).supported);
    CHECK(!selectSwapchainFormat(VK_FORMAT_R8G8B8A8_SRGB, fullBgraCaps).supported);

    // Preference ordering
    const std::vector<VkFormat> candidates = {
        VK_FORMAT_B8G8R8A8_UNORM,
        VK_FORMAT_R8G8B8A8_UNORM,
        VK_FORMAT_A2B10G10R10_UNORM_PACK32,
        VK_FORMAT_R16G16B16A16_SFLOAT,
    };
    CHECK(pickPreferredSwapchainFormat(candidates, noCaps, true).format == VK_FORMAT_R16G16B16A16_SFLOAT);
    CHECK(pickPreferredSwapchainFormat(candidates, noCaps, false).format == VK_FORMAT_R8G8B8A8_UNORM);
    CHECK(pickPreferredSwapchainFormat({VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32},
                                       noCaps, false).format == VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    CHECK(pickPreferredSwapchainFormat({VK_FORMAT_B8G8R8A8_UNORM}, noCaps, false).supported == false);
    CHECK(pickPreferredSwapchainFormat({VK_FORMAT_B8G8R8A8_UNORM}, fullBgraCaps, false).format == VK_FORMAT_B8G8R8A8_UNORM);
}

void testTokenRing()
{
    SwapchainTokenRing ring;

    // Reject 0 and >8 image rings
    CHECK(!ring.configure(0));
    CHECK(!ring.configure(9));
    CHECK(!ring.configure(16));
    CHECK(ring.configure(3));
    CHECK(ring.imageCount() == 3);
    CHECK(ring.inFlightCount() == 0);

    auto makeTok = [](uint64_t id, uint32_t slot) {
        OpenReflexLatewarpVkToken t{};
        t.tokenId = id;
        t.slot = slot;
        t.valid = 1u;
        return t;
    };

    const VkFence fA = makeMockHandle<VkFence>(0xF001);
    const VkFence fB = makeMockHandle<VkFence>(0xF002);
    const VkFence fC = makeMockHandle<VkFence>(0xF003);

    // Invalid inputs rejected
    CHECK(!ring.attachRecorded(3, makeTok(1, 0), fA)); // out-of-range imageIndex
    CHECK(!ring.attachRecorded(0, {}, fA));            // invalid token
    CHECK(!ring.attachRecorded(0, makeTok(0, 0), fA)); // zero tokenId
    CHECK(!ring.attachRecorded(0, makeTok(1, 8), fA)); // slot >= 8

    // Out-of-order acquire: 2 -> 0 -> 1
    CHECK(ring.attachRecorded(2, makeTok(101, 0), fC));
    CHECK(ring.attachRecorded(0, makeTok(102, 1), fA));
    CHECK(ring.attachRecorded(1, makeTok(103, 2), fB));
    CHECK(ring.inFlightCount() == 3);

    // Duplicate tokenId and busy slot rejected
    CHECK(!ring.attachRecorded(0, makeTok(104, 3), fA));
    CHECK(!ring.configure(4)); // cannot reconfigure while busy

    // Mark submitted
    CHECK(!ring.markSubmitted(2, 999)); // wrong tokenId
    CHECK(ring.markSubmitted(2, 101));
    CHECK(ring.markSubmitted(0, 102));
    // Slot 1 left Recorded (unsubmitted)

    // Cannot retire unsubmitted or wrong tokenId
    std::vector<uint64_t> retired;
    std::vector<uint64_t> discarded;
    auto onRetire = [&](const OpenReflexLatewarpVkToken& t) { retired.push_back(t.tokenId); };
    auto onDiscard = [&](const OpenReflexLatewarpVkToken& t) { discarded.push_back(t.tokenId); };

    CHECK(!ring.retireImage(1, 103, onRetire));
    CHECK(!ring.retireImage(0, 999, onRetire));
    CHECK(retired.empty());

    // Retire out-of-order: image 0 before image 2
    CHECK(ring.retireImage(0, 102, onRetire));
    CHECK(retired.size() == 1 && retired[0] == 102);
    CHECK(!ring.retireImage(0, 102, onRetire)); // double retire rejected
    CHECK(ring.inFlightCount() == 2);

    // Re-attach image 0 and simulate failed vkQueueSubmit
    CHECK(ring.attachRecorded(0, makeTok(104, 3), fA));
    CHECK(!ring.discardUnsubmitted(2, 101, onDiscard)); // already submitted
    CHECK(ring.discardOnSubmitFailure(0, 104, onDiscard));
    CHECK(discarded.size() == 1 && discarded[0] == 104);
    CHECK(!ring.isSlotBusy(0));

    // Unsubmitted abort discard on image 1
    CHECK(ring.discardUnsubmitted(1, 103, onDiscard));
    CHECK(discarded.size() == 2 && discarded[1] == 103);

    // Re-attach image 0 & 1 for resize drain test
    CHECK(ring.attachRecorded(0, makeTok(105, 4), fA));
    CHECK(ring.markSubmitted(0, 105));
    CHECK(ring.attachRecorded(1, makeTok(106, 5), fB)); // unsubmitted

    const uint64_t epochBefore = ring.resizeEpoch();
    // Failed fence wait on submitted slot leaves ring undrained
    CHECK(!ring.drainAll([&](VkFence f) { return f != fC; }, onRetire, onDiscard));
    CHECK(ring.resizeEpoch() == epochBefore);
    CHECK(ring.inFlightCount() == 1);
    CHECK(ring.isSlotBusy(2));

    // Succeeding drain releases remaining slot and bumps epoch
    CHECK(ring.drainAll([](VkFence) { return true; }, onRetire, onDiscard));
    CHECK(ring.resizeEpoch() == epochBefore + 1);
    CHECK(ring.inFlightCount() == 0);

    // Full 8-image ring capacity test
    CHECK(ring.configure(8));
    for (uint32_t i = 0; i < 8; ++i) {
        CHECK(ring.attachRecorded(i, makeTok(200 + i, i), makeMockHandle<VkFence>(0xE000 + i)));
    }
    CHECK(ring.inFlightCount() == 8);
    CHECK(!ring.attachRecorded(0, makeTok(999, 0), fA));
    CHECK(!ring.attachRecorded(8, makeTok(999, 0), fA));
    CHECK(ring.drainAll([](VkFence) { return true; }, onRetire, onDiscard));

    // Bug 7: drainAll must NOT silently retire a Submitted slot with null fence or null waitFenceFn
    CHECK(ring.configure(2));
    CHECK(ring.attachRecorded(0, makeTok(300, 0), VK_NULL_HANDLE));
    CHECK(ring.markSubmitted(0, 300));
    CHECK(!ring.drainAll([](VkFence) { return true; }, onRetire, onDiscard));
    CHECK(ring.isSlotBusy(0));
    CHECK(ring.attachRecorded(1, makeTok(301, 1), fA));
    CHECK(ring.markSubmitted(1, 301));
    CHECK(!ring.drainAll(nullptr, onRetire, onDiscard));
    CHECK(ring.isSlotBusy(1));
    CHECK(ring.discardOnSubmitFailure(0, 300, onDiscard));
    CHECK(ring.drainAll([](VkFence) { return true; }, onRetire, onDiscard));
    CHECK(ring.inFlightCount() == 0);
}

void testLayoutBarriers()
{
    g_mock.reset();
    const VkCommandBuffer cmd = makeMockHandle<VkCommandBuffer>(0xC001);
    const VkImage imgHud = makeMockHandle<VkImage>(0x1);
    const VkImage imgDep = makeMockHandle<VkImage>(0x2);
    const VkImage imgBb = makeMockHandle<VkImage>(0x3);
    const VkImage imgUi = makeMockHandle<VkImage>(0x4);
    const VkImage imgOut = makeMockHandle<VkImage>(0x5);

    // Reject readable input transitioning from UNDEFINED
    const char* err = nullptr;
    ResolvedImageBarrier bad{};
    ImageTransitionSpec badSpec{};
    badSpec.image = imgHud;
    badSpec.role = ImageRole::Hudless;
    badSpec.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    badSpec.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    CHECK(!buildImageBarrier(badSpec, bad, &err));
    CHECK(err != nullptr);

    // Allow output transitioning from UNDEFINED -> GENERAL with srcAccess == 0
    ResolvedImageBarrier outSpecRes{};
    ImageTransitionSpec outSpec{};
    outSpec.image = imgOut;
    outSpec.role = ImageRole::Output;
    outSpec.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    outSpec.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    CHECK(buildImageBarrier(outSpec, outSpecRes, &err));
    CHECK(outSpecRes.barrier.srcAccessMask == 0);
    CHECK(outSpecRes.barrier.dstAccessMask == VK_ACCESS_SHADER_WRITE_BIT);
    CHECK(outSpecRes.dstStageMask == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    CHECK(outSpecRes.barrier.subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT);

    // Reject invalid output target for readable input
    ImageTransitionSpec badLayout{};
    badLayout.image = imgHud;
    badLayout.role = ImageRole::Hudless;
    badLayout.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    badLayout.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    CHECK(!buildImageBarrier(badLayout, bad, &err));

    // Entry batch emits all 5 transitions with exact aspects and masks
    WarpEntryImages entry{};
    entry.hudless = imgHud;
    entry.depth = imgDep;
    entry.depthHasStencil = true;
    entry.backbuffer = imgBb;
    entry.ui = imgUi;
    entry.output = imgOut;
    entry.outputOldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    entry.inputTargetLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    CHECK(recordWarpEntryBarriers(cmd, &mockCmdPipelineBarrier, entry, &err));
    CHECK(g_mock.barriers.size() == 1);
    CHECK(g_mock.barriers[0].imageBarriers.size() == 5);
    CHECK(g_mock.barriers[0].dstStageMask == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    const auto& bHud = g_mock.barriers[0].imageBarriers[0];
    const auto& bDep = g_mock.barriers[0].imageBarriers[1];
    const auto& bOut = g_mock.barriers[0].imageBarriers[4];
    CHECK(bHud.image == imgHud && bHud.subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT &&
          bHud.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
          bHud.dstAccessMask == VK_ACCESS_SHADER_READ_BIT);
    CHECK(bDep.image == imgDep &&
          bDep.subresourceRange.aspectMask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) &&
          bDep.srcAccessMask == VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT &&
          bDep.dstAccessMask == VK_ACCESS_SHADER_READ_BIT);
    CHECK(bOut.image == imgOut && bOut.newLayout == VK_IMAGE_LAYOUT_GENERAL &&
          bOut.srcAccessMask == 0 && bOut.dstAccessMask == VK_ACCESS_SHADER_WRITE_BIT);

    // Exit transitions
    CHECK(recordWarpExitBarrier(cmd, &mockCmdPipelineBarrier, imgOut, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, &err));
    CHECK(g_mock.barriers.size() == 2);
    CHECK(g_mock.barriers[1].imageBarriers[0].oldLayout == VK_IMAGE_LAYOUT_GENERAL);
    CHECK(g_mock.barriers[1].imageBarriers[0].newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    CHECK(g_mock.barriers[1].imageBarriers[0].srcAccessMask == (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT));
    CHECK(g_mock.barriers[1].imageBarriers[0].dstAccessMask == 0);

    CHECK(recordWarpExitBarrier(cmd, &mockCmdPipelineBarrier, imgOut, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, &err));
    CHECK(g_mock.barriers[2].imageBarriers[0].dstAccessMask == VK_ACCESS_TRANSFER_READ_BIT);
    CHECK(g_mock.barriers[2].dstStageMask == VK_PIPELINE_STAGE_TRANSFER_BIT);

    // History barrier support
    g_mock.barriers.clear();
    const VkImage imgHistColor = makeMockHandle<VkImage>(0x6);
    const VkImage imgHistDepth = makeMockHandle<VkImage>(0x7);
    entry.historyHudless = imgHistColor;
    entry.historyDepth = imgHistDepth;
    entry.historyDepthHasStencil = true;
    CHECK(recordWarpEntryBarriers(cmd, &mockCmdPipelineBarrier, entry, &err));
    CHECK(g_mock.barriers.size() == 1);
    CHECK(g_mock.barriers[0].imageBarriers.size() == 7);
    CHECK(g_mock.barriers[0].imageBarriers[4].image == imgHistColor);
    CHECK(g_mock.barriers[0].imageBarriers[5].image == imgHistDepth);
    CHECK(g_mock.barriers[0].imageBarriers[5].subresourceRange.aspectMask ==
          (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));
}

struct MockPresentState {
    uint32_t presentCalls = 0;
    bool sawGoogleChain = false;
    uint64_t lastPresentTime = 1'000'000'000ull;
};
MockPresentState g_presentMock;

VKAPI_ATTR VkResult VKAPI_CALL mockGoogleDuration(VkDevice, VkSwapchainKHR, VkRefreshCycleDurationGOOGLE* d)
{
    d->refreshDuration = 16'666'667ull;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL mockGooglePast(VkDevice, VkSwapchainKHR, uint32_t* count,
                                              VkPastPresentationTimingGOOGLE* out)
{
    if (*count == 0) return VK_INCOMPLETE;
    out[0] = {};
    out[0].presentID = 1;
    out[0].actualPresentTime = g_presentMock.lastPresentTime;
    *count = 1;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL mockQueuePresent(VkQueue, const VkPresentInfoKHR* info)
{
    ++g_presentMock.presentCalls;
    g_presentMock.sawGoogleChain = false;
    for (auto p = static_cast<const VkBaseInStructure*>(info->pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE) {
            g_presentMock.sawGoogleChain = true;
        }
    }
    return VK_SUCCESS;
}

void testPacingHelper()
{
    g_presentMock = {};
    WinlatorPacingHelper pacer;

    // Disabled by default: zero wait, passthrough present
    LatencyPacer::QueueState qs{};
    qs.pendingFrames = 1;
    qs.lastSubmitNs = 1'000'000'000ull;
    CHECK(!pacer.enabled());
    CHECK(pacer.computeAcquireWaitNs(1'000'000'000ull, qs) == 0);
    CHECK(pacer.computeFrameWaitNs(1'000'000'000ull) == 0);

    VkSwapchainKHR sc = makeMockHandle<VkSwapchainKHR>(0x5C01);
    uint32_t imgIdx = 0;
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.swapchainCount = 1;
    pi.pSwapchains = &sc;
    pi.pImageIndices = &imgIdx;
    CHECK(pacer.present(&mockQueuePresent, makeMockHandle<VkQueue>(0x77), pi) == VK_SUCCESS);
    CHECK(g_presentMock.presentCalls == 1 && !g_presentMock.sawGoogleChain);

    // Enable optional FPS cap + GOOGLE fixed-refresh feedback
    WinlatorPacingHelper::Config cfg{};
    cfg.enabled = true;
    cfg.targetFps = 60.0;
    pacer.configure(cfg);
    CHECK(pacer.enabled());
    pacer.recordFrame(1'000'000'000ull);
    CHECK(pacer.computeFrameWaitNs(1'005'000'000ull) > 0);
    CHECK(pacer.computeFrameWaitNs(1'020'000'000ull) == 0);

    VulkanPresentFeedback::Dispatch api{};
    api.duration = &mockGoogleDuration;
    api.google = &mockGooglePast;
    CHECK(pacer.configureFeedback(makeMockHandle<VkDevice>(0x202), sc, api, false, true));
    CHECK(pacer.feedbackActive());
    CHECK(pacer.pollFeedback([]() { return 1'001'000'000ull; }) == VK_SUCCESS);
    CHECK(pacer.nextRefreshNs(1'005'000'000ull) > 1'005'000'000ull);

    CHECK(pacer.present(&mockQueuePresent, makeMockHandle<VkQueue>(0x77), pi) == VK_SUCCESS);
    CHECK(g_presentMock.presentCalls == 2 && g_presentMock.sawGoogleChain);

    // Multi-swapchain present passes through without chaining
    VkSwapchainKHR scs[2] = {sc, makeMockHandle<VkSwapchainKHR>(0x5C02)};
    uint32_t idxs[2] = {0, 1};
    VkPresentInfoKHR multi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    multi.swapchainCount = 2;
    multi.pSwapchains = scs;
    multi.pImageIndices = idxs;
    CHECK(pacer.present(&mockQueuePresent, makeMockHandle<VkQueue>(0x77), multi) == VK_SUCCESS);
    CHECK(g_presentMock.presentCalls == 3 && !g_presentMock.sawGoogleChain);
}

void testProviderCAbi()
{
    g_mock.reset();
    CHECK(OpenReflex_LatewarpVk_GetVersion() == OPEN_REFLEX_PROVIDER_VK_ABI_VERSION);
    OpenReflex_LatewarpVk_Destroy(nullptr); // safe no-op

    // Null/invalid Create guards
    OpenReflexLatewarpVkHandle handle = nullptr;
    CHECK(OpenReflex_LatewarpVk_Create(nullptr, &handle) == -1);
    CHECK(OpenReflex_LatewarpVk_GetLastError(nullptr) != nullptr);

    OpenReflexLatewarpVkCreateDesc ci = makeValidCreateDesc();
    CHECK(OpenReflex_LatewarpVk_Create(&ci, nullptr) == -1);

    ci.structSize = 4;
    CHECK(OpenReflex_LatewarpVk_Create(&ci, &handle) == -1);

    ci = makeValidCreateDesc();
    ci.device = VK_NULL_HANDLE;
    CHECK(OpenReflex_LatewarpVk_Create(&ci, &handle) == -1);

    ci = makeValidCreateDesc();
    ci.maxWidth = 0;
    CHECK(OpenReflex_LatewarpVk_Create(&ci, &handle) == -1);

    ci = makeValidCreateDesc();
    ci.maxHeight = 8193;
    CHECK(OpenReflex_LatewarpVk_Create(&ci, &handle) == -1);

    ci = makeValidCreateDesc();
    ci.gatherSpirvSizeBytes = 10; // not multiple of 4
    CHECK(OpenReflex_LatewarpVk_Create(&ci, &handle) == -1);

    ci = makeValidCreateDesc();
    ci.outputFormat = VK_FORMAT_B8G8R8A8_UNORM;
    ci.allowFormatlessBgra8 = 0u;
    CHECK(OpenReflex_LatewarpVk_Create(&ci, &handle) == -1);

    ci = makeValidCreateDesc();
    ci.outputFormat = VK_FORMAT_R8_UNORM;
    CHECK(OpenReflex_LatewarpVk_Create(&ci, &handle) == -1);

    // Valid Create against mock dispatch
    ci = makeValidCreateDesc();
    CHECK(OpenReflex_LatewarpVk_Create(&ci, &handle) == 0);
    CHECK(handle != nullptr);

    const VkCommandBuffer cmd = makeMockHandle<VkCommandBuffer>(0xC0DE);
    const Mat4 proj = makePersp();
    const Mat4 renderedV = makeYawView(0.0f);
    const Mat4 smallTargetV = makeYawView(0.5f);   // Gather
    const Mat4 largeTargetV = makeYawView(10.0f);  // ScatterResolve

    OpenReflexLatewarpVkEvalDesc ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    OpenReflexLatewarpVkToken tok{};

    // EvaluateFenced null/invalid guards
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(nullptr, cmd, &ev, &tok) == -1);
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, VK_NULL_HANDLE, &ev, &tok) == -1);
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, nullptr, &tok) == -1);
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, nullptr) == -1);

    ev.structSize = 8;
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -2);

    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    ev.hudless = VK_NULL_HANDLE;
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -3);

    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    ev.outputLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -3);

    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    ev.outputFormat = VK_FORMAT_R8G8B8A8_UNORM;
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -3);

    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    ev.inputLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -3);

    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    ev.width = 0;
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -4);

    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    ev.height = 721;
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -4);

    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    ev.targetWorldToView = nullptr; // incomplete matrices
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -4);

    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    ev.colorFlags = 1u << 20; // unsupported bit
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -4);

    // Bug 8: known sRGB colorFlags bits are not implemented on Vulkan and must be rejected
    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    ev.colorFlags = OPEN_REFLEX_VK_COLOR_HUDLESS_SRGB;
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -4);
    ev.colorFlags = OPEN_REFLEX_VK_COLOR_OUTPUT_SRGB;
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -4);

    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    ev.historyWorldToView = renderedV.m.data(); // partial history camera
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -4);

    ev = makeValidEvalDesc(largeTargetV, renderedV, proj);
    ev.targetWorldToView = nullptr;
    ev.targetViewToClip = nullptr;
    ev.renderedWorldToView = nullptr;
    ev.renderedViewToClip = nullptr;
    ev.matrixBuffer = makeMockHandle<VkBuffer>(0xAB01);
    ev.matrixBufferOffset = 2; // unaligned
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -4);

    // 8-slot fenced ring exhaustion test
    std::array<OpenReflexLatewarpVkToken, 8> tokens{};
    for (uint32_t i = 0; i < 8; ++i) {
        ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
        CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tokens[i]) == 0);
        CHECK(tokens[i].valid == 1u && tokens[i].tokenId != 0u && tokens[i].slot < 8u);
        for (uint32_t j = 0; j < i; ++j) {
            CHECK(tokens[i].tokenId != tokens[j].tokenId);
            CHECK(tokens[i].slot != tokens[j].slot);
        }
    }
    // 9th live call MUST fail with -6
    OpenReflexLatewarpVkToken ninth{};
    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &ninth) == -6);
    CHECK(ninth.valid == 0u);

    // Late-latch validation
    OpenReflexLatewarpVkMatrices mb{};
    mb.targetToRendered[0] = 1.0f;
    mb.renderedToTarget[0] = 1.0f;
    CHECK(OpenReflex_LatewarpVk_UpdateLateLatch(nullptr, &tokens[0], &mb) == -1);
    CHECK(OpenReflex_LatewarpVk_UpdateLateLatch(handle, nullptr, &mb) == -1);
    CHECK(OpenReflex_LatewarpVk_UpdateLateLatch(handle, &tokens[0], nullptr) == -1);
    CHECK(OpenReflex_LatewarpVk_UpdateLateLatch(handle, &tokens[0], &mb) == 0);

    OpenReflexLatewarpVkToken stale = tokens[0];
    stale.tokenId += 99999u;
    CHECK(OpenReflex_LatewarpVk_UpdateLateLatch(handle, &stale, &mb) == -7);

    // Stale Retire must NOT free slot 0
    OpenReflex_LatewarpVk_Retire(handle, &stale);
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &ninth) == -6);

    // Valid Retire frees slot 0; retired token rejected by UpdateLateLatch
    OpenReflex_LatewarpVk_Retire(handle, &tokens[0]);
    CHECK(OpenReflex_LatewarpVk_UpdateLateLatch(handle, &tokens[0], &mb) == -7);

    // ScatterResolve clear + Discard forces re-clear on next ScatterResolve
    ev = makeValidEvalDesc(largeTargetV, renderedV, proj);
    OpenReflexLatewarpVkToken scatter1{};
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &scatter1) == 0);
    CHECK((scatter1.flags & OPEN_REFLEX_VK_TOKEN_IS_SCATTER) != 0u);
    CHECK((scatter1.flags & OPEN_REFLEX_VK_TOKEN_CLEARED_SCATTER) != 0u);
    OpenReflex_LatewarpVk_Discard(handle, &scatter1);

    OpenReflexLatewarpVkToken scatter2{};
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &scatter2) == 0);
    CHECK((scatter2.flags & OPEN_REFLEX_VK_TOKEN_CLEARED_SCATTER) != 0u);
    OpenReflex_LatewarpVk_Retire(handle, &scatter2);

    // Passthrough rejects CPU late-latch
    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    ev.isRenderedFrame = 1u;
    OpenReflexLatewarpVkToken pass{};
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &pass) == 0);
    CHECK((pass.flags & OPEN_REFLEX_VK_TOKEN_IS_PASSTHROUGH) != 0u);
    CHECK(OpenReflex_LatewarpVk_UpdateLateLatch(handle, &pass, &mb) == -7);
    OpenReflex_LatewarpVk_Retire(handle, &pass);

    // External matrixBuffer rejects CPU late-latch
    ev = makeValidEvalDesc(largeTargetV, renderedV, proj);
    ev.targetWorldToView = nullptr;
    ev.targetViewToClip = nullptr;
    ev.renderedWorldToView = nullptr;
    ev.renderedViewToClip = nullptr;
    ev.matrixBuffer = makeMockHandle<VkBuffer>(0xAB02);
    ev.matrixBufferOffset = 0;
    OpenReflexLatewarpVkToken ext{};
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &ext) == 0);
    CHECK((ext.flags & OPEN_REFLEX_VK_TOKEN_USES_EXTERNAL_MATRIX) != 0u);
    CHECK(OpenReflex_LatewarpVk_UpdateLateLatch(handle, &ext, &mb) == -7);
    OpenReflex_LatewarpVk_Retire(handle, &ext);

    // Bug 1: external matrixBuffer + temporal history requires rendered camera pointers
    const Mat4 histV = makeYawView(-2.0f);
    ev = makeValidEvalDesc(largeTargetV, renderedV, proj);
    ev.targetWorldToView = nullptr;
    ev.targetViewToClip = nullptr;
    ev.renderedWorldToView = nullptr;
    ev.renderedViewToClip = nullptr;
    ev.matrixBuffer = makeMockHandle<VkBuffer>(0xAB03);
    ev.matrixBufferOffset = 0;
    ev.historyHudless = makeMockHandle<VkImageView>(0x44);
    ev.historyDepth = makeMockHandle<VkImageView>(0x55);
    ev.historyWorldToView = histV.m.data();
    ev.historyViewToClip = proj.m.data();
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == -4);

    // With rendered camera supplied alongside external matrixBuffer, history succeeds
    // and renderedToHistory is computed from the real renderedCamera (not identity).
    ev.renderedWorldToView = renderedV.m.data();
    ev.renderedViewToClip = proj.m.data();
    CHECK(OpenReflex_LatewarpVk_EvaluateFenced(handle, cmd, &ev, &tok) == 0);
    {
        WarpMatrixBuffer expectedHist{};
        const CameraState renderedCam{renderedV, proj};
        const CameraState histCam{histV, proj};
        CHECK(buildWarpMatrices(histCam, renderedCam, expectedHist));
        WarpConstants uploaded{};
        std::memcpy(&uploaded, g_mock.uboStorage.data() + 256u * tok.slot, sizeof(uploaded));
        CHECK((uploaded.flags & kWarpHasHistory) != 0u);
        CHECK(nearlyEqual(uploaded.renderedToHistory, expectedHist.renderedToTarget, 1e-4f));
    }
    OpenReflex_LatewarpVk_Retire(handle, &tok);

    // Retire remaining slots and test WinlatorRendererShim integration
    for (uint32_t i = 1; i < 8; ++i) {
        OpenReflex_LatewarpVk_Retire(handle, &tokens[i]);
    }

    WinlatorRendererShim shim;
    shim.attachProvider(handle);
    CHECK(shim.configureSwapchain(3, VK_FORMAT_R16G16B16A16_SFLOAT, {}));
    ev = makeValidEvalDesc(smallTargetV, renderedV, proj);
    OpenReflexLatewarpVkToken shimTok{};
    CHECK(shim.recordWarp(2, cmd, ev, makeMockHandle<VkFence>(0xF999), &shimTok) == 0);
    CHECK(shim.updateLateLatch(shimTok, mb) == 0);
    CHECK(shim.tokenRing().isSlotBusy(2));
    CHECK(shim.discardOnSubmitFailure(2, shimTok.tokenId));
    CHECK(shim.updateLateLatch(shimTok, mb) == -7);
    CHECK(!shim.tokenRing().isSlotBusy(2));

    // Thread-local error isolation
    std::atomic<int> threadOk{0};
    std::thread t1([&]() {
        OpenReflexLatewarpVkHandle h = nullptr;
        const int32_t rc = OpenReflex_LatewarpVk_Create(nullptr, &h);
        const char* msg = OpenReflex_LatewarpVk_GetLastError(nullptr);
        if (rc == -1 && msg && std::string(msg).find("Invalid") != std::string::npos) {
            threadOk.fetch_add(1);
        }
    });
    std::thread t2([&]() {
        OpenReflexLatewarpVkCreateDesc badCi = makeValidCreateDesc();
        badCi.maxWidth = 0;
        OpenReflexLatewarpVkHandle h = nullptr;
        const int32_t rc = OpenReflex_LatewarpVk_Create(&badCi, &h);
        const char* msg = OpenReflex_LatewarpVk_GetLastError(nullptr);
        if (rc == -1 && msg && std::string(msg).find("maxWidth") != std::string::npos) {
            threadOk.fetch_add(1);
        }
    });
    t1.join();
    t2.join();
    CHECK(threadOk.load() == 2);

    OpenReflex_LatewarpVk_Destroy(handle);
}

void testVulkanBackendInvariants()
{
    g_mock.reset();
    // Bug 3: maxStorageBufferRange == 0 && getPhysicalDeviceProperties == nullptr
    // must enforce the Vulkan 128 MiB floor (not UINT64_MAX).
    {
        VulkanWarpCreateInfo ci{};
        ci.physicalDevice = makeMockHandle<VkPhysicalDevice>(0x101);
        ci.device = makeMockHandle<VkDevice>(0x202);
        ci.getDeviceProcAddr = &mockGetDeviceProcAddr;
        ci.getMemoryProperties = &mockGetMemProps;
        ci.getPhysicalDeviceProperties = nullptr;
        ci.maxStorageBufferRange = 0;
        ci.gatherSpirv = kFakeSpirv;
        ci.gatherSpirvSizeBytes = sizeof(kFakeSpirv);
        ci.scatterSpirv = kFakeSpirv;
        ci.scatterSpirvSizeBytes = sizeof(kFakeSpirv);
        ci.resolveSpirv = kFakeSpirv;
        ci.resolveSpirvSizeBytes = sizeof(kFakeSpirv);
        ci.hasBufferInt64Atomics = true;
        ci.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

        VulkanFrameWarp backend;
        // 4097 * 4096 * 8 = 134,250,496 bytes > 128 MiB -> rejected
        ci.maxWidth = 4097;
        ci.maxHeight = 4096;
        CHECK(!backend.init(ci));

        // 4096 * 4096 * 8 = 134,217,728 bytes == 128 MiB -> accepted
        ci.maxWidth = 4096;
        ci.maxHeight = 4096;
        CHECK(backend.init(ci));
        backend.shutdown();
    }

    // Bug 2: discarding an earlier ScatterResolve clear invalidates later in-flight
    // ScatterResolve frames in the same epoch and forces the next frame to re-clear.
    {
        VulkanWarpCreateInfo ci{};
        ci.physicalDevice = makeMockHandle<VkPhysicalDevice>(0x101);
        ci.device = makeMockHandle<VkDevice>(0x202);
        ci.getDeviceProcAddr = &mockGetDeviceProcAddr;
        ci.getMemoryProperties = &mockGetMemProps;
        ci.getPhysicalDeviceProperties = &mockGetPhysProps;
        ci.maxWidth = 1280;
        ci.maxHeight = 720;
        ci.gatherSpirv = kFakeSpirv;
        ci.gatherSpirvSizeBytes = sizeof(kFakeSpirv);
        ci.scatterSpirv = kFakeSpirv;
        ci.scatterSpirvSizeBytes = sizeof(kFakeSpirv);
        ci.resolveSpirv = kFakeSpirv;
        ci.resolveSpirvSizeBytes = sizeof(kFakeSpirv);
        ci.hasBufferInt64Atomics = true;
        ci.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

        VulkanFrameWarp backend;
        CHECK(backend.init(ci));

        const VkCommandBuffer cmd = makeMockHandle<VkCommandBuffer>(0xC0DE);
        const Mat4 proj = makePersp();
        WarpDispatchConfig cfg{};
        cfg.width = 1280;
        cfg.height = 720;
        cfg.renderedCamera = {makeYawView(0.0f), proj};
        cfg.targetCamera = {makeYawView(10.0f), proj};
        const WarpPlan plan = planFrameWarp(cfg);
        CHECK(plan.valid && plan.path == WarpPath::ScatterResolve);

        VulkanWarpViews views{};
        views.hudless = makeMockHandle<VkImageView>(0x11);
        views.depth = makeMockHandle<VkImageView>(0x22);
        views.output = makeMockHandle<VkImageView>(0x33);
        views.inputLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        views.outputLayout = VK_IMAGE_LAYOUT_GENERAL;
        views.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

        WarpFrameToken tokA{}, tokB{}, tokC{};
        CHECK(backend.record(cmd, plan, views, &tokA));
        CHECK(tokA.clearedScatter);
        CHECK(backend.record(cmd, plan, views, &tokB));
        CHECK(!tokB.clearedScatter);
        CHECK(!backend.isTokenInvalidated(tokB));

        // Discard A -> B becomes invalidated and rejects late-latch updates
        backend.discardFrame(tokA);
        CHECK(backend.isTokenInvalidated(tokB));
        WarpMatrixBuffer mb{};
        CHECK(!backend.updateLateLatchMatrices(tokB, mb));

        // Next ScatterResolve C must force a fresh clear and is valid
        CHECK(backend.record(cmd, plan, views, &tokC));
        CHECK(tokC.clearedScatter);
        CHECK(!backend.isTokenInvalidated(tokC));
        CHECK(backend.updateLateLatchMatrices(tokC, mb));

        backend.discardFrame(tokB);
        backend.retireFrame(tokC);
        backend.shutdown();
    }
}

} // namespace

int main()
{
    testFormatSelection();
    testTokenRing();
    testLayoutBarriers();
    testPacingHelper();
    testProviderCAbi();
    testVulkanBackendInvariants();

    std::cout << "test_android_winlator_shim: " << g_passed << " passed, "
              << g_failed << " failed" << std::endl;
    return g_failed == 0 ? 0 : 1;
}
