#pragma once

#include "open_reflex/frame_warp.hpp"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>

namespace open_reflex {

struct VulkanWarpCreateInfo {
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties getMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceProperties getPhysicalDeviceProperties = nullptr;
    // Optional explicit limit override; if 0 and getPhysicalDeviceProperties is set, queried automatically.
    VkDeviceSize maxStorageBufferRange = 0;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    // Optional precompiled SPIR-V blobs:
    //   scatter/resolve: int64 fast path (requires shaderBufferInt64Atomics).
    //   scatter32Depth/scatter32Coord/resolve32: universal 32-bit fallback (Vulkan 1.1+).
    const uint32_t* gatherSpirv = nullptr;
    size_t gatherSpirvSizeBytes = 0;
    const uint32_t* scatterSpirv = nullptr;
    size_t scatterSpirvSizeBytes = 0;
    const uint32_t* resolveSpirv = nullptr;
    size_t resolveSpirvSizeBytes = 0;
    const uint32_t* scatter32DepthSpirv = nullptr;
    size_t scatter32DepthSpirvSizeBytes = 0;
    const uint32_t* scatter32CoordSpirv = nullptr;
    size_t scatter32CoordSpirvSizeBytes = 0;
    const uint32_t* resolve32Spirv = nullptr;
    size_t resolve32SpirvSizeBytes = 0;
    bool hasBufferInt64Atomics = true;
    bool forceScatter32 = false;
    // Must match the storage image declaration in gatherSpirv, resolveSpirv and resolve32Spirv.
    // Supply the rgba8 or rgb10_a2 shader variants for the corresponding packed UNORM format.
    VkFormat outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    // For BGRA8, supply the formatless bgra8 variants. Set this only when the device
    // enabled shaderStorageImageWriteWithoutFormat and format feature flags2 report
    // STORAGE_IMAGE and STORAGE_WRITE_WITHOUT_FORMAT for the output image tiling.
    bool allowFormatlessBgra8 = false;
};

struct VulkanWarpViews {
    // Required views (SHADER_READ_ONLY_OPTIMAL or GENERAL):
    VkImageView hudless = VK_NULL_HANDLE;
    VkImageView depth = VK_NULL_HANDLE;
    // Optional views (fallback to hudless if VK_NULL_HANDLE):
    VkImageView backbuffer = VK_NULL_HANDLE;
    VkImageView ui = VK_NULL_HANDLE;
    VkImageView noWarpMask = VK_NULL_HANDLE;
    // Required output storage view (GENERAL, same format as VulkanWarpCreateInfo::outputFormat):
    VkImageView output = VK_NULL_HANDLE;
    VkImageLayout inputLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageLayout outputLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkFormat outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    // Optional GPU-timeline late-latch for ScatterResolve. The source must have
    // TRANSFER_SRC usage and contain a WarpMatrixBuffer at this 4-byte-aligned
    // offset. Synchronize producer writes for transfer reads before record().
    VkBuffer matrixBuffer = VK_NULL_HANDLE;
    VkDeviceSize matrixBufferOffset = 0;
    // Previous-frame color and depth use inputLayout. Either missing view
    // disables temporal hole fill for this recording.
    VkImageView historyHudless = VK_NULL_HANDLE;
    VkImageView historyDepth = VK_NULL_HANDLE;
};

// Self-contained Vulkan compute backend for Open Reflex Frame Warp.
// Loads all device entrypoints dynamically via vkGetDeviceProcAddr (no vulkan-1.lib link required).
// Supports persistently mapped late-latch matrix updates right before vkQueueSubmit.
class VulkanFrameWarp {
public:
    VulkanFrameWarp() = default;
    ~VulkanFrameWarp();

    VulkanFrameWarp(const VulkanFrameWarp&) = delete;
    VulkanFrameWarp& operator=(const VulkanFrameWarp&) = delete;

    bool init(const VulkanWarpCreateInfo& info);
    void shutdown();

    // Records one warp evaluation into `cmd` using a free slot in the frame ring.
    // Returns false (never overwriting live GPU descriptors/UBO) if `outToken` is null or all slots are in use.
    bool record(VkCommandBuffer cmd, const WarpPlan& plan, const VulkanWarpViews& views,
                WarpFrameToken* outToken);

    // Late-latch update: overwrites ONLY the first 128 bytes ([targetToRendered, renderedToTarget])
    // of the specific slot referenced by `token`. Rejects invalid or retired tokens.
    bool updateLateLatchMatrices(const WarpFrameToken& token, const WarpMatrixBuffer& matrices);

    // Marks `token`'s slot free once the GPU has finished executing its command buffer.
    void retireFrame(const WarpFrameToken& token);

    // Releases an UNSUBMITTED recording. If it carried a scatter buffer clear, forces the next
    // ScatterResolve to re-clear so stale pixels can never leak into later frames.
    void discardFrame(const WarpFrameToken& token);

    // Returns true if `token` is still live but was invalidated by discarding an
    // earlier ScatterResolve frame that cleared the shared scatter buffer in the same epoch.
    bool isTokenInvalidated(const WarpFrameToken& token) const;

    uint32_t inFlightCount() const;
    static constexpr uint32_t ringSize() { return kFrameRingSize; }

    bool ready() const { return ready_; }
    bool usingScatter32() const { return useScatter32_; }
    const std::string& lastError() const { return lastError_; }

private:
    bool loadFunctions(PFN_vkGetDeviceProcAddr gdpa);
    bool createSamplersAndLayout();
    bool createPipelines(const VulkanWarpCreateInfo& info);
    bool createDescriptorPoolAndSet();
    void updateDescriptors(uint32_t slot, const VulkanWarpViews& views, VkDeviceSize activeScatterBytes);

    uint32_t findMemoryType(const VkPhysicalDeviceMemoryProperties& props,
                            uint32_t typeBits,
                            VkMemoryPropertyFlags required) const;

    VkDevice device_ = VK_NULL_HANDLE;
    uint32_t maxWidth_ = 0;
    uint32_t maxHeight_ = 0;
    bool ready_ = false;
    std::string lastError_;

    VkSampler pointSampler_ = VK_NULL_HANDLE;
    VkSampler linearSampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline gatherPipeline_ = VK_NULL_HANDLE;
    VkPipeline scatterPipeline_ = VK_NULL_HANDLE;
    VkPipeline resolvePipeline_ = VK_NULL_HANDLE;
    VkPipeline scatter32DepthPipeline_ = VK_NULL_HANDLE;
    VkPipeline scatter32CoordPipeline_ = VK_NULL_HANDLE;
    VkPipeline resolve32Pipeline_ = VK_NULL_HANDLE;
    bool useScatter32_ = false;
    VkFormat outputFormat_ = VK_FORMAT_UNDEFINED;
    static constexpr uint32_t kFrameRingSize = 8;
    static constexpr VkDeviceSize kUboStrideBytes = 256;

    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSets_[kFrameRingSize] = {};
    uint32_t ringSlot_ = 0;
    bool slotInUse_[kFrameRingSize] = {};
    uint64_t slotTokenId_[kFrameRingSize] = {};
    bool slotIsPassthrough_[kFrameRingSize] = {};
    bool slotIsScatter_[kFrameRingSize] = {};
    bool slotClearedScatter_[kFrameRingSize] = {};
    bool slotInvalidated_[kFrameRingSize] = {};
    bool slotUsesExternalMatrix_[kFrameRingSize] = {};
    uint64_t slotClearEpoch_[kFrameRingSize] = {};
    uint64_t nextTokenId_ = 1;
    uint64_t clearEpoch_ = 0;
    bool scatterDirty_ = true;
    bool scatterEverUsed_ = false;
    VkDeviceSize maxStorageBufferRange_ = 128ull * 1024ull * 1024ull;

    VkBuffer uboBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory uboMemory_ = VK_NULL_HANDLE;
    uint8_t* uboMapped_ = nullptr;

    VkBuffer scatterBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory scatterMemory_ = VK_NULL_HANDLE;
    VkDeviceSize scatterSizeBytes_ = 0;
    uint32_t scatterGen_ = 0; // 0 = force clear on next ScatterResolve; 1..63 = active stamp
    uint32_t lastOutW_ = 0;
    uint32_t lastOutH_ = 0;

    // Dynamically loaded Vulkan device functions.
    struct FnTable {
        PFN_vkCreateSampler createSampler = nullptr;
        PFN_vkDestroySampler destroySampler = nullptr;
        PFN_vkCreateDescriptorSetLayout createDescriptorSetLayout = nullptr;
        PFN_vkDestroyDescriptorSetLayout destroyDescriptorSetLayout = nullptr;
        PFN_vkCreatePipelineLayout createPipelineLayout = nullptr;
        PFN_vkDestroyPipelineLayout destroyPipelineLayout = nullptr;
        PFN_vkCreateShaderModule createShaderModule = nullptr;
        PFN_vkDestroyShaderModule destroyShaderModule = nullptr;
        PFN_vkCreateComputePipelines createComputePipelines = nullptr;
        PFN_vkDestroyPipeline destroyPipeline = nullptr;
        PFN_vkCreateDescriptorPool createDescriptorPool = nullptr;
        PFN_vkDestroyDescriptorPool destroyDescriptorPool = nullptr;
        PFN_vkAllocateDescriptorSets allocateDescriptorSets = nullptr;
        PFN_vkUpdateDescriptorSets updateDescriptorSets = nullptr;
        PFN_vkCreateBuffer createBuffer = nullptr;
        PFN_vkDestroyBuffer destroyBuffer = nullptr;
        PFN_vkGetBufferMemoryRequirements getBufferMemoryRequirements = nullptr;
        PFN_vkAllocateMemory allocateMemory = nullptr;
        PFN_vkFreeMemory freeMemory = nullptr;
        PFN_vkBindBufferMemory bindBufferMemory = nullptr;
        PFN_vkMapMemory mapMemory = nullptr;
        PFN_vkUnmapMemory unmapMemory = nullptr;
        PFN_vkCmdBindPipeline cmdBindPipeline = nullptr;
        PFN_vkCmdBindDescriptorSets cmdBindDescriptorSets = nullptr;
        PFN_vkCmdDispatch cmdDispatch = nullptr;
        PFN_vkCmdFillBuffer cmdFillBuffer = nullptr;
        PFN_vkCmdCopyBuffer cmdCopyBuffer = nullptr;
        PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
    } fn_;
};

} // namespace open_reflex
