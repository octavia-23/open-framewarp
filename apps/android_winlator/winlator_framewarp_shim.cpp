#include "winlator_framewarp_shim.hpp"

#include <utility>

namespace open_reflex::winlator {

namespace {

bool isValidInputTargetLayout(VkImageLayout layout)
{
    return layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
           layout == VK_IMAGE_LAYOUT_GENERAL;
}

bool isReadableInputRole(ImageRole role)
{
    return role != ImageRole::Output;
}

void fillSrcSync(VkImageLayout oldLayout,
                 VkPipelineStageFlags& outStage,
                 VkAccessFlags& outAccess)
{
    switch (oldLayout) {
    case VK_IMAGE_LAYOUT_UNDEFINED:
        outStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        outAccess = 0;
        break;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        outStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        outAccess = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        outStage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        outAccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        outStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        outAccess = VK_ACCESS_TRANSFER_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        outStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        outAccess = VK_ACCESS_TRANSFER_READ_BIT;
        break;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        outStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        outAccess = VK_ACCESS_SHADER_READ_BIT;
        break;
    case VK_IMAGE_LAYOUT_GENERAL:
        outStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        outAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
        outStage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        outAccess = 0;
        break;
    default:
        outStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        outAccess = VK_ACCESS_MEMORY_WRITE_BIT;
        break;
    }
}

bool fillDstSync(ImageRole role,
                 VkImageLayout newLayout,
                 VkPipelineStageFlags& outStage,
                 VkAccessFlags& outAccess)
{
    if (role != ImageRole::Output) {
        if (!isValidInputTargetLayout(newLayout)) {
            return false;
        }
        outStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        outAccess = VK_ACCESS_SHADER_READ_BIT;
        return true;
    }

    switch (newLayout) {
    case VK_IMAGE_LAYOUT_GENERAL:
        outStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        outAccess = VK_ACCESS_SHADER_WRITE_BIT;
        return true;
    case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
        outStage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        outAccess = 0;
        return true;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        outStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        outAccess = VK_ACCESS_TRANSFER_READ_BIT;
        return true;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        outStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        outAccess = VK_ACCESS_TRANSFER_WRITE_BIT;
        return true;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        outStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        outAccess = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        return true;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        outStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        outAccess = VK_ACCESS_SHADER_READ_BIT;
        return true;
    default:
        return false;
    }
}

bool hasBgra8FormatlessCapability(const FormatCapabilities& caps)
{
    const uint64_t required = kFeature2StorageImageBit | kFeature2StorageWriteWithoutFormatBit;
    return caps.deviceStorageWriteWithoutFormat &&
           (caps.bgra8OptimalFormatFeatures2 & required) == required;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. Swapchain format selection
// ---------------------------------------------------------------------------

SwapchainFormatSelection selectSwapchainFormat(VkFormat format,
                                               const FormatCapabilities& caps)
{
    SwapchainFormatSelection sel{};
    switch (format) {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        sel.supported = true;
        sel.format = format;
        sel.variant = ShaderVariant::Rgba16f;
        sel.reason = "RGBA16F supported with default shader variant";
        return sel;
    case VK_FORMAT_R8G8B8A8_UNORM:
        sel.supported = true;
        sel.format = format;
        sel.variant = ShaderVariant::Rgba8;
        sel.reason = "RGBA8_UNORM supported with rgba8 shader variant";
        return sel;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        sel.supported = true;
        sel.format = format;
        sel.variant = ShaderVariant::Rgb10A2;
        sel.reason = "A2B10G10R10_UNORM supported with rgb10_a2 shader variant";
        return sel;
    case VK_FORMAT_B8G8R8A8_UNORM:
        if (!hasBgra8FormatlessCapability(caps)) {
            sel.supported = false;
            sel.format = VK_FORMAT_UNDEFINED;
            sel.variant = ShaderVariant::Unsupported;
            sel.reason = "BGRA8_UNORM requires shaderStorageImageWriteWithoutFormat plus STORAGE_IMAGE and STORAGE_WRITE_WITHOUT_FORMAT features";
            return sel;
        }
        sel.supported = true;
        sel.format = format;
        sel.variant = ShaderVariant::Bgra8Formatless;
        sel.allowFormatlessBgra8 = true;
        sel.reason = "BGRA8_UNORM supported with capability-gated formatless bgra8 shader variant";
        return sel;
    default:
        sel.supported = false;
        sel.format = VK_FORMAT_UNDEFINED;
        sel.variant = ShaderVariant::Unsupported;
        sel.reason = "Swapchain format has no matching Open Reflex Vulkan shader variant";
        return sel;
    }
}

SwapchainFormatSelection pickPreferredSwapchainFormat(const std::vector<VkFormat>& candidates,
                                                      const FormatCapabilities& caps,
                                                      bool preferHdr)
{
    const std::array<VkFormat, 4> hdrOrder = {
        VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_FORMAT_A2B10G10R10_UNORM_PACK32,
        VK_FORMAT_R8G8B8A8_UNORM,
        VK_FORMAT_B8G8R8A8_UNORM,
    };
    const std::array<VkFormat, 4> sdrOrder = {
        VK_FORMAT_R8G8B8A8_UNORM,
        VK_FORMAT_B8G8R8A8_UNORM,
        VK_FORMAT_A2B10G10R10_UNORM_PACK32,
        VK_FORMAT_R16G16B16A16_SFLOAT,
    };
    const auto& order = preferHdr ? hdrOrder : sdrOrder;

    for (VkFormat preferred : order) {
        for (VkFormat cand : candidates) {
            if (cand != preferred) {
                continue;
            }
            const SwapchainFormatSelection sel = selectSwapchainFormat(cand, caps);
            if (sel.supported) {
                return sel;
            }
        }
    }

    SwapchainFormatSelection none{};
    none.reason = "No compatible swapchain format found in candidate list";
    return none;
}

// ---------------------------------------------------------------------------
// 2. Explicit layout barrier helpers
// ---------------------------------------------------------------------------

bool buildImageBarrier(const ImageTransitionSpec& spec,
                       ResolvedImageBarrier& outBarrier,
                       const char** outError)
{
    outBarrier = {};
    if (spec.image == VK_NULL_HANDLE) {
        if (outError) *outError = "Image handle is null";
        return false;
    }
    if (spec.levelCount == 0 || spec.layerCount == 0) {
        if (outError) *outError = "Image barrier levelCount and layerCount must be non-zero";
        return false;
    }
    if (isReadableInputRole(spec.role) && spec.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
        if (outError) *outError = "Readable warp input cannot transition from VK_IMAGE_LAYOUT_UNDEFINED";
        return false;
    }

    VkPipelineStageFlags srcStage = 0;
    VkAccessFlags srcAccess = 0;
    VkPipelineStageFlags dstStage = 0;
    VkAccessFlags dstAccess = 0;
    fillSrcSync(spec.oldLayout, srcStage, srcAccess);
    if (!fillDstSync(spec.role, spec.newLayout, dstStage, dstAccess)) {
        if (outError) *outError = "Invalid target image layout for role";
        return false;
    }

    const VkImageAspectFlags aspect = (spec.aspectMask != 0)
        ? spec.aspectMask
        : ((spec.role == ImageRole::Depth || spec.role == ImageRole::HistoryDepth)
               ? VK_IMAGE_ASPECT_DEPTH_BIT
               : VK_IMAGE_ASPECT_COLOR_BIT);

    outBarrier.srcStageMask = srcStage;
    outBarrier.dstStageMask = dstStage;
    outBarrier.barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    outBarrier.barrier.srcAccessMask = srcAccess;
    outBarrier.barrier.dstAccessMask = dstAccess;
    outBarrier.barrier.oldLayout = spec.oldLayout;
    outBarrier.barrier.newLayout = spec.newLayout;
    outBarrier.barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    outBarrier.barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    outBarrier.barrier.image = spec.image;
    outBarrier.barrier.subresourceRange.aspectMask = aspect;
    outBarrier.barrier.subresourceRange.baseMipLevel = spec.baseMipLevel;
    outBarrier.barrier.subresourceRange.levelCount = spec.levelCount;
    outBarrier.barrier.subresourceRange.baseArrayLayer = spec.baseArrayLayer;
    outBarrier.barrier.subresourceRange.layerCount = spec.layerCount;
    return true;
}

bool recordWarpEntryBarriers(VkCommandBuffer cmd,
                             PFN_vkCmdPipelineBarrier cmdPipelineBarrier,
                             const WarpEntryImages& images,
                             const char** outError)
{
    if (!cmd || !cmdPipelineBarrier) {
        if (outError) *outError = "Null command buffer or vkCmdPipelineBarrier";
        return false;
    }
    if (!isValidInputTargetLayout(images.inputTargetLayout)) {
        if (outError) *outError = "inputTargetLayout must be SHADER_READ_ONLY_OPTIMAL or GENERAL";
        return false;
    }
    if (!images.hudless || !images.depth || !images.output) {
        if (outError) *outError = "hudless, depth, and output images are required";
        return false;
    }

    std::array<ResolvedImageBarrier, 8> resolved{};
    uint32_t count = 0;

    auto push = [&](VkImage img, ImageRole role, VkImageLayout oldLayout,
                    VkImageLayout newLayout, VkImageAspectFlags aspect = 0) -> bool {
        if (img == VK_NULL_HANDLE) {
            return true;
        }
        ImageTransitionSpec spec{};
        spec.image = img;
        spec.role = role;
        spec.oldLayout = oldLayout;
        spec.newLayout = newLayout;
        spec.aspectMask = aspect;
        return buildImageBarrier(spec, resolved[count++], outError);
    };

    const VkImageAspectFlags depthAspect = VK_IMAGE_ASPECT_DEPTH_BIT |
        (images.depthHasStencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u);
    const VkImageAspectFlags historyDepthAspect = VK_IMAGE_ASPECT_DEPTH_BIT |
        (images.historyDepthHasStencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u);

    if (!push(images.hudless, ImageRole::Hudless, images.hudlessOldLayout, images.inputTargetLayout) ||
        !push(images.depth, ImageRole::Depth, images.depthOldLayout, images.inputTargetLayout, depthAspect) ||
        !push(images.backbuffer, ImageRole::Backbuffer, images.backbufferOldLayout, images.inputTargetLayout) ||
        !push(images.ui, ImageRole::Ui, images.uiOldLayout, images.inputTargetLayout) ||
        !push(images.noWarpMask, ImageRole::NoWarpMask, images.noWarpMaskOldLayout, images.inputTargetLayout) ||
        !push(images.historyHudless, ImageRole::HistoryHudless, images.historyHudlessOldLayout, images.inputTargetLayout) ||
        !push(images.historyDepth, ImageRole::HistoryDepth, images.historyDepthOldLayout, images.inputTargetLayout, historyDepthAspect) ||
        !push(images.output, ImageRole::Output, images.outputOldLayout, VK_IMAGE_LAYOUT_GENERAL)) {
        return false;
    }

    VkPipelineStageFlags unionSrcStages = 0;
    VkPipelineStageFlags unionDstStages = 0;
    std::array<VkImageMemoryBarrier, 8> raw{};
    for (uint32_t i = 0; i < count; ++i) {
        unionSrcStages |= resolved[i].srcStageMask;
        unionDstStages |= resolved[i].dstStageMask;
        raw[i] = resolved[i].barrier;
    }

    cmdPipelineBarrier(cmd, unionSrcStages, unionDstStages, 0,
                       0, nullptr, 0, nullptr, count, raw.data());
    return true;
}

bool recordWarpExitBarrier(VkCommandBuffer cmd,
                           PFN_vkCmdPipelineBarrier cmdPipelineBarrier,
                           VkImage outputImage,
                           VkImageLayout targetLayout,
                           const char** outError)
{
    if (!cmd || !cmdPipelineBarrier) {
        if (outError) *outError = "Null command buffer or vkCmdPipelineBarrier";
        return false;
    }
    ImageTransitionSpec spec{};
    spec.image = outputImage;
    spec.role = ImageRole::Output;
    spec.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    spec.newLayout = targetLayout;

    ResolvedImageBarrier resolved{};
    if (!buildImageBarrier(spec, resolved, outError)) {
        return false;
    }
    cmdPipelineBarrier(cmd, resolved.srcStageMask, resolved.dstStageMask, 0,
                       0, nullptr, 0, nullptr, 1, &resolved.barrier);
    return true;
}

// ---------------------------------------------------------------------------
// 3. Fenced per-swapchain-image token ring
// ---------------------------------------------------------------------------

bool SwapchainTokenRing::configure(uint32_t imageCount)
{
    if (imageCount == 0 || imageCount > kMaxSwapchainImages) {
        return false;
    }
    if (inFlightCount() != 0) {
        return false;
    }
    imageCount_ = imageCount;
    for (auto& s : slots_) {
        s = {};
    }
    return true;
}

uint32_t SwapchainTokenRing::inFlightCount() const
{
    uint32_t count = 0;
    for (uint32_t i = 0; i < imageCount_; ++i) {
        if (slots_[i].state != SlotState::Empty) {
            ++count;
        }
    }
    return count;
}

bool SwapchainTokenRing::isSlotBusy(uint32_t imageIndex) const
{
    return imageIndex < imageCount_ && slots_[imageIndex].state != SlotState::Empty;
}

const SwapchainTokenRing::SlotInfo* SwapchainTokenRing::slotInfo(uint32_t imageIndex) const
{
    if (imageIndex >= imageCount_) {
        return nullptr;
    }
    return &slots_[imageIndex];
}

bool SwapchainTokenRing::hasDuplicateTokenId(uint64_t tokenId) const
{
    for (uint32_t i = 0; i < imageCount_; ++i) {
        if (slots_[i].state != SlotState::Empty && slots_[i].token.tokenId == tokenId) {
            return true;
        }
    }
    return false;
}

bool SwapchainTokenRing::attachRecorded(uint32_t imageIndex,
                                        const OpenReflexLatewarpVkToken& token,
                                        VkFence fence)
{
    if (imageIndex >= imageCount_) {
        return false;
    }
    if (token.valid == 0u || token.tokenId == 0u || token.slot >= kMaxSwapchainImages) {
        return false;
    }
    if (slots_[imageIndex].state != SlotState::Empty) {
        return false;
    }
    if (inFlightCount() >= kMaxSwapchainImages) {
        return false;
    }
    if (hasDuplicateTokenId(token.tokenId)) {
        return false;
    }

    slots_[imageIndex].state = SlotState::Recorded;
    slots_[imageIndex].token = token;
    slots_[imageIndex].fence = fence;
    slots_[imageIndex].epoch = resizeEpoch_;
    return true;
}

bool SwapchainTokenRing::markSubmitted(uint32_t imageIndex, uint64_t tokenId, VkFence fence)
{
    if (imageIndex >= imageCount_) {
        return false;
    }
    SlotInfo& slot = slots_[imageIndex];
    if (slot.state != SlotState::Recorded || slot.token.tokenId != tokenId) {
        return false;
    }
    slot.state = SlotState::Submitted;
    if (fence != VK_NULL_HANDLE) {
        slot.fence = fence;
    }
    return true;
}

bool SwapchainTokenRing::discardUnsubmitted(uint32_t imageIndex,
                                            uint64_t tokenId,
                                            const TokenCallback& discardFn)
{
    if (imageIndex >= imageCount_) {
        return false;
    }
    SlotInfo& slot = slots_[imageIndex];
    if (slot.state != SlotState::Recorded || slot.token.tokenId != tokenId) {
        return false;
    }
    const OpenReflexLatewarpVkToken tok = slot.token;
    slot = {};
    if (discardFn) {
        discardFn(tok);
    }
    return true;
}

bool SwapchainTokenRing::discardOnSubmitFailure(uint32_t imageIndex,
                                                uint64_t tokenId,
                                                const TokenCallback& discardFn)
{
    if (imageIndex >= imageCount_) {
        return false;
    }
    SlotInfo& slot = slots_[imageIndex];
    if (slot.state == SlotState::Empty || slot.token.tokenId != tokenId) {
        return false;
    }
    const OpenReflexLatewarpVkToken tok = slot.token;
    slot = {};
    if (discardFn) {
        discardFn(tok);
    }
    return true;
}

bool SwapchainTokenRing::retireImage(uint32_t imageIndex,
                                     uint64_t tokenId,
                                     const TokenCallback& retireFn)
{
    if (imageIndex >= imageCount_) {
        return false;
    }
    SlotInfo& slot = slots_[imageIndex];
    if (slot.state != SlotState::Submitted || slot.token.tokenId != tokenId) {
        return false;
    }
    const OpenReflexLatewarpVkToken tok = slot.token;
    slot = {};
    if (retireFn) {
        retireFn(tok);
    }
    return true;
}

uint32_t SwapchainTokenRing::retireByFence(VkFence fence, const TokenCallback& retireFn)
{
    if (fence == VK_NULL_HANDLE) {
        return 0;
    }
    uint32_t retired = 0;
    for (uint32_t i = 0; i < imageCount_; ++i) {
        SlotInfo& slot = slots_[i];
        if (slot.state == SlotState::Submitted && slot.fence == fence) {
            const OpenReflexLatewarpVkToken tok = slot.token;
            slot = {};
            if (retireFn) {
                retireFn(tok);
            }
            ++retired;
        }
    }
    return retired;
}

bool SwapchainTokenRing::drainAll(const FenceWaitCallback& waitFenceFn,
                                  const TokenCallback& retireFn,
                                  const TokenCallback& discardFn)
{
    bool allDrained = true;
    for (uint32_t i = 0; i < imageCount_; ++i) {
        SlotInfo& slot = slots_[i];
        if (slot.state == SlotState::Empty) {
            continue;
        }
        if (slot.state == SlotState::Recorded) {
            const OpenReflexLatewarpVkToken tok = slot.token;
            slot = {};
            if (discardFn) {
                discardFn(tok);
            }
            continue;
        }
        // Submitted: require both a valid fence and wait callback before retiring.
        if (slot.fence == VK_NULL_HANDLE || !waitFenceFn || !waitFenceFn(slot.fence)) {
            allDrained = false;
            continue;
        }
        const OpenReflexLatewarpVkToken tok = slot.token;
        slot = {};
        if (retireFn) {
            retireFn(tok);
        }
    }
    if (allDrained) {
        ++resizeEpoch_;
    }
    return allDrained;
}

// ---------------------------------------------------------------------------
// 4. Optional VulkanPresentFeedback + LatencyPacer helper
// ---------------------------------------------------------------------------

void WinlatorPacingHelper::configure(const Config& cfg)
{
    enabled_ = cfg.enabled;
    feedbackActive_ = false;
    feedback_ = {};
    LatencyPacer::Config pc{};
    pc.targetFps = cfg.targetFps;
    pc.maxDriftDenominator = cfg.maxDriftDenominator;
    pacer_.configure(pc);
}

void WinlatorPacingHelper::reset()
{
    pacer_.reset();
    feedbackActive_ = false;
    feedback_ = {};
}

bool WinlatorPacingHelper::configureFeedback(VkDevice device,
                                             VkSwapchainKHR swapchain,
                                             const VulkanPresentFeedback::Dispatch& api,
                                             bool extRequested,
                                             bool googleFixedRefresh)
{
    if (!enabled_) {
        feedbackActive_ = false;
        return false;
    }
    feedbackActive_ = feedback_.configure(device, swapchain, api, extRequested, googleFixedRefresh);
    return feedbackActive_;
}

uint64_t WinlatorPacingHelper::computeAcquireWaitNs(uint64_t nowNs,
                                                    const LatencyPacer::QueueState& queue) const
{
    if (!enabled_) {
        return 0;
    }
    if (feedbackActive_) {
        return feedback_.waitNs(pacer_, queue, nowNs);
    }
    return pacer_.computeSimulationWaitNs(nowNs, queue);
}

uint64_t WinlatorPacingHelper::computeFrameWaitNs(uint64_t nowNs) const
{
    if (!enabled_) {
        return 0;
    }
    return pacer_.computeWaitNs(nowNs);
}

void WinlatorPacingHelper::recordFrame(uint64_t timestampNs)
{
    if (!enabled_) {
        return;
    }
    pacer_.recordFrame(timestampNs);
}

bool WinlatorPacingHelper::recordCompletedTiming(const LatencyPacer::CompletedFrameTiming& timing)
{
    if (!enabled_) {
        return false;
    }
    return pacer_.recordCompletedFrameTiming(timing);
}

VkResult WinlatorPacingHelper::present(PFN_vkQueuePresentKHR submit,
                                       VkQueue queue,
                                       const VkPresentInfoKHR& info)
{
    if (!submit) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!enabled_ || !feedbackActive_) {
        return submit(queue, &info);
    }
    return feedback_.present(submit, queue, info);
}

uint64_t WinlatorPacingHelper::nextRefreshNs(uint64_t nowNs) const
{
    if (!enabled_ || !feedbackActive_) {
        return 0;
    }
    return feedback_.nextRefreshNs(nowNs);
}

// ---------------------------------------------------------------------------
// 5. High-level WinlatorRendererShim
// ---------------------------------------------------------------------------

bool WinlatorRendererShim::configureSwapchain(uint32_t imageCount,
                                              VkFormat format,
                                              const FormatCapabilities& caps)
{
    const SwapchainFormatSelection sel = selectSwapchainFormat(format, caps);
    if (!sel.supported) {
        return false;
    }
    if (!ring_.configure(imageCount)) {
        return false;
    }
    formatSelection_ = sel;
    return true;
}

WinlatorRendererShim::ProviderApi WinlatorRendererShim::defaultProviderApi()
{
    ProviderApi api{};
    api.evaluateFenced = &OpenReflex_LatewarpVk_EvaluateFenced;
    api.updateLateLatch = &OpenReflex_LatewarpVk_UpdateLateLatch;
    api.retire = &OpenReflex_LatewarpVk_Retire;
    api.discard = &OpenReflex_LatewarpVk_Discard;
    return api;
}

void WinlatorRendererShim::attachProvider(OpenReflexLatewarpVkHandle handle)
{
    attachProvider(handle, defaultProviderApi());
}

void WinlatorRendererShim::attachProvider(OpenReflexLatewarpVkHandle handle, const ProviderApi& api)
{
    provider_ = handle;
    api_ = api;
}

void WinlatorRendererShim::detachProvider()
{
    provider_ = nullptr;
    api_ = {};
}

bool WinlatorRendererShim::resizeSwapchain(uint32_t newImageCount,
                                           VkFormat newFormat,
                                           const FormatCapabilities& caps,
                                           const SwapchainTokenRing::FenceWaitCallback& waitFenceFn)
{
    const SwapchainFormatSelection sel = selectSwapchainFormat(newFormat, caps);
    if (!sel.supported || newImageCount == 0 || newImageCount > kMaxSwapchainImages) {
        return false;
    }
    if (!drainAll(waitFenceFn)) {
        return false;
    }
    pacing_.reset();
    if (!ring_.configure(newImageCount)) {
        return false;
    }
    formatSelection_ = sel;
    return true;
}

int32_t WinlatorRendererShim::recordWarp(uint32_t imageIndex,
                                         VkCommandBuffer cmd,
                                         const OpenReflexLatewarpVkEvalDesc& evalDesc,
                                         VkFence submitFence,
                                         OpenReflexLatewarpVkToken* outToken)
{
    if (outToken) {
        *outToken = {};
    }
    if (!provider_ || !api_.evaluateFenced || !api_.discard) {
        return -1;
    }
    if (imageIndex >= ring_.imageCount() || ring_.isSlotBusy(imageIndex)) {
        return -6;
    }
    if (!formatSelection_.supported || evalDesc.outputFormat != formatSelection_.format) {
        return -3;
    }

    OpenReflexLatewarpVkToken tok{};
    const int32_t rc = api_.evaluateFenced(provider_, cmd, &evalDesc, &tok);
    if (rc != 0) {
        return rc;
    }
    if (!ring_.attachRecorded(imageIndex, tok, submitFence)) {
        api_.discard(provider_, &tok);
        return -6;
    }
    if (outToken) {
        *outToken = tok;
    }
    return 0;
}

int32_t WinlatorRendererShim::updateLateLatch(const OpenReflexLatewarpVkToken& token,
                                              const OpenReflexLatewarpVkMatrices& matrices)
{
    if (!provider_ || !api_.updateLateLatch) {
        return -1;
    }
    return api_.updateLateLatch(provider_, &token, &matrices);
}

bool WinlatorRendererShim::markSubmitted(uint32_t imageIndex, uint64_t tokenId, VkFence fence)
{
    return ring_.markSubmitted(imageIndex, tokenId, fence);
}

bool WinlatorRendererShim::discardOnSubmitFailure(uint32_t imageIndex, uint64_t tokenId)
{
    return ring_.discardOnSubmitFailure(imageIndex, tokenId, [this](const OpenReflexLatewarpVkToken& tok) {
        if (provider_ && api_.discard) {
            api_.discard(provider_, &tok);
        }
    });
}

bool WinlatorRendererShim::discardUnsubmitted(uint32_t imageIndex, uint64_t tokenId)
{
    return ring_.discardUnsubmitted(imageIndex, tokenId, [this](const OpenReflexLatewarpVkToken& tok) {
        if (provider_ && api_.discard) {
            api_.discard(provider_, &tok);
        }
    });
}

bool WinlatorRendererShim::retireImage(uint32_t imageIndex, uint64_t tokenId)
{
    return ring_.retireImage(imageIndex, tokenId, [this](const OpenReflexLatewarpVkToken& tok) {
        if (provider_ && api_.retire) {
            api_.retire(provider_, &tok);
        }
    });
}

uint32_t WinlatorRendererShim::retireByFence(VkFence fence)
{
    return ring_.retireByFence(fence, [this](const OpenReflexLatewarpVkToken& tok) {
        if (provider_ && api_.retire) {
            api_.retire(provider_, &tok);
        }
    });
}

bool WinlatorRendererShim::drainAll(const SwapchainTokenRing::FenceWaitCallback& waitFenceFn)
{
    return ring_.drainAll(
        waitFenceFn,
        [this](const OpenReflexLatewarpVkToken& tok) {
            if (provider_ && api_.retire) {
                api_.retire(provider_, &tok);
            }
        },
        [this](const OpenReflexLatewarpVkToken& tok) {
            if (provider_ && api_.discard) {
                api_.discard(provider_, &tok);
            }
        });
}

} // namespace open_reflex::winlator
