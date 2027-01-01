#include "open_reflex/vulkan_backend.hpp"

#include <cstring>
#include <type_traits>

namespace open_reflex {

VulkanFrameWarp::~VulkanFrameWarp()
{
    shutdown();
}

bool VulkanFrameWarp::loadFunctions(PFN_vkGetDeviceProcAddr gdpa)
{
    auto load = [&](auto& ptr, const char* name) -> bool {
        ptr = reinterpret_cast<std::remove_reference_t<decltype(ptr)>>(gdpa(device_, name));
        if (!ptr) {
            lastError_ = std::string("Missing Vulkan device entrypoint: ") + name;
            return false;
        }
        return true;
    };

    return load(fn_.createSampler, "vkCreateSampler") &&
           load(fn_.destroySampler, "vkDestroySampler") &&
           load(fn_.createDescriptorSetLayout, "vkCreateDescriptorSetLayout") &&
           load(fn_.destroyDescriptorSetLayout, "vkDestroyDescriptorSetLayout") &&
           load(fn_.createPipelineLayout, "vkCreatePipelineLayout") &&
           load(fn_.destroyPipelineLayout, "vkDestroyPipelineLayout") &&
           load(fn_.createShaderModule, "vkCreateShaderModule") &&
           load(fn_.destroyShaderModule, "vkDestroyShaderModule") &&
           load(fn_.createComputePipelines, "vkCreateComputePipelines") &&
           load(fn_.destroyPipeline, "vkDestroyPipeline") &&
           load(fn_.createDescriptorPool, "vkCreateDescriptorPool") &&
           load(fn_.destroyDescriptorPool, "vkDestroyDescriptorPool") &&
           load(fn_.allocateDescriptorSets, "vkAllocateDescriptorSets") &&
           load(fn_.updateDescriptorSets, "vkUpdateDescriptorSets") &&
           load(fn_.createBuffer, "vkCreateBuffer") &&
           load(fn_.destroyBuffer, "vkDestroyBuffer") &&
           load(fn_.getBufferMemoryRequirements, "vkGetBufferMemoryRequirements") &&
           load(fn_.allocateMemory, "vkAllocateMemory") &&
           load(fn_.freeMemory, "vkFreeMemory") &&
           load(fn_.bindBufferMemory, "vkBindBufferMemory") &&
           load(fn_.mapMemory, "vkMapMemory") &&
           load(fn_.unmapMemory, "vkUnmapMemory") &&
           load(fn_.cmdBindPipeline, "vkCmdBindPipeline") &&
           load(fn_.cmdBindDescriptorSets, "vkCmdBindDescriptorSets") &&
           load(fn_.cmdDispatch, "vkCmdDispatch") &&
           load(fn_.cmdFillBuffer, "vkCmdFillBuffer") &&
           load(fn_.cmdCopyBuffer, "vkCmdCopyBuffer") &&
           load(fn_.cmdPipelineBarrier, "vkCmdPipelineBarrier");
}

uint32_t VulkanFrameWarp::findMemoryType(const VkPhysicalDeviceMemoryProperties& props,
                                         uint32_t typeBits,
                                         VkMemoryPropertyFlags required) const
{
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) != 0u &&
            (props.memoryTypes[i].propertyFlags & required) == required) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool VulkanFrameWarp::createSamplersAndLayout()
{
    VkSamplerCreateInfo sInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sInfo.minFilter = VK_FILTER_NEAREST;
    sInfo.magFilter = VK_FILTER_NEAREST;
    sInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    if (fn_.createSampler(device_, &sInfo, nullptr, &pointSampler_) != VK_SUCCESS) {
        lastError_ = "vkCreateSampler (point) failed";
        return false;
    }

    sInfo.minFilter = VK_FILTER_LINEAR;
    sInfo.magFilter = VK_FILTER_LINEAR;
    sInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    if (fn_.createSampler(device_, &sInfo, nullptr, &linearSampler_) != VK_SUCCESS) {
        lastError_ = "vkCreateSampler (linear) failed";
        return false;
    }

    VkDescriptorSetLayoutBinding bindings[12] = {};
    for (uint32_t i : {0u, 1u, 2u, 3u, 4u, 10u, 11u}) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    for (uint32_t i = 5; i < 7; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    bindings[7].binding = 7;
    bindings[7].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    bindings[7].descriptorCount = 1;
    bindings[7].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    bindings[8].binding = 8;
    bindings[8].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[8].descriptorCount = 1;
    bindings[8].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    bindings[9].binding = 9;
    bindings[9].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[9].descriptorCount = 1;
    bindings[9].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayoutCreateInfo dslInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslInfo.bindingCount = 12;
    dslInfo.pBindings = bindings;
    if (fn_.createDescriptorSetLayout(device_, &dslInfo, nullptr, &setLayout_) != VK_SUCCESS) {
        lastError_ = "vkCreateDescriptorSetLayout failed";
        return false;
    }

    VkPipelineLayoutCreateInfo plInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plInfo.setLayoutCount = 1;
    plInfo.pSetLayouts = &setLayout_;
    if (fn_.createPipelineLayout(device_, &plInfo, nullptr, &pipelineLayout_) != VK_SUCCESS) {
        lastError_ = "vkCreatePipelineLayout failed";
        return false;
    }
    return true;
}

bool VulkanFrameWarp::createPipelines(const VulkanWarpCreateInfo& info)
{
    if (!info.gatherSpirv || info.gatherSpirvSizeBytes == 0) {
        lastError_ = "gather SPIR-V shader binary must be provided";
        return false;
    }

    auto makePipeline = [&](const uint32_t* code, size_t sizeBytes, VkPipeline& outPipe, const char* label) -> bool {
        VkShaderModuleCreateInfo smInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smInfo.codeSize = sizeBytes;
        smInfo.pCode = code;
        VkShaderModule mod = VK_NULL_HANDLE;
        if (fn_.createShaderModule(device_, &smInfo, nullptr, &mod) != VK_SUCCESS) {
            lastError_ = std::string("vkCreateShaderModule failed for ") + label;
            return false;
        }

        VkComputePipelineCreateInfo cpInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpInfo.stage.module = mod;
        cpInfo.stage.pName = "main";
        cpInfo.layout = pipelineLayout_;
        const VkResult res = fn_.createComputePipelines(device_, VK_NULL_HANDLE, 1, &cpInfo, nullptr, &outPipe);
        fn_.destroyShaderModule(device_, mod, nullptr);
        if (res != VK_SUCCESS) {
            lastError_ = std::string("vkCreateComputePipelines failed for ") + label;
            return false;
        }
        return true;
    };

    if (!makePipeline(info.gatherSpirv, info.gatherSpirvSizeBytes, gatherPipeline_, "gather")) {
        return false;
    }

    useScatter32_ = true;
    const bool have64 = info.scatterSpirv && info.scatterSpirvSizeBytes > 0 &&
                        info.resolveSpirv && info.resolveSpirvSizeBytes > 0;
    if (!info.forceScatter32 && info.hasBufferInt64Atomics && have64) {
        if (makePipeline(info.scatterSpirv, info.scatterSpirvSizeBytes, scatterPipeline_, "scatter64") &&
            makePipeline(info.resolveSpirv, info.resolveSpirvSizeBytes, resolvePipeline_, "resolve64")) {
            useScatter32_ = false;
            return true;
        }
        if (scatterPipeline_) { fn_.destroyPipeline(device_, scatterPipeline_, nullptr); scatterPipeline_ = VK_NULL_HANDLE; }
        if (resolvePipeline_) { fn_.destroyPipeline(device_, resolvePipeline_, nullptr); resolvePipeline_ = VK_NULL_HANDLE; }
    }

    if (!info.scatter32DepthSpirv || info.scatter32DepthSpirvSizeBytes == 0 ||
        !info.scatter32CoordSpirv || info.scatter32CoordSpirvSizeBytes == 0 ||
        !info.resolve32Spirv || info.resolve32SpirvSizeBytes == 0) {
        if (lastError_.empty()) {
            lastError_ = "64-bit scatter unsupported and no 32-bit fallback SPIR-V supplied";
        }
        return false;
    }
    return makePipeline(info.scatter32DepthSpirv, info.scatter32DepthSpirvSizeBytes, scatter32DepthPipeline_, "scatter32_depth") &&
           makePipeline(info.scatter32CoordSpirv, info.scatter32CoordSpirvSizeBytes, scatter32CoordPipeline_, "scatter32_coord") &&
           makePipeline(info.resolve32Spirv, info.resolve32SpirvSizeBytes, resolve32Pipeline_, "resolve32");
}

bool VulkanFrameWarp::createDescriptorPoolAndSet()
{
    VkDescriptorPoolSize poolSizes[5] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7 * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 2 * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 * kFrameRingSize}
    };
    VkDescriptorPoolCreateInfo dpInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpInfo.maxSets = kFrameRingSize;
    dpInfo.poolSizeCount = 5;
    dpInfo.pPoolSizes = poolSizes;
    if (fn_.createDescriptorPool(device_, &dpInfo, nullptr, &descriptorPool_) != VK_SUCCESS) {
        lastError_ = "vkCreateDescriptorPool failed";
        return false;
    }

    VkDescriptorSetLayout layouts[kFrameRingSize];
    for (uint32_t i = 0; i < kFrameRingSize; ++i) {
        layouts[i] = setLayout_;
    }
    VkDescriptorSetAllocateInfo dsAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsAlloc.descriptorPool = descriptorPool_;
    dsAlloc.descriptorSetCount = kFrameRingSize;
    dsAlloc.pSetLayouts = layouts;
    if (fn_.allocateDescriptorSets(device_, &dsAlloc, descriptorSets_) != VK_SUCCESS) {
        lastError_ = "vkAllocateDescriptorSets failed";
        return false;
    }
    return true;
}

bool VulkanFrameWarp::init(const VulkanWarpCreateInfo& info)
{
    shutdown();

    if (!info.physicalDevice || !info.device || !info.getDeviceProcAddr ||
        !info.getMemoryProperties || info.maxWidth == 0 || info.maxHeight == 0 ||
        info.maxWidth > 8192 || info.maxHeight > 8192) {
        lastError_ = "Invalid VulkanWarpCreateInfo arguments (max supported 8192x8192)";
        return false;
    }
    if (info.outputFormat != VK_FORMAT_R16G16B16A16_SFLOAT &&
        info.outputFormat != VK_FORMAT_R8G8B8A8_UNORM &&
        info.outputFormat != VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
        info.outputFormat != VK_FORMAT_B8G8R8A8_UNORM) {
        lastError_ = "Output format has no matching Vulkan warp shader variant";
        return false;
    }
    if (info.outputFormat == VK_FORMAT_B8G8R8A8_UNORM && !info.allowFormatlessBgra8) {
        lastError_ = "BGRA8 warp output requires formatless storage writes for the device and format";
        return false;
    }

    device_ = info.device;
    outputFormat_ = info.outputFormat;
    maxWidth_ = info.maxWidth;
    maxHeight_ = info.maxHeight;

    if (!loadFunctions(info.getDeviceProcAddr) ||
        !createSamplersAndLayout() ||
        !createPipelines(info)) {
        shutdown();
        return false;
    }

    VkPhysicalDeviceMemoryProperties memProps{};
    info.getMemoryProperties(info.physicalDevice, &memProps);

    // Query and enforce maxStorageBufferRange (Vulkan 1.0/1.1 floor is 128 MiB).
    maxStorageBufferRange_ = info.maxStorageBufferRange;
    if (maxStorageBufferRange_ == 0 && info.getPhysicalDeviceProperties) {
        VkPhysicalDeviceProperties props{};
        info.getPhysicalDeviceProperties(info.physicalDevice, &props);
        maxStorageBufferRange_ = props.limits.maxStorageBufferRange;
    }
    if (maxStorageBufferRange_ == 0) {
        maxStorageBufferRange_ = 128ull * 1024ull * 1024ull;
    }
    const VkDeviceSize requestedScatterBytes = static_cast<VkDeviceSize>(info.maxWidth) * info.maxHeight * sizeof(uint64_t);
    if (requestedScatterBytes > maxStorageBufferRange_) {
        lastError_ = "Requested scatter buffer exceeds physical device maxStorageBufferRange";
        shutdown();
        return false;
    }

    // 1. Persistently mapped host-coherent UBO ring (kFrameRingSize x 256 B; supports multi-frame-in-flight + late-latch).
    const VkDeviceSize uboTotalBytes = kUboStrideBytes * kFrameRingSize;
    VkBufferCreateInfo uboInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    uboInfo.size = uboTotalBytes;
    uboInfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    uboInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (fn_.createBuffer(device_, &uboInfo, nullptr, &uboBuffer_) != VK_SUCCESS) {
        lastError_ = "vkCreateBuffer (UBO) failed";
        shutdown();
        return false;
    }
    VkMemoryRequirements req{};
    fn_.getBufferMemoryRequirements(device_, uboBuffer_, &req);
    const uint32_t uboMemIdx = findMemoryType(memProps, req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (uboMemIdx == UINT32_MAX) {
        lastError_ = "No host-visible coherent memory type for UBO";
        shutdown();
        return false;
    }
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = uboMemIdx;
    void* mapped = nullptr;
    if (fn_.allocateMemory(device_, &alloc, nullptr, &uboMemory_) != VK_SUCCESS ||
        fn_.bindBufferMemory(device_, uboBuffer_, uboMemory_, 0) != VK_SUCCESS ||
        fn_.mapMemory(device_, uboMemory_, 0, uboTotalBytes, 0, &mapped) != VK_SUCCESS || !mapped) {
        lastError_ = "Failed to allocate/map UBO memory";
        shutdown();
        return false;
    }
    uboMapped_ = static_cast<uint8_t*>(mapped);

    // 2. Device-local 64-bit scatter SSBO (maxWidth * maxHeight * 8 bytes).
    scatterSizeBytes_ = static_cast<VkDeviceSize>(maxWidth_) * maxHeight_ * sizeof(uint64_t);
    VkBufferCreateInfo ssboInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ssboInfo.size = scatterSizeBytes_;
    ssboInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    ssboInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (fn_.createBuffer(device_, &ssboInfo, nullptr, &scatterBuffer_) != VK_SUCCESS) {
        lastError_ = "vkCreateBuffer (scatter SSBO) failed";
        shutdown();
        return false;
    }
    fn_.getBufferMemoryRequirements(device_, scatterBuffer_, &req);
    const uint32_t ssboMemIdx = findMemoryType(memProps, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ssboMemIdx == UINT32_MAX) {
        lastError_ = "No device-local memory type for scatter SSBO";
        shutdown();
        return false;
    }
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = ssboMemIdx;
    if (fn_.allocateMemory(device_, &alloc, nullptr, &scatterMemory_) != VK_SUCCESS ||
        fn_.bindBufferMemory(device_, scatterBuffer_, scatterMemory_, 0) != VK_SUCCESS) {
        lastError_ = "Failed to allocate/bind scatter SSBO memory";
        shutdown();
        return false;
    }

    if (!createDescriptorPoolAndSet()) {
        shutdown();
        return false;
    }

    ready_ = true;
    lastError_.clear();
    return true;
}

void VulkanFrameWarp::shutdown()
{
    if (device_ != VK_NULL_HANDLE) {
        if (uboMapped_ && fn_.unmapMemory) {
            fn_.unmapMemory(device_, uboMemory_);
            uboMapped_ = nullptr;
        }
        if (descriptorPool_ && fn_.destroyDescriptorPool) fn_.destroyDescriptorPool(device_, descriptorPool_, nullptr);
        if (scatterBuffer_ && fn_.destroyBuffer) fn_.destroyBuffer(device_, scatterBuffer_, nullptr);
        if (scatterMemory_ && fn_.freeMemory) fn_.freeMemory(device_, scatterMemory_, nullptr);
        if (uboBuffer_ && fn_.destroyBuffer) fn_.destroyBuffer(device_, uboBuffer_, nullptr);
        if (uboMemory_ && fn_.freeMemory) fn_.freeMemory(device_, uboMemory_, nullptr);
        if (gatherPipeline_ && fn_.destroyPipeline) fn_.destroyPipeline(device_, gatherPipeline_, nullptr);
        if (scatterPipeline_ && fn_.destroyPipeline) fn_.destroyPipeline(device_, scatterPipeline_, nullptr);
        if (resolvePipeline_ && fn_.destroyPipeline) fn_.destroyPipeline(device_, resolvePipeline_, nullptr);
        if (scatter32DepthPipeline_ && fn_.destroyPipeline) fn_.destroyPipeline(device_, scatter32DepthPipeline_, nullptr);
        if (scatter32CoordPipeline_ && fn_.destroyPipeline) fn_.destroyPipeline(device_, scatter32CoordPipeline_, nullptr);
        if (resolve32Pipeline_ && fn_.destroyPipeline) fn_.destroyPipeline(device_, resolve32Pipeline_, nullptr);
        if (pipelineLayout_ && fn_.destroyPipelineLayout) fn_.destroyPipelineLayout(device_, pipelineLayout_, nullptr);
        if (setLayout_ && fn_.destroyDescriptorSetLayout) fn_.destroyDescriptorSetLayout(device_, setLayout_, nullptr);
        if (pointSampler_ && fn_.destroySampler) fn_.destroySampler(device_, pointSampler_, nullptr);
        if (linearSampler_ && fn_.destroySampler) fn_.destroySampler(device_, linearSampler_, nullptr);
    }
    descriptorPool_ = VK_NULL_HANDLE;
    scatterBuffer_ = VK_NULL_HANDLE;
    scatterMemory_ = VK_NULL_HANDLE;
    scatterSizeBytes_ = 0;
    uboBuffer_ = VK_NULL_HANDLE;
    uboMemory_ = VK_NULL_HANDLE;
    gatherPipeline_ = VK_NULL_HANDLE;
    scatterPipeline_ = VK_NULL_HANDLE;
    resolvePipeline_ = VK_NULL_HANDLE;
    scatter32DepthPipeline_ = VK_NULL_HANDLE;
    scatter32CoordPipeline_ = VK_NULL_HANDLE;
    resolve32Pipeline_ = VK_NULL_HANDLE;
    useScatter32_ = false;
    outputFormat_ = VK_FORMAT_UNDEFINED;
    scatterGen_ = 0;
    scatterDirty_ = true;
    scatterEverUsed_ = false;
    maxStorageBufferRange_ = 128ull * 1024ull * 1024ull;
    ringSlot_ = 0;
    nextTokenId_ = 1;
    clearEpoch_ = 0;
    for (uint32_t i = 0; i < kFrameRingSize; ++i) {
        slotInUse_[i] = false;
        slotTokenId_[i] = 0;
        slotIsPassthrough_[i] = false;
        slotIsScatter_[i] = false;
        slotClearedScatter_[i] = false;
        slotInvalidated_[i] = false;
        slotUsesExternalMatrix_[i] = false;
        slotClearEpoch_[i] = 0;
    }
    lastOutW_ = 0;
    lastOutH_ = 0;
    for (uint32_t i = 0; i < kFrameRingSize; ++i) descriptorSets_[i] = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    setLayout_ = VK_NULL_HANDLE;
    pointSampler_ = VK_NULL_HANDLE;
    linearSampler_ = VK_NULL_HANDLE;
    device_ = VK_NULL_HANDLE;
    maxWidth_ = 0;
    maxHeight_ = 0;
    ready_ = false;
    fn_ = {};
}

void VulkanFrameWarp::updateDescriptors(uint32_t slot, const VulkanWarpViews& views, VkDeviceSize activeScatterBytes)
{
    VkDescriptorSet dstSet = descriptorSets_[slot];
    VkDescriptorImageInfo imgInfos[7] = {};
    const VkImageView srcViews[7] = {
        views.hudless,
        views.depth,
        views.backbuffer ? views.backbuffer : views.hudless,
        views.ui ? views.ui : views.hudless,
        views.noWarpMask ? views.noWarpMask : views.hudless,
        views.historyHudless ? views.historyHudless : views.hudless,
        views.historyDepth ? views.historyDepth : views.depth
    };
    for (uint32_t i = 0; i < 7; ++i) {
        imgInfos[i].imageView = srcViews[i];
        imgInfos[i].imageLayout = views.inputLayout;
    }

    VkDescriptorImageInfo sampInfos[2] = {};
    sampInfos[0].sampler = pointSampler_;
    sampInfos[1].sampler = linearSampler_;

    VkDescriptorBufferInfo uboInfo{};
    uboInfo.buffer = uboBuffer_;
    uboInfo.offset = kUboStrideBytes * slot;
    uboInfo.range = sizeof(WarpConstants);

    VkDescriptorImageInfo outInfo{};
    outInfo.imageView = views.output;
    outInfo.imageLayout = views.outputLayout;

    VkDescriptorBufferInfo ssboInfo{};
    ssboInfo.buffer = scatterBuffer_;
    ssboInfo.offset = 0;
    ssboInfo.range = activeScatterBytes;

    VkWriteDescriptorSet writes[12] = {};
    const uint32_t imageBindings[] = {0, 1, 2, 3, 4, 10, 11};
    for (uint32_t i = 0; i < 7; ++i) {
        const uint32_t binding = imageBindings[i];
        writes[binding].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[binding].dstSet = dstSet;
        writes[binding].dstBinding = binding;
        writes[binding].descriptorCount = 1;
        writes[binding].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[binding].pImageInfo = &imgInfos[i];
    }
    for (uint32_t i = 0; i < 2; ++i) {
        writes[5 + i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[5 + i].dstSet = dstSet;
        writes[5 + i].dstBinding = 5 + i;
        writes[5 + i].descriptorCount = 1;
        writes[5 + i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[5 + i].pImageInfo = &sampInfos[i];
    }
    writes[7].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[7].dstSet = dstSet;
    writes[7].dstBinding = 7;
    writes[7].descriptorCount = 1;
    writes[7].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[7].pBufferInfo = &uboInfo;

    writes[8].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[8].dstSet = dstSet;
    writes[8].dstBinding = 8;
    writes[8].descriptorCount = 1;
    writes[8].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[8].pImageInfo = &outInfo;

    writes[9].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[9].dstSet = dstSet;
    writes[9].dstBinding = 9;
    writes[9].descriptorCount = 1;
    writes[9].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[9].pBufferInfo = &ssboInfo;

    fn_.updateDescriptorSets(device_, 12, writes, 0, nullptr);
}

bool VulkanFrameWarp::updateLateLatchMatrices(const WarpFrameToken& token, const WarpMatrixBuffer& matrices)
{
    if (!uboMapped_ || !token.valid || token.tokenId == 0 ||
        token.slot >= kFrameRingSize || !slotInUse_[token.slot] ||
        slotTokenId_[token.slot] != token.tokenId) {
        lastError_ = "Invalid, stale, or retired WarpFrameToken passed to updateLateLatchMatrices";
        return false;
    }
    if (slotIsPassthrough_[token.slot]) {
        lastError_ = "Cannot CPU late-latch a Passthrough slot";
        return false;
    }
    if (slotUsesExternalMatrix_[token.slot]) {
        lastError_ = "Cannot CPU late-latch a slot that uses a GPU matrix buffer";
        return false;
    }
    if (slotInvalidated_[token.slot]) {
        lastError_ = "Slot invalidated because an earlier ScatterResolve clear in the same epoch was discarded";
        return false;
    }
    std::memcpy(uboMapped_ + kUboStrideBytes * token.slot, &matrices, sizeof(WarpMatrixBuffer));
    return true;
}

void VulkanFrameWarp::retireFrame(const WarpFrameToken& token)
{
    if (!token.valid || token.tokenId == 0 || token.slot >= kFrameRingSize ||
        !slotInUse_[token.slot] || slotTokenId_[token.slot] != token.tokenId) {
        return;
    }
    slotInUse_[token.slot] = false;
    slotTokenId_[token.slot] = 0;
    slotIsPassthrough_[token.slot] = false;
    slotIsScatter_[token.slot] = false;
    slotClearedScatter_[token.slot] = false;
    slotInvalidated_[token.slot] = false;
    slotUsesExternalMatrix_[token.slot] = false;
    slotClearEpoch_[token.slot] = 0;
}

void VulkanFrameWarp::discardFrame(const WarpFrameToken& token)
{
    if (!token.valid || token.tokenId == 0 || token.slot >= kFrameRingSize ||
        !slotInUse_[token.slot] || slotTokenId_[token.slot] != token.tokenId) {
        return;
    }
    const bool cleared = slotClearedScatter_[token.slot];
    const uint64_t discardedEpoch = slotClearEpoch_[token.slot];
    const uint64_t discardedTokenId = slotTokenId_[token.slot];
    if (cleared) {
        scatterDirty_ = true;
        scatterGen_ = 0;
        // Any later live ScatterResolve frame recorded in the same clear epoch skipped
        // clearing on the assumption that this frame's cmdFillBuffer would execute first.
        // Mark those dependent slots invalidated so callers cannot safely late-latch/submit them.
        for (uint32_t i = 0; i < kFrameRingSize; ++i) {
            if (i != token.slot && slotInUse_[i] && slotIsScatter_[i] &&
                slotClearEpoch_[i] == discardedEpoch && slotTokenId_[i] > discardedTokenId) {
                slotInvalidated_[i] = true;
            }
        }
    }
    slotInUse_[token.slot] = false;
    slotTokenId_[token.slot] = 0;
    slotIsPassthrough_[token.slot] = false;
    slotIsScatter_[token.slot] = false;
    slotClearedScatter_[token.slot] = false;
    slotInvalidated_[token.slot] = false;
    slotUsesExternalMatrix_[token.slot] = false;
    slotClearEpoch_[token.slot] = 0;
}

bool VulkanFrameWarp::isTokenInvalidated(const WarpFrameToken& token) const
{
    if (!token.valid || token.tokenId == 0 || token.slot >= kFrameRingSize ||
        !slotInUse_[token.slot] || slotTokenId_[token.slot] != token.tokenId) {
        return false;
    }
    return slotInvalidated_[token.slot];
}

uint32_t VulkanFrameWarp::inFlightCount() const
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < kFrameRingSize; ++i) {
        if (slotInUse_[i]) ++n;
    }
    return n;
}

bool VulkanFrameWarp::record(VkCommandBuffer cmd, const WarpPlan& plan, const VulkanWarpViews& views,
                             WarpFrameToken* outToken)
{
    if (!outToken) {
        lastError_ = "outToken is required; call retireFrame() or discardFrame() on the returned token";
        return false;
    }
    *outToken = {};
    if (!ready_ || !cmd || !plan.valid || !views.hudless || !views.depth || !views.output) {
        lastError_ = "Invalid record() state or null views";
        return false;
    }
    if (views.outputFormat != outputFormat_ || views.outputLayout != VK_IMAGE_LAYOUT_GENERAL) {
        lastError_ = "Vulkan warp output must match the pipeline format and use GENERAL layout";
        return false;
    }
    const bool isPassthrough = (plan.path == WarpPath::Passthrough);
    const bool isScatter = (plan.path == WarpPath::ScatterResolve);
    const bool usesExternalMatrix = !isPassthrough && views.matrixBuffer != VK_NULL_HANDLE;
    if (usesExternalMatrix && (!isScatter || (views.matrixBufferOffset & 3u) != 0u)) {
        lastError_ = "GPU late-latch requires ScatterResolve and an aligned matrix buffer offset";
        return false;
    }
    const uint32_t outW = plan.constants.outputSize[0];
    const uint32_t outH = plan.constants.outputSize[1];
    const uint32_t depW = plan.constants.depthSize[0];
    const uint32_t depH = plan.constants.depthSize[1];
    if (outW == 0 || outH == 0 || outW > maxWidth_ || outH > maxHeight_ || depW == 0 || depH == 0) {
        lastError_ = "Warp dimensions must be non-zero and within initialized maxWidth/maxHeight";
        return false;
    }
    const VkDeviceSize activeScatterBytes = static_cast<VkDeviceSize>(outW) * outH * sizeof(uint64_t);
    if (activeScatterBytes > maxStorageBufferRange_) {
        lastError_ = "Active scatter buffer range exceeds physical device maxStorageBufferRange";
        return false;
    }

    uint32_t slot = kFrameRingSize;
    for (uint32_t probe = 0; probe < kFrameRingSize; ++probe) {
        const uint32_t cand = (ringSlot_ + probe) % kFrameRingSize;
        if (!slotInUse_[cand]) {
            slot = cand;
            break;
        }
    }
    if (slot == kFrameRingSize) {
        lastError_ = "All 8 frame ring slots are in use; call retireFrame() or discardFrame() first";
        return false;
    }
    ringSlot_ = (slot + 1u) % kFrameRingSize;

    // Upload constants (matrices can still be overwritten late via updateLateLatchMatrices(token, ...)).
    WarpConstants c = plan.constants;
    if (!views.historyHudless || !views.historyDepth) c.flags &= ~(kWarpHasHistory | kWarpHistoryConfidence);
    if (plan.path == WarpPath::Passthrough) {
        c.targetToRendered = Mat4::identity();
        c.renderedToTarget = Mat4::identity();
    }
    bool needClear = false;
    uint64_t slotEpoch = 0;
    if (isScatter) {
        if (scatterDirty_ || scatterGen_ == 0 || scatterGen_ >= 63 || outW != lastOutW_ || outH != lastOutH_) {
            scatterGen_ = 1;
            lastOutW_ = outW;
            lastOutH_ = outH;
            scatterDirty_ = false;
            needClear = true;
            ++clearEpoch_;
        } else {
            ++scatterGen_;
        }
        slotEpoch = clearEpoch_;
        c.scatterGen = scatterGen_;
    }
    const uint64_t tokId = nextTokenId_++;
    if (nextTokenId_ == 0) nextTokenId_ = 1;
    slotInUse_[slot] = true;
    slotTokenId_[slot] = tokId;
    slotIsPassthrough_[slot] = isPassthrough;
    slotIsScatter_[slot] = isScatter;
    slotClearedScatter_[slot] = needClear;
    slotInvalidated_[slot] = false;
    slotUsesExternalMatrix_[slot] = usesExternalMatrix;
    slotClearEpoch_[slot] = slotEpoch;
    if (outToken) {
        outToken->tokenId = tokId;
        outToken->slot = slot;
        outToken->scatterGen = isScatter ? scatterGen_ : 0u;
        outToken->isScatter = isScatter;
        outToken->isPassthrough = isPassthrough;
        outToken->usesExternalMatrix = usesExternalMatrix;
        outToken->clearedScatter = needClear;
        outToken->valid = true;
    }
    const VkDeviceSize uboOffset = kUboStrideBytes * slot;
    std::memcpy(uboMapped_ + uboOffset, &c, sizeof(WarpConstants));
    if (usesExternalMatrix) {
        const VkBufferCopy copy{views.matrixBufferOffset, uboOffset, sizeof(WarpMatrixBuffer)};
        fn_.cmdCopyBuffer(cmd, views.matrixBuffer, uboBuffer_, 1, &copy);
        VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = uboBuffer_;
        barrier.offset = uboOffset;
        barrier.size = sizeof(WarpMatrixBuffer);
        fn_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 0, nullptr, 1, &barrier, 0, nullptr);
    }
    updateDescriptors(slot, views, activeScatterBytes);

    fn_.cmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &descriptorSets_[slot], 0, nullptr);

    const uint32_t outGX = (outW + 7u) / 8u;
    const uint32_t outGY = (outH + 7u) / 8u;

    if (plan.path == WarpPath::Passthrough || plan.path == WarpPath::Gather) {
        fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gatherPipeline_);
        fn_.cmdDispatch(cmd, outGX, outGY, 1);
        return true;
    }

    // Inter-frame dependency: previous frame's resolve (or earlier scatter) must complete before
    // this frame clears or overwrites the shared scatter buffer.
    if (scatterEverUsed_) {
        VkBufferMemoryBarrier prevFrameBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        prevFrameBarrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        prevFrameBarrier.dstAccessMask = needClear
            ? VK_ACCESS_TRANSFER_WRITE_BIT
            : (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        prevFrameBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        prevFrameBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        prevFrameBarrier.buffer = scatterBuffer_;
        prevFrameBarrier.offset = 0;
        prevFrameBarrier.size = scatterSizeBytes_;
        fn_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               needClear ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 0, nullptr, 1, &prevFrameBarrier, 0, nullptr);
    }
    scatterEverUsed_ = true;

    // Clear scatter buffer only on first frame, resolution change, discarded clear, or every 63rd frame wraparound.
    if (needClear) {
        fn_.cmdFillBuffer(cmd, scatterBuffer_, 0, activeScatterBytes, 0);

        VkBufferMemoryBarrier clearBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        clearBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        clearBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        clearBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        clearBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        clearBarrier.buffer = scatterBuffer_;
        clearBarrier.offset = 0;
        clearBarrier.size = activeScatterBytes;
        fn_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 0, nullptr, 1, &clearBarrier, 0, nullptr);
    }

    if (useScatter32_) {
        const uint32_t depGX = (depW + 7u) / 8u;
        const uint32_t depGY = (depH + 7u) / 8u;
        fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, scatter32DepthPipeline_);
        fn_.cmdDispatch(cmd, depGX, depGY, 1);

        VkBufferMemoryBarrier depthBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        depthBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        depthBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        depthBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        depthBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        depthBarrier.buffer = scatterBuffer_;
        depthBarrier.offset = 0;
        depthBarrier.size = activeScatterBytes;
        fn_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 0, nullptr, 1, &depthBarrier, 0, nullptr);

        fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, scatter32CoordPipeline_);
        fn_.cmdDispatch(cmd, depGX, depGY, 1);

        VkBufferMemoryBarrier coordBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        coordBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        coordBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        coordBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        coordBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        coordBarrier.buffer = scatterBuffer_;
        coordBarrier.offset = 0;
        coordBarrier.size = activeScatterBytes;
        fn_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 0, nullptr, 1, &coordBarrier, 0, nullptr);

        fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, resolve32Pipeline_);
        fn_.cmdDispatch(cmd, outGX, outGY, 1);
    } else {
        fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, scatterPipeline_);
        fn_.cmdDispatch(cmd, (depW + 7u) / 8u, (depH + 7u) / 8u, 1);

        VkBufferMemoryBarrier scatterBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        scatterBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        scatterBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        scatterBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        scatterBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        scatterBarrier.buffer = scatterBuffer_;
        scatterBarrier.offset = 0;
        scatterBarrier.size = activeScatterBytes;
        fn_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 0, nullptr, 1, &scatterBarrier, 0, nullptr);

        fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, resolvePipeline_);
        fn_.cmdDispatch(cmd, outGX, outGY, 1);
    }
    return true;
}

} // namespace open_reflex
