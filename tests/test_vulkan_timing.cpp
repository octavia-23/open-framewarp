#include "open_reflex/vulkan_timing.hpp"

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (false)

namespace {

static VkResult g_googleResult = VK_INCOMPLETE;
static uint32_t g_googleBurstRemaining = 0;
static uint32_t g_googleBurstCalls = 0;
static bool g_googleForceAlwaysIncomplete = false;
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
static uint64_t g_propCounter = 0;
static uint64_t g_domCounter = 0;
static VkResult g_extResult = VK_SUCCESS;
static uint32_t g_extBurstRemaining = 0;
static uint32_t g_extBurstCalls = 0;
static bool g_extForceAlwaysIncomplete = false;
#endif
static VkResult g_presentOverride = VK_SUCCESS;
static bool g_usePresentOverride = false;
static const VkBaseInStructure* g_lastPresentPNext = nullptr;
static uint32_t g_lastPresentChainCount = 0;
static uint32_t g_presentCalls = 0;
static uint32_t g_durationCalls = 0;

static VKAPI_ATTR VkResult VKAPI_CALL durationQuery(VkDevice, VkSwapchainKHR,
                                                    VkRefreshCycleDurationGOOGLE* duration)
{
    ++g_durationCalls;
    duration->refreshDuration = 16000000;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL inspectPresent(VkQueue, const VkPresentInfoKHR* info)
{
    ++g_presentCalls;
    g_lastPresentPNext = static_cast<const VkBaseInStructure*>(info->pNext);
    g_lastPresentChainCount = info->swapchainCount;
    if (g_usePresentOverride) return g_presentOverride;
    const auto* base = static_cast<const VkBaseInStructure*>(info->pNext);
    if (!base) return VK_NOT_READY;
    if (base->sType == VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE) {
        const auto* list = static_cast<const VkPresentTimesInfoGOOGLE*>(info->pNext);
        if (list->swapchainCount == 1 && list->pTimes[0].desiredPresentTime == 0 &&
            list->pTimes[0].presentID >= 1) return VK_SUCCESS;
    }
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
    if (base->sType == VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT) {
        const auto* list = static_cast<const VkPresentTimingsInfoEXT*>(info->pNext);
        const auto& request = list->pTimingInfos[0];
        if (request.timeDomainId == 7 && request.targetTime == 0 &&
            request.presentStageQueries == VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT)
            return VK_SUBOPTIMAL_KHR;
    }
#endif
    return VK_ERROR_UNKNOWN;
}

static VKAPI_ATTR VkResult VKAPI_CALL googleQuery(VkDevice, VkSwapchainKHR, uint32_t* count,
                                                  VkPastPresentationTimingGOOGLE* reports)
{
    if (*count < 2) return VK_ERROR_UNKNOWN;
    *count = 2;
    reports[0].actualPresentTime = 123;
    reports[1].actualPresentTime = 110;
    return g_googleResult;
}

static VKAPI_ATTR VkResult VKAPI_CALL googleBurstQuery(VkDevice, VkSwapchainKHR, uint32_t* count,
                                                       VkPastPresentationTimingGOOGLE* reports)
{
    ++g_googleBurstCalls;
    const uint32_t cap = *count;
    if (g_googleForceAlwaysIncomplete) {
        const uint32_t emit = cap < 16 ? cap : 16;
        for (uint32_t i = 0; i < emit; ++i) reports[i].actualPresentTime = 10 + i;
        *count = emit;
        return VK_INCOMPLETE;
    }
    const uint32_t emit = g_googleBurstRemaining < cap ? g_googleBurstRemaining : cap;
    for (uint32_t i = 0; i < emit; ++i) {
        // Out-of-order descending timestamps in the first batch to confirm no regression.
        reports[i].actualPresentTime = 1000 + (g_googleBurstRemaining - i);
    }
    g_googleBurstRemaining -= emit;
    *count = emit;
    return g_googleBurstRemaining ? VK_INCOMPLETE : VK_SUCCESS;
}

#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
static VKAPI_ATTR VkResult VKAPI_CALL extQuery(VkDevice, const VkPastPresentationTimingInfoEXT* info,
                                               VkPastPresentationTimingPropertiesEXT* out)
{
    if (info->sType != VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT ||
        !out->presentationTimingCount) return VK_ERROR_UNKNOWN;
    out->timingPropertiesCounter = g_propCounter;
    out->timeDomainsCounter = g_domCounter;
    if (g_extResult != VK_SUCCESS && g_extResult != VK_INCOMPLETE) {
        out->presentationTimingCount = 0;
        return g_extResult;
    }
    auto& first = out->pPresentationTimings[0];
    if (!first.presentStageCount || !first.pPresentStages) return VK_ERROR_UNKNOWN;
    first.pPresentStages[0] = {VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT, 125};
    first.presentStageCount = 1;
    first.reportComplete = VK_TRUE;
    first.timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
    first.timeDomainId = 7;
    out->presentationTimingCount = 1;
    return g_extResult;
}

static VKAPI_ATTR VkResult VKAPI_CALL extBurstQuery(VkDevice, const VkPastPresentationTimingInfoEXT* info,
                                                    VkPastPresentationTimingPropertiesEXT* out)
{
    ++g_extBurstCalls;
    if (info->sType != VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT ||
        !out->presentationTimingCount) return VK_ERROR_UNKNOWN;
    out->timingPropertiesCounter = g_propCounter;
    out->timeDomainsCounter = g_domCounter;
    const uint32_t cap = out->presentationTimingCount;
    if (g_extForceAlwaysIncomplete) {
        const uint32_t emit = cap < 16 ? cap : 16;
        for (uint32_t i = 0; i < emit; ++i) {
            auto& r = out->pPresentationTimings[i];
            r.pPresentStages[0] = {VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT, 50 + i};
            r.presentStageCount = 1;
            r.reportComplete = VK_TRUE;
            r.timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
            r.timeDomainId = 7;
        }
        out->presentationTimingCount = emit;
        return VK_INCOMPLETE;
    }
    const uint32_t emit = g_extBurstRemaining < cap ? g_extBurstRemaining : cap;
    for (uint32_t i = 0; i < emit; ++i) {
        auto& r = out->pPresentationTimings[i];
        // Mix one incomplete report to verify draining still counts it as retired
        // without corrupting lastNs_.
        r.pPresentStages[0] = {VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT, 2000 + (26 - g_extBurstRemaining + i)};
        r.presentStageCount = 1;
        r.reportComplete = (i == 0) ? VK_FALSE : VK_TRUE;
        r.timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
        r.timeDomainId = 7;
    }
    g_extBurstRemaining -= emit;
    out->presentationTimingCount = emit;
    return g_extBurstRemaining ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL extAllocateOk(VkDevice, VkSwapchainKHR, uint32_t size)
{
    return size == 16 ? VK_SUCCESS : VK_ERROR_UNKNOWN;
}

static VKAPI_ATTR VkResult VKAPI_CALL extAllocateFail(VkDevice, VkSwapchainKHR, uint32_t)
{
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VKAPI_ATTR VkResult VKAPI_CALL extPropsFixed(VkDevice, VkSwapchainKHR,
                                                    VkSwapchainTimingPropertiesEXT* props,
                                                    uint64_t* counter)
{
    props->refreshInterval = props->refreshDuration = 16000000;
    if (counter) *counter = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL extPropsVrr(VkDevice, VkSwapchainKHR,
                                                  VkSwapchainTimingPropertiesEXT* props,
                                                  uint64_t* counter)
{
    props->refreshInterval = UINT64_MAX;
    props->refreshDuration = 16000000;
    if (counter) *counter = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL extDomainsMonotonic(VkDevice, VkSwapchainKHR,
                                                          VkSwapchainTimeDomainPropertiesEXT* info,
                                                          uint64_t* counter)
{
    info->timeDomainCount = 1;
    info->pTimeDomains[0] = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
    info->pTimeDomainIds[0] = 7;
    if (counter) *counter = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL extDomainsNoMonotonic(VkDevice, VkSwapchainKHR,
                                                            VkSwapchainTimeDomainPropertiesEXT* info,
                                                            uint64_t* counter)
{
    info->timeDomainCount = 1;
    info->pTimeDomains[0] = VK_TIME_DOMAIN_DEVICE_KHR;
    info->pTimeDomainIds[0] = 9;
    if (counter) *counter = 0;
    return VK_SUCCESS;
}
#endif

} // namespace

int main()
{
    open_reflex::VulkanPresentFeedback feedback;
    open_reflex::VulkanPresentFeedback::Dispatch api{};
    api.duration = durationQuery;
    api.google = googleQuery;
    VkSwapchainKHR chain = reinterpret_cast<VkSwapchainKHR>(static_cast<uintptr_t>(1));
    VkSwapchainKHR chain2 = reinterpret_cast<VkSwapchainKHR>(static_cast<uintptr_t>(2));
    VkPresentInfoKHR present{};
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.swapchainCount = 1;
    present.pSwapchains = &chain;

    // Unconfigured passthrough
    CHECK(!feedback.configure({}, chain, api, false, false));
    CHECK(feedback.present(inspectPresent, {}, present) == VK_NOT_READY);

    // GOOGLE configure + present + poll
    g_googleResult = VK_INCOMPLETE;
    CHECK(feedback.configure({}, chain, api, false, true));
    CHECK(feedback.active());
    CHECK(feedback.present(inspectPresent, {}, present) == VK_SUCCESS);
    CHECK(!present.pNext);
    CHECK(feedback.poll([] { return 1000000ull; }) == VK_INCOMPLETE);
    open_reflex::LatencyPacer pacer;
    CHECK(pacer.recordCompletedFrameTiming({100, 200, 300, 400}));
    CHECK(feedback.waitNs(pacer, {}, 1000000) == 14749923);

    // Null pSwapchains passthrough (must not dereference nullptr)
    VkPresentInfoKHR nullChainPresent{};
    nullChainPresent.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    nullChainPresent.swapchainCount = 1;
    nullChainPresent.pSwapchains = nullptr;
    g_lastPresentPNext = reinterpret_cast<const VkBaseInStructure*>(1);
    g_usePresentOverride = true;
    g_presentOverride = VK_SUCCESS;
    CHECK(feedback.present(inspectPresent, {}, nullChainPresent) == VK_SUCCESS);
    CHECK(g_lastPresentPNext == nullptr);
    g_usePresentOverride = false;

    // Multi-swapchain passthrough (swapchainCount == 2 and == 0)
    VkSwapchainKHR twoChains[2] = {chain, chain2};
    VkPresentInfoKHR multiPresent{};
    multiPresent.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    multiPresent.swapchainCount = 2;
    multiPresent.pSwapchains = twoChains;
    g_lastPresentPNext = reinterpret_cast<const VkBaseInStructure*>(1);
    g_usePresentOverride = true;
    g_presentOverride = VK_SUCCESS;
    CHECK(feedback.present(inspectPresent, {}, multiPresent) == VK_SUCCESS);
    CHECK(g_lastPresentPNext == nullptr);
    CHECK(g_lastPresentChainCount == 2);
    multiPresent.swapchainCount = 0;
    multiPresent.pSwapchains = nullptr;
    g_lastPresentPNext = reinterpret_cast<const VkBaseInStructure*>(1);
    CHECK(feedback.present(inspectPresent, {}, multiPresent) == VK_SUCCESS);
    CHECK(g_lastPresentPNext == nullptr);
    g_usePresentOverride = false;

    // pNext preservation: existing GOOGLE timing struct passes through untouched
    VkPresentTimeGOOGLE hostTime{99, 0};
    VkPresentTimesInfoGOOGLE hostGoogle{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, nullptr, 1, &hostTime};
    VkPresentInfoKHR withHostGoogle = present;
    withHostGoogle.pNext = &hostGoogle;
    g_usePresentOverride = true;
    g_presentOverride = VK_SUCCESS;
    CHECK(feedback.present(inspectPresent, {}, withHostGoogle) == VK_SUCCESS);
    CHECK(g_lastPresentPNext == reinterpret_cast<const VkBaseInStructure*>(&hostGoogle));

    // pNext preservation: existing EXT timing struct (sType 1000208003) passes through untouched
    VkBaseInStructure hostExt{static_cast<VkStructureType>(1000208003), nullptr};
    VkPresentInfoKHR withHostExt = present;
    withHostExt.pNext = &hostExt;
    CHECK(feedback.present(inspectPresent, {}, withHostExt) == VK_SUCCESS);
    CHECK(g_lastPresentPNext == &hostExt);

    // pNext preservation: unrelated struct stays chained behind attached timing struct
    VkBaseInStructure customNode{VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR, nullptr};
    VkPresentInfoKHR withCustom = present;
    withCustom.pNext = &customNode;
    CHECK(feedback.present(inspectPresent, {}, withCustom) == VK_SUCCESS);
    CHECK(g_lastPresentPNext != nullptr);
    CHECK(g_lastPresentPNext->sType == VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE);
    CHECK(g_lastPresentPNext->pNext == &customNode);
    g_usePresentOverride = false;

    // GOOGLE poll error (VK_ERROR_OUT_OF_DATE_KHR) disables feedback
    g_googleResult = VK_ERROR_OUT_OF_DATE_KHR;
    CHECK(feedback.poll([] { return 1000000ull; }) == VK_ERROR_OUT_OF_DATE_KHR);
    CHECK(!feedback.active());
    CHECK(feedback.poll([] { return 1000000ull; }) == VK_ERROR_EXTENSION_NOT_PRESENT);
    CHECK(feedback.waitNs(pacer, {}, 1000000) == 0);

    // GOOGLE present error (VK_ERROR_DEVICE_LOST) disables feedback
    g_googleResult = VK_SUCCESS;
    CHECK(feedback.configure({}, chain, api, false, true));
    g_usePresentOverride = true;
    g_presentOverride = VK_ERROR_DEVICE_LOST;
    CHECK(feedback.present(inspectPresent, {}, present) == VK_ERROR_DEVICE_LOST);
    CHECK(!feedback.active());
    g_usePresentOverride = false;

    // Display clock basic checks & out-of-order GOOGLE timestamps
    open_reflex::VulkanDisplayClock clock;
    VkPastPresentationTimingGOOGLE google{};
    google.actualPresentTime = 101;
    CHECK(!clock.record(google, 100));
    CHECK(clock.record(google, 134));
    CHECK(!clock.record(google, 134));
    CHECK(clock.nextRefreshNs(134, 10) == 141);
    CHECK(clock.nextRefreshNs(141, 10) == 151);
    CHECK(clock.nextRefreshNs(181, 10) == 0);
    CHECK(clock.nextRefreshNs(134, 0) == 0);
    clock.reset();
    CHECK(clock.nextRefreshNs(134, 10) == 0);
    auto now = [] { return 134ull; };
    CHECK(clock.pollGoogle(VK_NULL_HANDLE, VK_NULL_HANDLE, nullptr, now) == VK_ERROR_EXTENSION_NOT_PRESENT);
    g_googleResult = VK_INCOMPLETE;
    CHECK(clock.pollGoogle(VK_NULL_HANDLE, VK_NULL_HANDLE, googleQuery, now) == VK_INCOMPLETE);
    CHECK(clock.nextRefreshNs(134, 10) == 143); // accepted 123, rejected out-of-order 110
    clock.reset();

    // GOOGLE >16 report burst draining (26 reports across 2 batches) and out-of-order rejection
    g_googleBurstRemaining = 26;
    g_googleBurstCalls = 0;
    g_googleForceAlwaysIncomplete = false;
    CHECK(clock.pollGoogle(VK_NULL_HANDLE, VK_NULL_HANDLE, googleBurstQuery, [] { return 1040ull; }) == VK_SUCCESS);
    CHECK(g_googleBurstCalls == 2);
    CHECK(g_googleBurstRemaining == 0);
    // Max timestamp emitted was 1000 + 26 = 1026; age = 14, wait = 10 - 4 = 6
    CHECK(clock.nextRefreshNs(1040, 10) == 1046);
    clock.reset();

    // GOOGLE bounded loop when driver perpetually returns VK_INCOMPLETE
    g_googleBurstCalls = 0;
    g_googleForceAlwaysIncomplete = true;
    CHECK(clock.pollGoogle(VK_NULL_HANDLE, VK_NULL_HANDLE, googleBurstQuery, [] { return 5000ull; }) == VK_INCOMPLETE);
    CHECK(g_googleBurstCalls == open_reflex::VulkanDisplayClock::kMaxBatches);
    g_googleForceAlwaysIncomplete = false;
    clock.reset();

#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
    // reportComplete == VK_FALSE must be rejected
    VkPresentStageTimeEXT stages[] = {
        {VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT, 90},
        {VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT, 102}
    };
    VkPastPresentationTimingEXT ext{};
    ext.timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
    ext.timeDomainId = 7;
    ext.pPresentStages = stages;
    ext.presentStageCount = 2;
    ext.reportComplete = VK_FALSE;
    CHECK(!clock.record(ext, 7, 134));
    CHECK(clock.nextRefreshNs(134, 10) == 0);
    ext.reportComplete = VK_TRUE;
    CHECK(!clock.record(ext, 8, 134));
    CHECK(clock.record(ext, 7, 134));
    CHECK(clock.nextRefreshNs(134, 10) == 142);
    g_propCounter = 0;
    g_domCounter = 0;
    g_extResult = VK_SUCCESS;
    CHECK(clock.pollExt(VK_NULL_HANDLE, VK_NULL_HANDLE, extQuery, 7, now) == VK_SUCCESS);
    CHECK(clock.nextRefreshNs(134, 10) == 135);

    // EXT >16 report burst draining (26 reports across 2 batches) and bounded incomplete cap
    clock.reset();
    g_extBurstRemaining = 26;
    g_extBurstCalls = 0;
    g_extForceAlwaysIncomplete = false;
    uint32_t retired = 0;
    CHECK(clock.pollExt(VK_NULL_HANDLE, VK_NULL_HANDLE, extBurstQuery, 7,
                        [] { return 2040ull; }, nullptr, nullptr, &retired) == VK_SUCCESS);
    CHECK(g_extBurstCalls == 2);
    CHECK(retired == 26);
    CHECK(g_extBurstRemaining == 0);
    // Max timestamp emitted was 2000 + 25 = 2025; age = 15, wait = 10 - 5 = 5
    CHECK(clock.nextRefreshNs(2040, 10) == 2045);

    g_extBurstCalls = 0;
    g_extForceAlwaysIncomplete = true;
    retired = 0;
    CHECK(clock.pollExt(VK_NULL_HANDLE, VK_NULL_HANDLE, extBurstQuery, 7,
                        [] { return 5000ull; }, nullptr, nullptr, &retired) == VK_INCOMPLETE);
    CHECK(g_extBurstCalls == open_reflex::VulkanDisplayClock::kMaxBatches);
    CHECK(retired == open_reflex::VulkanDisplayClock::kBatchSize * open_reflex::VulkanDisplayClock::kMaxBatches);
    g_extForceAlwaysIncomplete = false;

    // requestTiming checks
    VkSwapchainCreateInfoKHR create{};
    VkPresentTimingSurfaceCapabilitiesEXT caps{};
    caps.presentTimingSupported = VK_TRUE;
    caps.presentStageQueries = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
    CHECK(!feedback.requestTiming(create, false, caps));
    CHECK(!create.flags);
    CHECK(feedback.requestTiming(create, true, caps));
    CHECK(create.flags & VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT);

    // EXT configure + present + poll + slot exhaustion
    api.ext = extQuery;
    api.allocate = extAllocateOk;
    api.domains = extDomainsMonotonic;
    api.properties = extPropsFixed;
    g_propCounter = 0;
    g_domCounter = 0;
    g_extResult = VK_SUCCESS;
    CHECK(feedback.configure({}, chain, api, true, true));
    CHECK(feedback.present(inspectPresent, {}, present) == VK_SUBOPTIMAL_KHR);
    CHECK(feedback.pendingCount() == 1);
    CHECK(feedback.poll([] { return 1000000ull; }) == VK_SUCCESS);
    CHECK(feedback.pendingCount() == 0);
    CHECK(feedback.waitNs(pacer, {}, 1000000) == 14749925);
    for (int i = 0; i < 16; ++i)
        CHECK(feedback.present(inspectPresent, {}, present) == VK_SUBOPTIMAL_KHR);
    CHECK(feedback.pendingCount() == 16);
    CHECK(feedback.present(inspectPresent, {}, present) == VK_NOT_READY);
    CHECK(feedback.pendingCount() == 16);
    CHECK(feedback.poll([] { return 1000000ull; }) == VK_SUCCESS);
    CHECK(feedback.present(inspectPresent, {}, present) == VK_SUBOPTIMAL_KHR);
    CHECK(feedback.pendingCount() == 16);

    // Counter change (propertiesCounter) resets clock, returns VK_SUBOPTIMAL_KHR, disables feedback & resets pending_
    g_propCounter = 1;
    CHECK(feedback.poll([] { return 1000000ull; }) == VK_SUBOPTIMAL_KHR);
    CHECK(!feedback.active());
    CHECK(feedback.pendingCount() == 0);
    CHECK(feedback.waitNs(pacer, {}, 1000000) == 0);

    // Counter change (domainsCounter) resets clock, returns VK_SUBOPTIMAL_KHR, disables feedback & resets pending_
    g_propCounter = 0;
    g_domCounter = 0;
    CHECK(feedback.configure({}, chain, api, true, true));
    CHECK(feedback.present(inspectPresent, {}, present) == VK_SUBOPTIMAL_KHR);
    CHECK(feedback.pendingCount() == 1);
    g_domCounter = 2;
    CHECK(feedback.poll([] { return 1000000ull; }) == VK_SUBOPTIMAL_KHR);
    CHECK(!feedback.active());
    CHECK(feedback.pendingCount() == 0);

    // EXT poll VK_ERROR_DEVICE_LOST disables feedback and resets pending_
    g_propCounter = 0;
    g_domCounter = 0;
    CHECK(feedback.configure({}, chain, api, true, true));
    CHECK(feedback.present(inspectPresent, {}, present) == VK_SUBOPTIMAL_KHR);
    CHECK(feedback.pendingCount() == 1);
    g_extResult = VK_ERROR_DEVICE_LOST;
    CHECK(feedback.poll([] { return 1000000ull; }) == VK_ERROR_DEVICE_LOST);
    CHECK(!feedback.active());
    CHECK(feedback.pendingCount() == 0);
    g_extResult = VK_SUCCESS;

    // EXT present VK_ERROR_OUT_OF_DATE_KHR disables feedback and resets pending_
    CHECK(feedback.configure({}, chain, api, true, true));
    CHECK(feedback.present(inspectPresent, {}, present) == VK_SUBOPTIMAL_KHR);
    CHECK(feedback.pendingCount() == 1);
    g_usePresentOverride = true;
    g_presentOverride = VK_ERROR_OUT_OF_DATE_KHR;
    CHECK(feedback.present(inspectPresent, {}, present) == VK_ERROR_OUT_OF_DATE_KHR);
    CHECK(!feedback.active());
    CHECK(feedback.pendingCount() == 0);
    g_usePresentOverride = false;

    // Unlocked beginPresent/completePresent ticket lifecycle
    CHECK(feedback.configure({}, chain, api, true, true));
    open_reflex::VulkanPresentFeedback::PresentTicket ticket{};
    CHECK(feedback.beginPresent(present, ticket));
    CHECK(ticket.attached && ticket.useExt && ticket.timeDomainId == 7);
    CHECK(feedback.pendingCount() == 1);
    feedback.completePresent(ticket, VK_ERROR_OUT_OF_DATE_KHR);
    CHECK(!feedback.active());
    CHECK(feedback.pendingCount() == 0);

    // VRR rejection MUST NOT fall through to GOOGLE
    g_durationCalls = 0;
    api.properties = extPropsVrr;
    CHECK(!feedback.configure({}, chain, api, true, true));
    CHECK(g_durationCalls == 0);
    CHECK(feedback.waitNs(pacer, {}, 1000000) == 0);

    // EXT queue allocation failure MUST NOT fall through to GOOGLE
    api.properties = extPropsFixed;
    api.allocate = extAllocateFail;
    g_durationCalls = 0;
    CHECK(!feedback.configure({}, chain, api, true, true));
    CHECK(g_durationCalls == 0);

    // Missing CLOCK_MONOTONIC falls through to GOOGLE only when host confirms fixed refresh
    api.allocate = extAllocateOk;
    api.domains = extDomainsNoMonotonic;
    g_durationCalls = 0;
    CHECK(!feedback.configure({}, chain, api, true, false));
    CHECK(g_durationCalls == 0);
    CHECK(feedback.configure({}, chain, api, true, true));
    CHECK(g_durationCalls == 1);
    CHECK(feedback.active());

#if defined(_WIN32) && defined(VK_KHR_calibrated_timestamps)
    // Windows QPC time domain support (overflow-free tick->ns conversion + frequency required)
    CHECK(open_reflex::VulkanDisplayClock::isSupportedTimeDomain(VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR));
    CHECK(open_reflex::VulkanDisplayClock::ticksToNs(10000000ull, 10000000ull) == 1000000000ull);
    CHECK(open_reflex::VulkanDisplayClock::ticksToNs(15ull, 10000000ull) == 1500ull);
    CHECK(open_reflex::VulkanDisplayClock::ticksToNs(10000000ull, 0ull) == 0ull);
    // High-frequency path (> UINT64_MAX / 1e9) exercises 128-bit remainder scaling
    const uint64_t highFreq = 20000000000ull;
    CHECK(open_reflex::VulkanDisplayClock::ticksToNs(highFreq + highFreq / 2, highFreq) == 1500000000ull);
    CHECK(open_reflex::VulkanDisplayClock::ticksToNs(highFreq - 1, highFreq) == 999999999ull);

    clock.reset();
    VkPresentStageTimeEXT qpcStages[] = {{VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT, 1000ull}};
    VkPastPresentationTimingEXT qpcReport{};
    qpcReport.reportComplete = VK_TRUE;
    qpcReport.timeDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
    qpcReport.timeDomainId = 11;
    qpcReport.presentStageCount = 1;
    qpcReport.pPresentStages = qpcStages;
    // Reject QPC without frequency
    CHECK(!clock.record(qpcReport, 11, 200000ull, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR, 0));
    // 1000 ticks at 10 MHz == 100000 ns
    CHECK(clock.record(qpcReport, 11, 200000ull, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR, 10000000ull));
    CHECK(clock.nextRefreshNs(100000ull, 10000ull) == 110000ull);

    api.domains = [](VkDevice, VkSwapchainKHR, VkSwapchainTimeDomainPropertiesEXT* info, uint64_t* counter) {
        info->timeDomainCount = 1;
        info->pTimeDomains[0] = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
        info->pTimeDomainIds[0] = 11;
        if (counter) *counter = 0;
        return VK_SUCCESS;
    };
    CHECK(!feedback.configure({}, chain, api, true, false, 0));
    CHECK(feedback.configure({}, chain, api, true, false, 10000000ull));
    CHECK(feedback.timeDomain() == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR);
#endif

    // VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT signed-delta mapping + recalibrate() fast/full paths
    clock.reset();
    VkPresentStageTimeEXT localStages[] = {{VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT, 950ull}};
    VkPastPresentationTimingEXT localReport{};
    localReport.reportComplete = VK_TRUE;
    localReport.timeDomain = VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
    localReport.timeDomainId = 13;
    localReport.presentStageCount = 1;
    localReport.pPresentStages = localStages;
    CHECK(!clock.record(localReport, 13, 5000ull, VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT, 0, false, 2000ull, 1000ull));
    // sample (950) < anchorLocal (1000) -> anchorHost (2000) - 50 = 1950
    CHECK(clock.record(localReport, 13, 5000ull, VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT, 0, true, 2000ull, 1000ull));
    CHECK(clock.lastSampleNs() == 1950ull);

    api.properties = [](VkDevice, VkSwapchainKHR, VkSwapchainTimingPropertiesEXT* props, uint64_t* counter) {
        props->refreshInterval = props->refreshDuration = 6944500;
        if (counter) *counter = g_propCounter;
        return VK_SUCCESS;
    };
    api.domains = extDomainsMonotonic;
    api.ext = extQuery;
    g_propCounter = 0;
    g_domCounter = 0;
    g_extResult = VK_SUCCESS;
    CHECK(feedback.configure({}, chain, api, true, false, 10000000ull));
    CHECK(feedback.present(inspectPresent, {}, present) == VK_SUBOPTIMAL_KHR);
    CHECK(feedback.pendingCount() == 1);
    // propertiesCounter-only bump: poll() records already-drained reports in the
    // batch, disables for callers that do not recalibrate, and recalibrate()
    // restores pending_ (minus retired=1 -> 0), preserves clock phase, and updates period_.
    g_propCounter = 1;
    const uint64_t acceptedBeforePropBump = feedback.acceptedReports();
    CHECK(feedback.poll([] { return 1000000ull; }) == VK_SUBOPTIMAL_KHR);
    CHECK(!feedback.active());
    CHECK(feedback.lastPropsChanged() && !feedback.lastDomainsChanged());
    CHECK(feedback.nextRefreshNs(1000000ull) == 0);
    // Regression test #3: batch report (timestamp 125) was NOT dropped on prop-only bump.
    CHECK(feedback.acceptedReports() == acceptedBeforePropBump + 1);
    CHECK(feedback.recalibrate());
    CHECK(feedback.active());
    CHECK(feedback.periodNs() == 6944500);
    // Regression test #4: clock phase (lastNs_ == 125) was preserved across fast-path recalibrate().
    CHECK(feedback.lastPresentNs() == 125);
    CHECK(feedback.nextRefreshNs(1000000ull) != 0);
    CHECK(feedback.nextRefreshNs(1000000ull) == 1000000ull + (6944500ull - (1000000ull - 125ull) % 6944500ull));

    // Full domain counter bump: resets clock phase, does not record stale-epoch reports,
    // and recalibrate() succeeds and preserves active state.
    g_domCounter = 1;
    const uint64_t acceptedBeforeDomBump = feedback.acceptedReports();
    CHECK(feedback.poll([] { return 1000000ull; }) == VK_SUBOPTIMAL_KHR);
    CHECK(!feedback.active());
    CHECK(feedback.lastDomainsChanged());
    CHECK(feedback.acceptedReports() == acceptedBeforeDomBump);
    CHECK(feedback.lastPresentNs() == 0);
    CHECK(feedback.recalibrate());
    CHECK(feedback.active());
    CHECK(feedback.lastPresentNs() == 0);
    CHECK(feedback.nextRefreshNs(1000000ull) == 0);

    // Direct pollExt regression test #3: multi-report batch (4 reports) on prop-only bump
    // records all valid reports instead of dropping them.
    clock.reset();
    g_propCounter = 2;
    g_domCounter = 1;
    bool propChanged = false;
    bool domChanged = false;
    uint32_t batchRetired = 0;
    uint64_t expectedProp = 1;
    uint64_t expectedDom = 1;
    auto multiReportPropBump = [](VkDevice, const VkPastPresentationTimingInfoEXT* info,
                                  VkPastPresentationTimingPropertiesEXT* out) -> VkResult {
        if (info->sType != VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT ||
            out->presentationTimingCount < 4) return VK_ERROR_UNKNOWN;
        out->timingPropertiesCounter = g_propCounter;
        out->timeDomainsCounter = g_domCounter;
        for (uint32_t i = 0; i < 4; ++i) {
            auto& r = out->pPresentationTimings[i];
            r.pPresentStages[0] = {VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT, 500 + i * 10};
            r.presentStageCount = 1;
            r.reportComplete = VK_TRUE;
            r.timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
            r.timeDomainId = 7;
        }
        out->presentationTimingCount = 4;
        return VK_SUCCESS;
    };
    const uint64_t clockAcceptedBefore = clock.acceptedCount();
    CHECK(clock.pollExt(VK_NULL_HANDLE, VK_NULL_HANDLE, multiReportPropBump, 7,
                        [] { return 1000ull; }, &expectedProp, &expectedDom, &batchRetired,
                        VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR, 0, false, 0, 0,
                        &propChanged, &domChanged) == VK_SUBOPTIMAL_KHR);
    CHECK(propChanged && !domChanged);
    CHECK(batchRetired == 4);
    CHECK(clock.acceptedCount() == clockAcceptedBefore + 4);
    CHECK(clock.lastSampleNs() == 530);
    CHECK(clock.nextRefreshNs(1000ull, 100ull) == 1030ull);
#endif
    return 0;
}
