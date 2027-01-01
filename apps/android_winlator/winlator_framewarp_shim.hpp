#pragma once

#include "open_reflex/latency_pacer.hpp"
#include "open_reflex/latewarp_provider_vk.h"
#include "open_reflex/vulkan_timing.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

namespace open_reflex::winlator {

// ---------------------------------------------------------------------------
// 1. Swapchain format selection
// ---------------------------------------------------------------------------

enum class ShaderVariant : uint32_t {
    Unsupported = 0,
    Rgba16f = 1,         // VK_FORMAT_R16G16B16A16_SFLOAT (default)
    Rgba8 = 2,           // VK_FORMAT_R8G8B8A8_UNORM
    Rgb10A2 = 3,         // VK_FORMAT_A2B10G10R10_UNORM_PACK32
    Bgra8Formatless = 4, // VK_FORMAT_B8G8R8A8_UNORM (capability-gated)
};

// Mirror the relevant VkFormatFeatureFlagBits2 bits locally so callers using
// Vulkan 1.1/1.2 headers still compile cleanly without version gating.
inline constexpr uint64_t kFeature2StorageImageBit = 0x00000002ULL; // VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT
inline constexpr uint64_t kFeature2StorageWriteWithoutFormatBit = 0x100000000ULL; // VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT

struct FormatCapabilities {
    // True only if VkPhysicalDeviceFeatures::shaderStorageImageWriteWithoutFormat
    // was enabled at VkDevice creation time.
    bool deviceStorageWriteWithoutFormat = false;
    // Optimal-tiling VkFormatFeatureFlags2 reported for VK_FORMAT_B8G8R8A8_UNORM.
    uint64_t bgra8OptimalFormatFeatures2 = 0;
};

struct SwapchainFormatSelection {
    bool supported = false;
    VkFormat format = VK_FORMAT_UNDEFINED;
    ShaderVariant variant = ShaderVariant::Unsupported;
    bool allowFormatlessBgra8 = false;
    const char* reason = "";
};

SwapchainFormatSelection selectSwapchainFormat(VkFormat format,
                                               const FormatCapabilities& caps);

SwapchainFormatSelection pickPreferredSwapchainFormat(const std::vector<VkFormat>& candidates,
                                                      const FormatCapabilities& caps,
                                                      bool preferHdr);

// ---------------------------------------------------------------------------
// 2. Explicit layout barrier helpers
// ---------------------------------------------------------------------------

enum class ImageRole : uint32_t {
    Hudless = 0,
    Depth = 1,
    Backbuffer = 2,
    Ui = 3,
    NoWarpMask = 4,
    Output = 5,
    HistoryHudless = 6,
    HistoryDepth = 7,
};

struct ImageTransitionSpec {
    VkImage image = VK_NULL_HANDLE;
    ImageRole role = ImageRole::Hudless;
    VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout newLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageAspectFlags aspectMask = 0; // 0 = auto (DEPTH_BIT for Depth, COLOR_BIT otherwise)
    uint32_t baseMipLevel = 0;
    uint32_t levelCount = 1;
    uint32_t baseArrayLayer = 0;
    uint32_t layerCount = 1;
};

struct ResolvedImageBarrier {
    VkPipelineStageFlags srcStageMask = 0;
    VkPipelineStageFlags dstStageMask = 0;
    VkImageMemoryBarrier barrier{};
};

// Builds a single explicit VkImageMemoryBarrier and matching stage masks.
// Rejects null images, invalid target layouts, and transitioning readable inputs
// (Hudless, Depth, Backbuffer, Ui, NoWarpMask) from VK_IMAGE_LAYOUT_UNDEFINED.
bool buildImageBarrier(const ImageTransitionSpec& spec,
                       ResolvedImageBarrier& outBarrier,
                       const char** outError = nullptr);

struct WarpEntryImages {
    VkImage hudless = VK_NULL_HANDLE;
    VkImageLayout hudlessOldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkImage depth = VK_NULL_HANDLE;
    VkImageLayout depthOldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    bool depthHasStencil = false;

    VkImage backbuffer = VK_NULL_HANDLE;
    VkImageLayout backbufferOldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkImage ui = VK_NULL_HANDLE;
    VkImageLayout uiOldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkImage noWarpMask = VK_NULL_HANDLE;
    VkImageLayout noWarpMaskOldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkImage historyHudless = VK_NULL_HANDLE;
    VkImageLayout historyHudlessOldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkImage historyDepth = VK_NULL_HANDLE;
    VkImageLayout historyDepthOldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    bool historyDepthHasStencil = false;

    VkImage output = VK_NULL_HANDLE;
    VkImageLayout outputOldLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    // SHADER_READ_ONLY_OPTIMAL or GENERAL.
    VkImageLayout inputTargetLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
};

// Emits barriers transitioning hudless/depth/optional inputs for compute reads
// and output to VK_IMAGE_LAYOUT_GENERAL for compute storage writes.
bool recordWarpEntryBarriers(VkCommandBuffer cmd,
                             PFN_vkCmdPipelineBarrier cmdPipelineBarrier,
                             const WarpEntryImages& images,
                             const char** outError = nullptr);

// Emits a barrier transitioning the warp output from GENERAL to `targetLayout`
// (e.g., PRESENT_SRC_KHR, TRANSFER_SRC_OPTIMAL, COLOR_ATTACHMENT_OPTIMAL).
bool recordWarpExitBarrier(VkCommandBuffer cmd,
                           PFN_vkCmdPipelineBarrier cmdPipelineBarrier,
                           VkImage outputImage,
                           VkImageLayout targetLayout,
                           const char** outError = nullptr);

// ---------------------------------------------------------------------------
// 3. Fenced per-swapchain-image token ring (handles out-of-order acquire,
//    resize drain, failed vkQueueSubmit discard, <= 8 image bound)
// ---------------------------------------------------------------------------

inline constexpr uint32_t kMaxSwapchainImages = OPEN_REFLEX_PROVIDER_VK_RING_SIZE;

class SwapchainTokenRing {
public:
    using TokenCallback = std::function<void(const OpenReflexLatewarpVkToken&)>;
    using FenceWaitCallback = std::function<bool(VkFence)>;

    enum class SlotState : uint32_t {
        Empty = 0,
        Recorded = 1,  // Attached after EvaluateFenced, not yet submitted
        Submitted = 2, // vkQueueSubmit succeeded; waiting for fence retirement
    };

    struct SlotInfo {
        SlotState state = SlotState::Empty;
        OpenReflexLatewarpVkToken token{};
        VkFence fence = VK_NULL_HANDLE;
        uint64_t epoch = 0;
    };

    // Initializes or re-initializes an empty ring for `imageCount` in [1, 8].
    // Fails if any slot is still live (call drainAll() first on resize).
    bool configure(uint32_t imageCount);

    uint32_t imageCount() const { return imageCount_; }
    uint32_t inFlightCount() const;
    uint64_t resizeEpoch() const { return resizeEpoch_; }
    bool isSlotBusy(uint32_t imageIndex) const;
    const SlotInfo* slotInfo(uint32_t imageIndex) const;

    // Attaches a newly recorded token to `imageIndex`.
    // Rejects invalid/zero/duplicate tokens, busy slots, out-of-range indices, or >8 live slots.
    bool attachRecorded(uint32_t imageIndex,
                        const OpenReflexLatewarpVkToken& token,
                        VkFence fence = VK_NULL_HANDLE);

    // Marks the recorded token on `imageIndex` as submitted to a Vulkan queue.
    bool markSubmitted(uint32_t imageIndex, uint64_t tokenId, VkFence fence = VK_NULL_HANDLE);

    // Discards an unsubmitted recording (e.g., command buffer aborted before submit).
    bool discardUnsubmitted(uint32_t imageIndex, uint64_t tokenId, const TokenCallback& discardFn);

    // Discards a token after vkQueueSubmit returned an error (works for Recorded or Submitted
    // slots when the driver guarantees the command buffer was not enqueued).
    bool discardOnSubmitFailure(uint32_t imageIndex, uint64_t tokenId, const TokenCallback& discardFn);

    // Retires a submitted token after its GPU fence has signaled.
    bool retireImage(uint32_t imageIndex, uint64_t tokenId, const TokenCallback& retireFn);

    // Retires all submitted slots bound to `fence`. Returns count retired.
    uint32_t retireByFence(VkFence fence, const TokenCallback& retireFn);

    // Resize / teardown drain:
    //   - Unsubmitted tokens are released via `discardFn`.
    //   - Submitted tokens require both a non-null fence and `waitFenceFn` returning true
    //     before release via `retireFn`; otherwise the slot stays live and drainAll returns false.
    // Increments resizeEpoch_ and returns true only when every slot is drained.
    bool drainAll(const FenceWaitCallback& waitFenceFn,
                  const TokenCallback& retireFn,
                  const TokenCallback& discardFn);

private:
    bool hasDuplicateTokenId(uint64_t tokenId) const;

    uint32_t imageCount_ = 0;
    uint64_t resizeEpoch_ = 1;
    std::array<SlotInfo, kMaxSwapchainImages> slots_{};
};

// ---------------------------------------------------------------------------
// 4. Optional VulkanPresentFeedback + LatencyPacer acquire/submit helper
// ---------------------------------------------------------------------------

class WinlatorPacingHelper {
public:
    struct Config {
        bool enabled = false;
        double targetFps = 0.0; // 0 = uncapped
        uint32_t maxDriftDenominator = 4;
    };

    void configure(const Config& cfg);
    void reset();

    bool configureFeedback(VkDevice device,
                           VkSwapchainKHR swapchain,
                           const VulkanPresentFeedback::Dispatch& api,
                           bool extRequested,
                           bool googleFixedRefresh);

    bool enabled() const { return enabled_; }
    bool feedbackActive() const { return feedbackActive_; }

    // Returns nanoseconds to wait before acquiring/sampling input.
    // Always returns 0 when pacing is disabled.
    uint64_t computeAcquireWaitNs(uint64_t nowNs, const LatencyPacer::QueueState& queue) const;

    // Optional simple deadline wait using LatencyPacer::computeWaitNs().
    uint64_t computeFrameWaitNs(uint64_t nowNs) const;

    // Records frame release/present timestamp and advances pacer state.
    void recordFrame(uint64_t timestampNs);

    // Reports completed CPU/GPU render frame timing sample.
    bool recordCompletedTiming(const LatencyPacer::CompletedFrameTiming& timing);

    // Wraps vkQueuePresentKHR; passes straight through when feedback is inactive.
    VkResult present(PFN_vkQueuePresentKHR submit, VkQueue queue, const VkPresentInfoKHR& info);

    template <class NowFn>
    VkResult pollFeedback(NowFn&& now)
    {
        if (!enabled_ || !feedbackActive_) {
            return VK_SUCCESS;
        }
        return feedback_.poll(std::forward<NowFn>(now));
    }

    uint64_t nextRefreshNs(uint64_t nowNs) const;
    LatencyPacer::Stats stats() const { return pacer_.stats(); }

private:
    bool enabled_ = false;
    bool feedbackActive_ = false;
    LatencyPacer pacer_{};
    VulkanPresentFeedback feedback_{};
};

// ---------------------------------------------------------------------------
// 5. High-level Winlator VulkanRenderer shim facade
// ---------------------------------------------------------------------------

class WinlatorRendererShim {
public:
    struct ProviderApi {
        decltype(&OpenReflex_LatewarpVk_EvaluateFenced) evaluateFenced = nullptr;
        decltype(&OpenReflex_LatewarpVk_UpdateLateLatch) updateLateLatch = nullptr;
        decltype(&OpenReflex_LatewarpVk_Retire) retire = nullptr;
        decltype(&OpenReflex_LatewarpVk_Discard) discard = nullptr;
    };

    static ProviderApi defaultProviderApi();

    bool configureSwapchain(uint32_t imageCount,
                            VkFormat format,
                            const FormatCapabilities& caps);

    void attachProvider(OpenReflexLatewarpVkHandle handle);
    void attachProvider(OpenReflexLatewarpVkHandle handle, const ProviderApi& api);
    void detachProvider();

    bool resizeSwapchain(uint32_t newImageCount,
                         VkFormat newFormat,
                         const FormatCapabilities& caps,
                         const SwapchainTokenRing::FenceWaitCallback& waitFenceFn);

    int32_t recordWarp(uint32_t imageIndex,
                       VkCommandBuffer cmd,
                       const OpenReflexLatewarpVkEvalDesc& evalDesc,
                       VkFence submitFence,
                       OpenReflexLatewarpVkToken* outToken);

    int32_t updateLateLatch(const OpenReflexLatewarpVkToken& token,
                            const OpenReflexLatewarpVkMatrices& matrices);

    bool markSubmitted(uint32_t imageIndex, uint64_t tokenId, VkFence fence = VK_NULL_HANDLE);
    bool discardOnSubmitFailure(uint32_t imageIndex, uint64_t tokenId);
    bool discardUnsubmitted(uint32_t imageIndex, uint64_t tokenId);
    bool retireImage(uint32_t imageIndex, uint64_t tokenId);
    uint32_t retireByFence(VkFence fence);
    bool drainAll(const SwapchainTokenRing::FenceWaitCallback& waitFenceFn);

    const SwapchainFormatSelection& formatSelection() const { return formatSelection_; }
    SwapchainTokenRing& tokenRing() { return ring_; }
    const SwapchainTokenRing& tokenRing() const { return ring_; }
    WinlatorPacingHelper& pacing() { return pacing_; }
    const WinlatorPacingHelper& pacing() const { return pacing_; }

private:
    SwapchainFormatSelection formatSelection_{};
    SwapchainTokenRing ring_{};
    WinlatorPacingHelper pacing_{};
    OpenReflexLatewarpVkHandle provider_ = nullptr;
    ProviderApi api_{};
};

} // namespace open_reflex::winlator
