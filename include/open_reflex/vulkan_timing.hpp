#pragma once

#include <vulkan/vulkan.h>
#include <algorithm>
#include <cstdint>
#include <limits>
#include "open_reflex/latency_pacer.hpp"

namespace open_reflex {

// Per swapchain, single consumer. Use with CLOCK_MONOTONIC nanoseconds by default,
// or QUERY_PERFORMANCE_COUNTER ticks on Windows when an explicit frequency is provided.
// Feed completed reports in presentation order. Reset on mode/domain changes.
class VulkanDisplayClock {
public:
    static constexpr uint32_t kBatchSize = 16;
    static constexpr uint32_t kMaxBatches = 4;

    void reset() { lastNs_ = 0; }
    void restoreLastSampleNs(uint64_t ns) { if (ns > lastNs_) lastNs_ = ns; }

    uint64_t acceptedCount() const { return accepted_; }
    uint64_t lastSampleNs() const { return lastNs_; }

    // Overflow-free conversion from ticks at `freq` Hz to nanoseconds.
    // Returns 0 if `freq` is 0 or the result cannot fit in uint64_t.
    static uint64_t ticksToNs(uint64_t ticks, uint64_t freq) noexcept
    {
        if (!freq) return 0;
        constexpr uint64_t kNsPerSec = 1000000000ull;
        const uint64_t whole = ticks / freq;
        const uint64_t rem = ticks % freq;
        if (whole > std::numeric_limits<uint64_t>::max() / kNsPerSec) return 0;
        const uint64_t wholeNs = whole * kNsPerSec;
        uint64_t fracNs = 0;
        if (rem <= std::numeric_limits<uint64_t>::max() / kNsPerSec) {
            fracNs = (rem * kNsPerSec) / freq;
        } else {
#if defined(__SIZEOF_INT128__)
            fracNs = static_cast<uint64_t>((static_cast<__uint128_t>(rem) * kNsPerSec) / freq);
#else
            const uint64_t aLo = rem & 0xffffffffull;
            const uint64_t aHi = rem >> 32;
            const uint64_t p0 = aLo * kNsPerSec;
            const uint64_t p1 = aHi * kNsPerSec + (p0 >> 32);
            const uint64_t lo = (p0 & 0xffffffffull) | (p1 << 32);
            const uint64_t hi = p1 >> 32;
            uint64_t q = 0;
            uint64_t r = hi;
            for (int bit = 63; bit >= 0; --bit) {
                const bool carry = (r >> 63) != 0;
                r = (r << 1) | ((lo >> bit) & 1ull);
                if (carry || r >= freq) {
                    r -= freq;
                    q |= (1ull << bit);
                }
            }
            fracNs = q;
#endif
        }
        if (fracNs > std::numeric_limits<uint64_t>::max() - wholeNs) return 0;
        return wholeNs + fracNs;
    }

#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
    static constexpr bool isSupportedTimeDomain(VkTimeDomainKHR domain) noexcept
    {
        if (domain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) return true;
        if (domain == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT) return true;
#if defined(_WIN32) && defined(VK_KHR_calibrated_timestamps)
        if (domain == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR) return true;
#endif
        return false;
    }

    static uint64_t timeDomainValueToNs(VkTimeDomainKHR domain, uint64_t value,
                                        uint64_t ticksPerSecond = 0) noexcept
    {
        if (domain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR ||
            domain == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT) return value;
#if defined(_WIN32) && defined(VK_KHR_calibrated_timestamps)
        if (domain == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR)
            return ticksToNs(value, ticksPerSecond);
#else
        (void)ticksPerSecond;
#endif
        return 0;
    }
#endif

    // Pass the function resolved on a device created with GOOGLE_display_timing.
    // Drains in bounded batches per call so stalls (>16 reports) clear without
    // spinning indefinitely if a driver always returns VK_INCOMPLETE.
    // The caller owns the timing queue and samples CLOCK_MONOTONIC after each query.
    template<class Now>
    VkResult pollGoogle(VkDevice device, VkSwapchainKHR swapchain,
                        PFN_vkGetPastPresentationTimingGOOGLE query, Now now)
    {
        if (!query) return VK_ERROR_EXTENSION_NOT_PRESENT;
        VkResult result = VK_SUCCESS;
        for (uint32_t batch = 0; batch < kMaxBatches; ++batch) {
            VkPastPresentationTimingGOOGLE reports[kBatchSize]{};
            uint32_t count = kBatchSize;
            result = query(device, swapchain, &count, reports);
            if (result != VK_SUCCESS && result != VK_INCOMPLETE) return result;
            const uint32_t clamped = std::min(count, kBatchSize);
            const uint64_t timestamp = now();
            for (uint32_t i = 0; i < clamped; ++i) record(reports[i], timestamp);
            if (result != VK_INCOMPLETE || clamped == 0) return result;
        }
        return result;
    }

    bool record(const VkPastPresentationTimingGOOGLE& report, uint64_t nowNs)
    {
        return accept(report.actualPresentTime, nowNs);
    }

#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
    // The host must enable presentTiming, allocate the swapchain timing queue
    // and request FIRST_PIXEL_OUT on each presentation it wants to measure.
    template<class Now>
    VkResult pollExt(VkDevice device, VkSwapchainKHR swapchain,
                     PFN_vkGetPastPresentationTimingEXT query, uint64_t domainId, Now now,
                     const uint64_t* propertiesCounter = nullptr, const uint64_t* domainsCounter = nullptr,
                     uint32_t* retired = nullptr,
                     VkTimeDomainKHR expectedDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR,
                     uint64_t ticksPerSecond = 0,
                     bool calibratedLocal = false,
                     uint64_t anchorHostNs = 0,
                     uint64_t anchorLocalNs = 0,
                     bool* propertiesChanged = nullptr,
                     bool* domainsChanged = nullptr)
    {
        if (retired) *retired = 0;
        if (propertiesChanged) *propertiesChanged = false;
        if (domainsChanged) *domainsChanged = false;
        if (!query) return VK_ERROR_EXTENSION_NOT_PRESENT;
        VkPastPresentationTimingInfoEXT info{};
        info.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT;
        info.swapchain = swapchain;
        VkResult result = VK_SUCCESS;
        for (uint32_t batch = 0; batch < kMaxBatches; ++batch) {
            VkPastPresentationTimingEXT reports[kBatchSize]{};
            VkPresentStageTimeEXT stages[kBatchSize][4]{};
            for (uint32_t i = 0; i < kBatchSize; ++i) {
                reports[i].sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT;
                reports[i].presentStageCount = 4;
                reports[i].pPresentStages = stages[i];
            }
            VkPastPresentationTimingPropertiesEXT output{};
            output.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT;
            output.presentationTimingCount = kBatchSize;
            output.pPresentationTimings = reports;
            result = query(device, &info, &output);
            if (result != VK_SUCCESS && result != VK_INCOMPLETE) return result;
            const uint32_t clamped = std::min(output.presentationTimingCount, kBatchSize);
            if (retired) *retired += clamped;
            const bool propDiff = propertiesCounter && *propertiesCounter != output.timingPropertiesCounter;
            const bool domDiff = domainsCounter && *domainsCounter != output.timeDomainsCounter;
            if (propDiff || domDiff) {
                if (propertiesChanged) *propertiesChanged = propDiff;
                if (domainsChanged) *domainsChanged = domDiff;
                if (!domDiff) {
                    // Time domain and calibration anchor are still valid on a
                    // properties-only counter bump (e.g. minor refresh estimate
                    // update). Record already-drained reports before returning.
                    const uint64_t timestamp = now();
                    for (uint32_t i = 0; i < clamped; ++i)
                        record(reports[i], domainId, timestamp, expectedDomain, ticksPerSecond,
                               calibratedLocal, anchorHostNs, anchorLocalNs);
                } else {
                    reset();
                }
                return VK_SUBOPTIMAL_KHR;
            }
            const uint64_t timestamp = now();
            for (uint32_t i = 0; i < clamped; ++i)
                record(reports[i], domainId, timestamp, expectedDomain, ticksPerSecond,
                       calibratedLocal, anchorHostNs, anchorLocalNs);
            if (result != VK_INCOMPLETE || clamped == 0) return result;
        }
        return result;
    }

    bool record(const VkPastPresentationTimingEXT& report, uint64_t domainId, uint64_t nowNs,
                VkTimeDomainKHR expectedDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR,
                uint64_t ticksPerSecond = 0,
                bool calibratedLocal = false,
                uint64_t anchorHostNs = 0,
                uint64_t anchorLocalNs = 0)
    {
        if (!report.reportComplete || !isSupportedTimeDomain(expectedDomain) ||
            report.timeDomain != expectedDomain || report.timeDomainId != domainId ||
            !report.pPresentStages) return false;
        for (uint32_t i = 0; i < report.presentStageCount; ++i) {
            const auto& sample = report.pPresentStages[i];
            if (sample.stage == VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT) {
                uint64_t sampleNs = 0;
                if (expectedDomain == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT) {
                    if (!calibratedLocal) return false;
                    // Map calibrated local stage ns into host clock ns without underflow.
                    if (sample.time >= anchorLocalNs) {
                        const uint64_t delta = sample.time - anchorLocalNs;
                        if (delta > std::numeric_limits<uint64_t>::max() - anchorHostNs) return false;
                        sampleNs = anchorHostNs + delta;
                    } else {
                        const uint64_t delta = anchorLocalNs - sample.time;
                        if (delta > anchorHostNs) return false;
                        sampleNs = anchorHostNs - delta;
                    }
                } else if (expectedDomain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) {
                    sampleNs = sample.time;
                } else {
                    sampleNs = timeDomainValueToNs(expectedDomain, sample.time, ticksPerSecond);
                }
                return accept(sampleNs, nowNs);
            }
        }
        return false;
    }
#endif

    // Reports can arrive several refreshes late. Project to a future slot
    // instead of passing an old timestamp to the CPU submission pacer.
    // Fixed refresh only. Zero means use the caller's normal fallback.
    uint64_t nextRefreshNs(uint64_t nowNs, uint64_t periodNs) const
    {
        if (!periodNs || !lastNs_ || nowNs < lastNs_) return 0;
        const uint64_t age = nowNs - lastNs_;
        if (age / periodNs >= 8) return 0;
        const uint64_t wait = periodNs - age % periodNs;
        if (wait > std::numeric_limits<uint64_t>::max() - nowNs) return 0;
        return nowNs + wait;
    }

private:
    bool accept(uint64_t ns, uint64_t nowNs)
    {
        if (ns <= lastNs_ || ns > nowNs) return false;
        lastNs_ = ns;
        ++accepted_;
        return true;
    }
    uint64_t lastNs_ = 0;
    uint64_t accepted_ = 0;
};

// For a host that owns the timing queue and presents one swapchain per call.
// Supply only functions for extensions actually enabled at device creation.
class VulkanPresentFeedback {
public:
    struct Dispatch {
        PFN_vkGetRefreshCycleDurationGOOGLE duration{};
        PFN_vkGetPastPresentationTimingGOOGLE google{};
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        PFN_vkSetSwapchainPresentTimingQueueSizeEXT allocate{};
        PFN_vkGetSwapchainTimingPropertiesEXT properties{};
        PFN_vkGetSwapchainTimeDomainPropertiesEXT domains{};
        PFN_vkGetPastPresentationTimingEXT ext{};
#if defined(VK_KHR_calibrated_timestamps)
        PFN_vkGetCalibratedTimestampsKHR calibrated{};
#endif
#endif
    };

    // Snapshot ticket for callers that must release locks across vkQueuePresentKHR.
    struct PresentTicket {
        uint64_t timeDomainId = 0;
        uint32_t presentId = 0;
        bool attached = false;
        bool useExt = false;
    };

    // Optional diagnostics populated by configure() for logging/troubleshooting.
    struct ConfigureDiag {
        VkResult propsResult = VK_SUCCESS;
        VkResult domainsResult = VK_SUCCESS;
        VkResult allocResult = VK_SUCCESS;
        VkResult calibrateResult = VK_SUCCESS;
        uint64_t refreshDuration = 0;
        uint64_t refreshInterval = 0;
        uint32_t domainCount = 0;
        int domains[4] = {-1, -1, -1, -1};
        int matchedDomain = -1;
        uint64_t calHostNs = 0;
        uint64_t calLocalNs = 0;
        uint64_t calMaxDevNs = 0;
        bool vrrRejected = false;
        bool usedFallbackGoogle = false;
    };

#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
    static bool requestTiming(VkSwapchainCreateInfoKHR& create, bool featureEnabled,
                              const VkPresentTimingSurfaceCapabilitiesEXT& caps)
    {
        if (!featureEnabled || !caps.presentTimingSupported ||
            !(caps.presentStageQueries & VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT))
            return false;
        create.flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT;
        return true;
    }
#endif

    // extRequested is the result of requestTiming for this exact swapchain.
    // GOOGLE does not report variable refresh, so require host confirmation.
    // Fall back from EXT to GOOGLE only on capability absence (no EXT request,
    // missing dispatch pointers, or no supported host time domain), never on
    // VRR rejection or EXT API errors.
    bool configure(VkDevice device, VkSwapchainKHR chain, const Dispatch& api,
                   bool extRequested, bool googleFixedRefresh,
                   uint64_t qpcFrequency = 0, ConfigureDiag* diag = nullptr)
    {
        *this = {};
        if (diag) *diag = {};
        device_ = device;
        chain_ = chain;
        api_ = api;
        bool allowGoogleFallback = true;
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        if (extRequested && api.allocate && api.properties && api.domains && api.ext) {
            allowGoogleFallback = false;
            VkSwapchainTimingPropertiesEXT props{};
            props.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT;
            const VkResult propsRes = api.properties(device, chain, &props, &propertiesCounter_);
            if (diag) {
                diag->propsResult = propsRes;
                diag->refreshDuration = props.refreshDuration;
                diag->refreshInterval = props.refreshInterval;
            }
            if (propsRes != VK_SUCCESS || !props.refreshDuration ||
                props.refreshInterval != props.refreshDuration) {
                if (diag && propsRes == VK_SUCCESS && props.refreshDuration &&
                    props.refreshInterval != props.refreshDuration)
                    diag->vrrRejected = true;
                return false;
            }
            VkTimeDomainKHR domains[16]{};
            uint64_t ids[16]{};
            VkSwapchainTimeDomainPropertiesEXT info{};
            info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT;
            info.timeDomainCount = 16;
            info.pTimeDomains = domains;
            info.pTimeDomainIds = ids;
            const VkResult domRes = api.domains(device, chain, &info, &domainsCounter_);
            if (diag) {
                diag->domainsResult = domRes;
                diag->domainCount = info.timeDomainCount;
            }
            if (domRes != VK_SUCCESS && domRes != VK_INCOMPLETE)
                return false;
            const uint32_t domainCount = std::min(info.timeDomainCount, uint32_t{16});
            if (diag) {
                for (uint32_t i = 0; i < domainCount && i < 4; ++i)
                    diag->domains[i] = static_cast<int>(domains[i]);
            }
            uint32_t matchIndex = domainCount;
            VkTimeDomainKHR matchedDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
            uint64_t matchedFreq = 0;
            bool needCalibrate = false;
            for (uint32_t i = 0; i < domainCount; ++i) {
                if (domains[i] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) {
                    matchIndex = i;
                    matchedDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
                    matchedFreq = 0;
                    needCalibrate = false;
                    break;
                }
#if defined(_WIN32) && defined(VK_KHR_calibrated_timestamps)
                if (domains[i] == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR &&
                    qpcFrequency != 0) {
                    matchIndex = i;
                    matchedDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
                    matchedFreq = qpcFrequency;
                    needCalibrate = false;
                    break;
                }
#endif
#if defined(VK_KHR_calibrated_timestamps)
                if (domains[i] == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT &&
                    api.calibrated && matchIndex == domainCount) {
#if defined(_WIN32)
                    if (qpcFrequency != 0) {
                        matchIndex = i;
                        matchedDomain = VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
                        matchedFreq = qpcFrequency;
                        needCalibrate = true;
                    }
#else
                    matchIndex = i;
                    matchedDomain = VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
                    matchedFreq = 0;
                    needCalibrate = true;
#endif
                }
#endif
            }
#if !(defined(_WIN32) && defined(VK_KHR_calibrated_timestamps))
            (void)qpcFrequency;
#endif
            if (matchIndex < domainCount) {
                if (diag) diag->matchedDomain = static_cast<int>(matchedDomain);
                bool calOk = !needCalibrate;
                uint64_t anchorHost = 0;
                uint64_t anchorLocal = 0;
#if defined(VK_KHR_calibrated_timestamps)
                if (needCalibrate && api.calibrated) {
                    const VkTimeDomainKHR hostDomain =
#if defined(_WIN32)
                        VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
#else
                        VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
#endif
                    VkSwapchainCalibratedTimestampInfoEXT swapCal{};
                    swapCal.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT;
                    swapCal.swapchain = chain;
                    swapCal.presentStage = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
                    swapCal.timeDomainId = ids[matchIndex];
                    VkCalibratedTimestampInfoKHR calInfos[2]{};
                    calInfos[0].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
                    calInfos[0].timeDomain = hostDomain;
                    calInfos[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
                    calInfos[1].pNext = &swapCal;
                    calInfos[1].timeDomain = VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
                    uint64_t timestamps[2]{};
                    uint64_t maxDev = 0;
                    const VkResult calRes = api.calibrated(device, 2, calInfos, timestamps, &maxDev);
                    if (diag) {
                        diag->calibrateResult = calRes;
                        diag->calMaxDevNs = maxDev;
                    }
                    if (calRes == VK_SUCCESS) {
                        anchorHost = hostDomain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR
                            ? timestamps[0]
                            : VulkanDisplayClock::timeDomainValueToNs(hostDomain, timestamps[0], qpcFrequency);
                        anchorLocal = timestamps[1];
                        if (diag) {
                            diag->calHostNs = anchorHost;
                            diag->calLocalNs = anchorLocal;
                        }
                        calOk = (anchorHost != 0);
                    }
                }
#endif
                if (calOk) {
                    const VkResult allocRes = api.allocate(device, chain, capacity_);
                    if (diag) diag->allocResult = allocRes;
                    if (allocRes != VK_SUCCESS)
                        return false;
                    period_ = props.refreshDuration;
                    domain_ = ids[matchIndex];
                    timeDomain_ = matchedDomain;
                    ticksPerSecond_ = matchedFreq;
                    calibratedLocal_ = needCalibrate;
                    anchorHostNs_ = anchorHost;
                    anchorLocalNs_ = anchorLocal;
                    useExt_ = true;
                    return true;
                }
            }
            // No supported host time domain exposed by EXT: fall through to GOOGLE.
            allowGoogleFallback = true;
        }
#else
        (void)extRequested;
        (void)qpcFrequency;
#endif
        if (!allowGoogleFallback) return false;
        VkRefreshCycleDurationGOOGLE duration{};
        if (googleFixedRefresh && api.duration && api.google &&
            api.duration(device, chain, &duration) == VK_SUCCESS) {
            period_ = duration.refreshDuration;
            if (diag && period_ != 0) diag->usedFallbackGoogle = true;
        }
        return period_ != 0;
    }

    // Re-queries timing properties, time domains, and calibration anchor after a
    // VK_SUBOPTIMAL_KHR counter change without reallocating the timing queue.
    // Returns false (and stays disabled) on VRR, API error, or missing domain.
    bool recalibrate(ConfigureDiag* diag = nullptr)
    {
        if (diag) *diag = {};
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        if (!useExt_ || !api_.properties || !api_.domains || !api_.ext) return false;
        const uint64_t prevDomainsCounter = domainsCounter_;
        VkSwapchainTimingPropertiesEXT props{};
        props.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT;
        const VkResult propsRes = api_.properties(device_, chain_, &props, &propertiesCounter_);
        if (diag) {
            diag->propsResult = propsRes;
            diag->refreshDuration = props.refreshDuration;
            diag->refreshInterval = props.refreshInterval;
        }
        if (propsRes != VK_SUCCESS || !props.refreshDuration ||
            props.refreshInterval != props.refreshDuration) {
            if (diag && propsRes == VK_SUCCESS && props.refreshDuration &&
                props.refreshInterval != props.refreshDuration)
                diag->vrrRejected = true;
            disable();
            return false;
        }
        // Fast path: only timingPropertiesCounter changed (e.g. driver ±1-3 us
        // refresh estimate update). Keep domain, calibration anchor, clock phase,
        // and pending count.
        if (!lastDomainsChanged_ && !domainsChangedPending_) {
            period_ = props.refreshDuration;
            pending_ = lastPending_;
            lastPending_ = 0;
            clock_.restoreLastSampleNs(savedLastNs_);
            savedLastNs_ = 0;
            return true;
        }
        VkTimeDomainKHR domains[16]{};
        uint64_t ids[16]{};
        VkSwapchainTimeDomainPropertiesEXT info{};
        info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT;
        info.timeDomainCount = 16;
        info.pTimeDomains = domains;
        info.pTimeDomainIds = ids;
        const VkResult domRes = api_.domains(device_, chain_, &info, &domainsCounter_);
        if (diag) {
            diag->domainsResult = domRes;
            diag->domainCount = info.timeDomainCount;
        }
        if (domRes != VK_SUCCESS && domRes != VK_INCOMPLETE) {
            disable();
            return false;
        }
        const uint32_t domainCount = std::min(info.timeDomainCount, uint32_t{16});
        if (diag) {
            for (uint32_t i = 0; i < domainCount && i < 4; ++i)
                diag->domains[i] = static_cast<int>(domains[i]);
        }
        uint32_t matchIndex = domainCount;
        VkTimeDomainKHR matchedDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
        bool needCalibrate = false;
        for (uint32_t i = 0; i < domainCount; ++i) {
            if (domains[i] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) {
                matchIndex = i;
                matchedDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
                needCalibrate = false;
                break;
            }
#if defined(_WIN32) && defined(VK_KHR_calibrated_timestamps)
            if (domains[i] == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR && ticksPerSecond_ != 0) {
                matchIndex = i;
                matchedDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
                needCalibrate = false;
                break;
            }
#endif
#if defined(VK_KHR_calibrated_timestamps)
            if (domains[i] == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT &&
                api_.calibrated && matchIndex == domainCount) {
#if defined(_WIN32)
                if (ticksPerSecond_ != 0) {
                    matchIndex = i;
                    matchedDomain = VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
                    needCalibrate = true;
                }
#else
                matchIndex = i;
                matchedDomain = VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
                needCalibrate = true;
#endif
            }
#endif
        }
        if (matchIndex >= domainCount) {
            disable();
            return false;
        }
        if (diag) diag->matchedDomain = static_cast<int>(matchedDomain);
        uint64_t anchorHost = 0, anchorLocal = 0;
#if defined(VK_KHR_calibrated_timestamps)
        if (needCalibrate && api_.calibrated) {
            const VkTimeDomainKHR hostDomain =
#if defined(_WIN32)
                VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
#else
                VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
#endif
            VkSwapchainCalibratedTimestampInfoEXT swapCal{};
            swapCal.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT;
            swapCal.swapchain = chain_;
            swapCal.presentStage = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
            swapCal.timeDomainId = ids[matchIndex];
            VkCalibratedTimestampInfoKHR calInfos[2]{};
            calInfos[0].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
            calInfos[0].timeDomain = hostDomain;
            calInfos[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
            calInfos[1].pNext = &swapCal;
            calInfos[1].timeDomain = VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
            uint64_t timestamps[2]{};
            uint64_t maxDev = 0;
            const VkResult calRes = api_.calibrated(device_, 2, calInfos, timestamps, &maxDev);
            if (diag) {
                diag->calibrateResult = calRes;
                diag->calMaxDevNs = maxDev;
            }
            if (calRes != VK_SUCCESS) {
                disable();
                return false;
            }
            anchorHost = hostDomain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR
                ? timestamps[0]
                : VulkanDisplayClock::timeDomainValueToNs(hostDomain, timestamps[0], ticksPerSecond_);
            anchorLocal = timestamps[1];
            if (diag) {
                diag->calHostNs = anchorHost;
                diag->calLocalNs = anchorLocal;
            }
            if (!anchorHost) {
                disable();
                return false;
            }
        }
#endif
        (void)prevDomainsCounter;
        clock_.reset();
        period_ = props.refreshDuration;
        domain_ = ids[matchIndex];
        timeDomain_ = matchedDomain;
        calibratedLocal_ = needCalibrate;
        anchorHostNs_ = anchorHost;
        anchorLocalNs_ = anchorLocal;
        pending_ = lastPending_;
        lastPending_ = 0;
        savedLastNs_ = 0;
        lastDomainsChanged_ = false;
        domainsChangedPending_ = false;
        return true;
#else
        return false;
#endif
    }

    // Reserves timing metadata under lock before calling vkQueuePresentKHR unlocked.
    // Returns true if `ticket` should be attached to the submitted VkPresentInfoKHR.
    bool beginPresent(const VkPresentInfoKHR& original, PresentTicket& ticket)
    {
        ticket = {};
        if (!period_ || original.swapchainCount != 1 || !original.pSwapchains ||
            original.pSwapchains[0] != chain_)
            return false;
        for (auto p = static_cast<const VkBaseInStructure*>(original.pNext); p; p = p->pNext) {
            if (p->sType == VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE ||
                static_cast<int>(p->sType) == 1000208003) // PRESENT_TIMINGS_INFO_EXT on older headers
                return false;
        }
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        if (useExt_) {
            if (pending_ >= capacity_) return false;
            ++pending_;
            ticket.timeDomainId = domain_;
            ticket.attached = true;
            ticket.useExt = true;
            return true;
        }
#endif
        ticket.presentId = ++id_;
        ticket.attached = true;
        ticket.useExt = false;
        return true;
    }

    // Records the result of a vkQueuePresentKHR call started with beginPresent.
    void completePresent(const PresentTicket& ticket, VkResult result)
    {
        if (!ticket.attached) return;
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
            disable();
    }

    VkResult present(PFN_vkQueuePresentKHR submit, VkQueue queue, const VkPresentInfoKHR& original)
    {
        PresentTicket ticket{};
        if (!beginPresent(original, ticket))
            return submit(queue, &original);
        auto copy = original;
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        if (ticket.useExt) {
            VkPresentTimingInfoEXT timing{};
            timing.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT;
            timing.timeDomainId = ticket.timeDomainId;
            timing.presentStageQueries = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
            VkPresentTimingsInfoEXT list{VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT,
                                         original.pNext, 1, &timing};
            copy.pNext = &list;
            const VkResult result = submit(queue, &copy);
            completePresent(ticket, result);
            return result;
        }
#endif
        VkPresentTimeGOOGLE timing{ticket.presentId, 0};
        VkPresentTimesInfoGOOGLE list{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE,
                                       original.pNext, 1, &timing};
        copy.pNext = &list;
        const VkResult result = submit(queue, &copy);
        completePresent(ticket, result);
        return result;
    }

    template<class Now>
    VkResult poll(Now now)
    {
        if (!period_) return VK_ERROR_EXTENSION_NOT_PRESENT;
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        if (useExt_) {
            uint32_t retired = 0;
            bool propChanged = false;
            bool domChanged = false;
            const auto result = clock_.pollExt(device_, chain_, api_.ext, domain_, now,
                                               &propertiesCounter_, &domainsCounter_, &retired,
                                               timeDomain_, ticksPerSecond_,
                                               calibratedLocal_, anchorHostNs_, anchorLocalNs_,
                                               &propChanged, &domChanged);
            retiredTotal_ += retired;
            pending_ = retired < pending_ ? pending_ - retired : 0;
            if (result == VK_SUBOPTIMAL_KHR) {
                lastPropsChanged_ = propChanged;
                lastDomainsChanged_ = domChanged;
                domainsChangedPending_ = domChanged;
                lastPending_ = pending_;
                savedLastNs_ = domChanged ? 0 : clock_.lastSampleNs();
                disable();
                return result;
            }
            if (result != VK_SUCCESS && result != VK_INCOMPLETE) disable();
            return result;
        }
#endif
        const auto result = clock_.pollGoogle(device_, chain_, api_.google, now);
        if (result != VK_SUCCESS && result != VK_INCOMPLETE) disable();
        return result;
    }

    bool active() const { return period_ != 0; }
    uint64_t periodNs() const { return period_; }
    uint64_t acceptedReports() const { return clock_.acceptedCount(); }
    uint64_t retiredReports() const { return retiredTotal_; }
    uint64_t lastPresentNs() const { return clock_.lastSampleNs(); }
    bool usesExt() const
    {
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        return useExt_;
#else
        return false;
#endif
    }
    bool lastPropsChanged() const
    {
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        return lastPropsChanged_;
#else
        return false;
#endif
    }
    bool lastDomainsChanged() const
    {
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        return lastDomainsChanged_;
#else
        return false;
#endif
    }
    uint64_t nextRefreshNs(uint64_t nowNs) const { return clock_.nextRefreshNs(nowNs, period_); }
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
    uint32_t pendingCount() const { return pending_; }
    VkTimeDomainKHR timeDomain() const { return timeDomain_; }
#endif

    uint64_t waitNs(const LatencyPacer& pacer, const LatencyPacer::QueueState& queue,
                    uint64_t nowNs) const
    {
        return pacer.computeSimulationWaitNs(nowNs, queue, clock_.nextRefreshNs(nowNs, period_));
    }

private:
    void disable()
    {
        period_ = 0;
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        pending_ = 0;
#endif
        clock_.reset();
    }

    VulkanDisplayClock clock_;
    Dispatch api_{};
    VkDevice device_{};
    VkSwapchainKHR chain_{};
    uint64_t period_{};
    uint64_t retiredTotal_{};
    uint32_t id_{};
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
    uint64_t domain_{}, propertiesCounter_{}, domainsCounter_{}, ticksPerSecond_{};
    uint64_t anchorHostNs_{}, anchorLocalNs_{}, savedLastNs_{};
    static constexpr uint32_t capacity_ = 16;
    uint32_t pending_{}, lastPending_{};
    VkTimeDomainKHR timeDomain_{VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR};
    bool useExt_{}, calibratedLocal_{};
    bool lastPropsChanged_{}, lastDomainsChanged_{}, domainsChangedPending_{};
#endif
};

} // namespace open_reflex
