#if defined(_WIN32)
#define NOMINMAX
#define VK_USE_PLATFORM_WIN32_KHR
#elif defined(__ANDROID__)
#define VK_USE_PLATFORM_ANDROID_KHR
#endif
#include <vkroots.h>
#include "open_reflex/vulkan_timing.hpp"
#ifdef _WIN32
#include "open_reflex/windows_deadline.hpp"
#endif
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {
using Feedback = open_reflex::VulkanPresentFeedback;

bool enabled(const char* name)
{
    const auto* value = std::getenv(name);
    return value && std::strcmp(value, "1") == 0;
}

double setting(const char* name, double max)
{
    const auto* text = std::getenv(name);
    if (!text) return 0;
    char* end{};
    const auto value = std::strtod(text, &end);
    return end && !*end && std::isfinite(value) && value > 0 && value <= max ? value : 0;
}

uint64_t qpcFreqHz()
{
#ifdef _WIN32
    static const uint64_t freq = [] {
        LARGE_INTEGER f{};
        return QueryPerformanceFrequency(&f) && f.QuadPart > 0
            ? static_cast<uint64_t>(f.QuadPart) : 0ull;
    }();
    return freq;
#else
    return 0;
#endif
}

uint64_t nowNs()
{
#ifdef _WIN32
    const uint64_t freq = qpcFreqHz();
    if (freq) {
        LARGE_INTEGER c{};
        if (QueryPerformanceCounter(&c) && c.QuadPart >= 0)
            return open_reflex::VulkanDisplayClock::ticksToNs(static_cast<uint64_t>(c.QuadPart), freq);
    }
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
#else
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000ull + t.tv_nsec;
#endif
}

struct Chain {
    std::mutex mutex;
    Feedback timing;
    open_reflex::LatencyPacer pacer;
    bool active{};
    uint64_t leadNs{};
    uint64_t periodNs{};
    uint64_t presents{};
    uint64_t acquires{};
    uint64_t nonblocking{};
    uint64_t firstPresent{}, lastPresent{};
    uint64_t warmStart{};
    uint64_t waits{};
    uint64_t waitAdjusts{};
    uint64_t retired{};
    uint64_t accepted{};
    uint64_t timingErrors{};
    uint64_t propUpdates{};
    uint64_t recalibrates{};
    VkResult lastPollResult = VK_SUCCESS;
    VkResult lastPresentResult = VK_SUCCESS;
    bool disabledByPoll{};
    bool disabledByPresent{};
};

struct Device {
    std::mutex mutex;
    std::unordered_map<VkSwapchainKHR, std::shared_ptr<Chain>> chains;
    bool ext{}, google{}, debug{};
    double fps{};
    uint64_t leadNs{};
    uint64_t qpcFreq{};
    PFN_vkQueuePresentKHR present{};
    Feedback::Dispatch api{};
};

std::shared_ptr<Chain> findChain(const vkroots::VkDeviceDispatch& d, VkSwapchainKHR key)
{
    if (!d.UserData.has()) return {};
    auto& device = d.UserData.cast<Device>();
    std::lock_guard guard(device.mutex);
    auto it = device.chains.find(key);
    return it == device.chains.end() ? nullptr : it->second;
}

bool hasName(const char* const* list, uint32_t count, const char* target)
{
    if (!list) return false;
    for (uint32_t i = 0; i < count; ++i)
        if (list[i] && !std::strcmp(list[i], target)) return true;
    return false;
}

struct InstanceHooks {
    static VkResult CreateInstance(PFN_vkCreateInstance next, const VkInstanceCreateInfo* info,
                                   const VkAllocationCallbacks* alloc, VkInstance* output)
    {
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        if (info && output && enabled("ENABLE_OPEN_REFLEX") && !enabled("DISABLE_OPEN_REFLEX") &&
            enabled("OPEN_REFLEX_FIXED_REFRESH") &&
            !hasName(info->ppEnabledExtensionNames, info->enabledExtensionCount,
                     VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
            auto local = *info;
            std::vector<const char*> names;
            if (info->enabledExtensionCount && info->ppEnabledExtensionNames)
                names.assign(info->ppEnabledExtensionNames,
                             info->ppEnabledExtensionNames + info->enabledExtensionCount);
            names.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
            local.enabledExtensionCount = static_cast<uint32_t>(names.size());
            local.ppEnabledExtensionNames = names.data();
            const VkResult r = next(&local, alloc, output);
            if (r == VK_SUCCESS) return r;
        }
#endif
        return next(info, alloc, output);
    }

    static VkResult CreateDevice(const vkroots::VkPhysicalDeviceDispatch& physical, VkPhysicalDevice gpu,
                                 const VkDeviceCreateInfo* info, const VkAllocationCallbacks* alloc,
                                 VkDevice* output)
    {
        if (!info || !output || !enabled("ENABLE_OPEN_REFLEX") || enabled("DISABLE_OPEN_REFLEX"))
            return physical.CreateDevice(gpu, info, alloc, output);
        const auto has = [&](const char* name) {
            return hasName(info->ppEnabledExtensionNames, info->enabledExtensionCount, name);
        };
        if (!has(VK_KHR_SWAPCHAIN_EXTENSION_NAME)) return physical.CreateDevice(gpu, info, alloc, output);
        auto local = *info;
        std::vector<const char*> names;
        bool ext = false, google = false, injected = false;
        const uint64_t qpcFreq = qpcFreqHz();
        const bool debug = enabled("OPEN_REFLEX_LOG");
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        VkPhysicalDevicePresentTimingFeaturesEXT injectPt{};
        injectPt.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT;
        VkPhysicalDevicePresentId2FeaturesKHR injectPid2{};
        injectPid2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR;
#endif
        // Reserve timing reports only by explicit agreement. Never drain
        // a host application's own GOOGLE queue.
        // GOOGLE_display_timing does not report VRR (refreshInterval != refreshDuration),
        // so on Android/Linux it is strictly gated behind OPEN_REFLEX_FIXED_REFRESH=1.
        const bool fixedRefreshOptIn = enabled("OPEN_REFLEX_FIXED_REFRESH");
        if (fixedRefreshOptIn && !has(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) {
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
            bool hostHasPtStruct = false;
            bool hostHasPid2Struct = false;
            bool hostPid2Enabled = false;
            for (auto p = static_cast<const VkBaseInStructure*>(info->pNext); p; p = p->pNext) {
                if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT) {
                    hostHasPtStruct = true;
                    ext = reinterpret_cast<const VkPhysicalDevicePresentTimingFeaturesEXT*>(p)->presentTiming != VK_FALSE;
                } else if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR) {
                    hostHasPid2Struct = true;
                    hostPid2Enabled = reinterpret_cast<const VkPhysicalDevicePresentId2FeaturesKHR*>(p)->presentId2 != VK_FALSE;
                }
            }
#ifdef _WIN32
            const bool hostClockReady = (qpcFreq != 0);
#else
            const bool hostClockReady = true;
#endif
            if (!has(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) ||
                !has(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) ||
                !has(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) ||
                !hostPid2Enabled ||
                !hostClockReady) {
                ext = false;
            }
            if (!ext && !hostHasPtStruct && hostClockReady) {
                const auto* instance = physical.pInstanceDispatch;
                const bool haveSurfCaps2 = instance &&
                    instance->GetInstanceProcAddr(instance->Instance,
                        "vkGetPhysicalDeviceSurfaceCapabilities2KHR") != nullptr;
                const auto getFeatures2 = instance ? reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
                    instance->GetInstanceProcAddr(instance->Instance, "vkGetPhysicalDeviceFeatures2")
                        ? instance->GetInstanceProcAddr(instance->Instance, "vkGetPhysicalDeviceFeatures2")
                        : instance->GetInstanceProcAddr(instance->Instance, "vkGetPhysicalDeviceFeatures2KHR"))
                    : nullptr;
                bool advExt = false, advCal = false, advPid2 = false;
                uint32_t count = 0;
                if (haveSurfCaps2 && getFeatures2 &&
                    physical.EnumerateDeviceExtensionProperties(gpu, nullptr, &count, nullptr) == VK_SUCCESS && count) {
                    std::vector<VkExtensionProperties> props(count);
                    if (physical.EnumerateDeviceExtensionProperties(gpu, nullptr, &count, props.data()) == VK_SUCCESS) {
                        for (uint32_t i = 0; i < count; ++i) {
                            if (!std::strcmp(props[i].extensionName, VK_EXT_PRESENT_TIMING_EXTENSION_NAME)) advExt = true;
                            else if (!std::strcmp(props[i].extensionName, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) advCal = true;
                            else if (!std::strcmp(props[i].extensionName, VK_KHR_PRESENT_ID_2_EXTENSION_NAME)) advPid2 = true;
                        }
                    }
                }
                if (advExt && advCal && advPid2 && (!hostHasPid2Struct || hostPid2Enabled)) {
                    VkPhysicalDevicePresentTimingFeaturesEXT supPt{};
                    supPt.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT;
                    VkPhysicalDevicePresentId2FeaturesKHR supPid2{};
                    supPid2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR;
                    supPt.pNext = &supPid2;
                    VkPhysicalDeviceFeatures2 f2{};
                    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                    f2.pNext = &supPt;
                    getFeatures2(gpu, &f2);
                    if (supPt.presentTiming && supPid2.presentId2) {
                        if (info->enabledExtensionCount && info->ppEnabledExtensionNames)
                            names.assign(info->ppEnabledExtensionNames,
                                         info->ppEnabledExtensionNames + info->enabledExtensionCount);
                        auto pushMissing = [&](const char* name) {
                            if (!hasName(names.data(), static_cast<uint32_t>(names.size()), name))
                                names.push_back(name);
                        };
                        pushMissing(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
                        pushMissing(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
                        pushMissing(VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
                        local.ppEnabledExtensionNames = names.data();
                        local.enabledExtensionCount = static_cast<uint32_t>(names.size());
                        injectPt.presentTiming = VK_TRUE;
                        injectPt.pNext = const_cast<void*>(local.pNext);
                        local.pNext = &injectPt;
                        if (!hostHasPid2Struct) {
                            injectPid2.presentId2 = VK_TRUE;
                            injectPid2.pNext = const_cast<void*>(local.pNext);
                            local.pNext = &injectPid2;
                        }
                        ext = true;
                        injected = true;
                    }
                }
            }
#endif
#ifndef _WIN32
            if (!ext && fixedRefreshOptIn) {
                uint32_t count = 0;
                if (physical.EnumerateDeviceExtensionProperties(gpu, nullptr, &count, nullptr) == VK_SUCCESS && count) {
                    std::vector<VkExtensionProperties> props(count);
                    if (physical.EnumerateDeviceExtensionProperties(gpu, nullptr, &count, props.data()) == VK_SUCCESS) {
                        for (uint32_t i = 0; i < count; ++i)
                            if (!std::strcmp(props[i].extensionName, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) {
                                google = true;
                                break;
                            }
                    }
                }
                if (google) {
                    if (info->enabledExtensionCount && info->ppEnabledExtensionNames)
                        names.assign(info->ppEnabledExtensionNames,
                                     info->ppEnabledExtensionNames + info->enabledExtensionCount);
                    names.push_back(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
                    local.ppEnabledExtensionNames = names.data();
                    local.enabledExtensionCount = static_cast<uint32_t>(names.size());
                    injected = true;
                }
            }
#endif
        }
        VkResult result = physical.CreateDevice(gpu, &local, alloc, output);
        if (result != VK_SUCCESS && injected) {
            if (debug) std::fprintf(stderr, "[open-reflex] CreateDevice with timing extensions failed (%d); retrying unmodified\n", int(result));
            ext = false;
            google = false;
            result = physical.CreateDevice(gpu, info, alloc, output);
        }
        if (result != VK_SUCCESS || !*output) return result;
        auto* d = vkroots::LookupDispatch(*output);
        if (!d) return result;
        d->UserData.emplace<Device>();
        auto& state = d->UserData.cast<Device>();
        state.debug = debug;
        state.fps = setting("OPEN_REFLEX_FPS", 1000);
        if (state.fps < 1) state.fps = 0;
        state.leadNs = static_cast<uint64_t>(setting("OPEN_REFLEX_LEAD_MS", 100) * 1e6);
        state.qpcFreq = qpcFreq;
        state.ext = ext;
        state.google = google;
        auto load = [&](auto& function, const char* name) {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(
                d->GetDeviceProcAddr(*output, name));
        };
        load(state.present, "vkQueuePresentKHR");
        if (google) {
            load(state.api.duration, "vkGetRefreshCycleDurationGOOGLE");
            load(state.api.google, "vkGetPastPresentationTimingGOOGLE");
        }
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        if (ext) {
            load(state.api.allocate, "vkSetSwapchainPresentTimingQueueSizeEXT");
            load(state.api.domains, "vkGetSwapchainTimeDomainPropertiesEXT");
            load(state.api.properties, "vkGetSwapchainTimingPropertiesEXT");
            load(state.api.ext, "vkGetPastPresentationTimingEXT");
#if defined(VK_KHR_calibrated_timestamps)
            load(state.api.calibrated, "vkGetCalibratedTimestampsKHR");
#endif
        }
#endif
        if (state.debug) std::fprintf(stderr, "[open-reflex] device fps=%.3f ext=%d google=%d qpcFreq=%llu leadMs=%.2f\n",
                                      state.fps, int(ext), int(google),
                                      static_cast<unsigned long long>(qpcFreq), state.leadNs / 1e6);
        return result;
    }
};

void logChainStats(const Chain& chain, const char* prefix)
{
    const auto elapsed = chain.lastPresent >= chain.firstPresent
        ? chain.lastPresent - chain.firstPresent : 0;
    const double fps = (elapsed && chain.presents > 1)
        ? (chain.presents - 1) * 1e9 / elapsed : 0;
    const double steady = chain.presents > 60 && chain.lastPresent > chain.warmStart
        ? (chain.presents - 60) * 1e9 / (chain.lastPresent - chain.warmStart) : 0;
    std::fprintf(stderr,
        "[open-reflex] %spresents=%llu acquires=%llu nonblocking=%llu waits=%llu waitAdjusts=%llu retired=%llu accepted=%llu propUpdates=%llu recalibrates=%llu timingErrors=%llu lastPollRes=%d byPoll=%d lastPresentRes=%d byPresent=%d periodNs=%llu fps=%.2f after60=%.2f\n",
        prefix,
        static_cast<unsigned long long>(chain.presents), static_cast<unsigned long long>(chain.acquires),
        static_cast<unsigned long long>(chain.nonblocking), static_cast<unsigned long long>(chain.waits),
        static_cast<unsigned long long>(chain.waitAdjusts),
        static_cast<unsigned long long>(chain.retired), static_cast<unsigned long long>(chain.accepted),
        static_cast<unsigned long long>(chain.propUpdates), static_cast<unsigned long long>(chain.recalibrates),
        static_cast<unsigned long long>(chain.timingErrors),
        int(chain.lastPollResult), int(chain.disabledByPoll),
        int(chain.lastPresentResult), int(chain.disabledByPresent),
        static_cast<unsigned long long>(chain.periodNs),
        fps, steady);
}

struct Hooks {
    static void DestroyDevice(const vkroots::VkDeviceDispatch& d, VkDevice device,
                              const VkAllocationCallbacks* alloc)
    {
        if (d.UserData.has()) {
            auto& state = d.UserData.cast<Device>();
            std::unordered_map<VkSwapchainKHR, std::shared_ptr<Chain>> leftover;
            {
                std::lock_guard guard(state.mutex);
                leftover.swap(state.chains);
            }
            if (state.debug) {
                for (const auto& [handle, chain] : leftover) {
                    (void)handle;
                    if (!chain) continue;
                    std::lock_guard chainLock(chain->mutex);
                    logChainStats(*chain, "leaked swapchain at DestroyDevice: ");
                }
            }
        }
        d.DestroyDevice(device, alloc);
    }

    static VkResult CreateSwapchainKHR(const vkroots::VkDeviceDispatch& d, VkDevice device,
                                       const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* alloc,
                                       VkSwapchainKHR* output)
    {
        if (!d.UserData.has() || !info || !output) return d.CreateSwapchainKHR(device, info, alloc, output);
        auto& state = d.UserData.cast<Device>();
        auto local = *info;
        bool request = false;
        const bool hostTiming = (local.flags & VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT) != 0;
        if (state.ext && !hostTiming) {
            const auto* instance = d.pPhysicalDeviceDispatch->pInstanceDispatch;
            const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR>(
                instance->GetInstanceProcAddr(instance->Instance, "vkGetPhysicalDeviceSurfaceCapabilities2KHR"));
            VkPhysicalDeviceSurfaceInfo2KHR surface{};
            surface.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
            surface.surface = info->surface;
            VkPresentTimingSurfaceCapabilitiesEXT timing{};
            timing.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT;
            VkSurfaceCapabilities2KHR caps{};
            caps.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
            caps.pNext = &timing;
            if (query && query(d.PhysicalDevice, &surface, &caps) == VK_SUCCESS)
                request = Feedback::requestTiming(local, true, timing);
        }
        const auto result = d.CreateSwapchainKHR(device, &local, alloc, output);
        if (result != VK_SUCCESS || !*output) return result;
        auto chain = std::make_shared<Chain>();
        chain->pacer.configure({state.fps, 4});
        chain->leadNs = state.leadNs;
        Feedback::ConfigureDiag diag{};
        chain->active = !hostTiming && state.present &&
            chain->timing.configure(device, *output, state.api, request, state.google,
                                    state.qpcFreq, &diag);
        chain->periodNs = chain->timing.periodNs();
        if (state.debug) {
            std::fprintf(stderr,
                "[open-reflex] swapchain timing=%d ext=%d request=%d periodNs=%llu domain=%d domains=[%d,%d,%d,%d] propsRes=%d refreshDur=%llu refreshInt=%llu vrrRejected=%d domainsRes=%d domainCount=%u calRes=%d calHostNs=%llu calLocalNs=%llu calMaxDev=%llu allocRes=%d fallbackGoogle=%d\n",
                int(chain->active), int(chain->timing.usesExt()), int(request),
                static_cast<unsigned long long>(chain->periodNs), diag.matchedDomain,
                diag.domains[0], diag.domains[1], diag.domains[2], diag.domains[3],
                int(diag.propsResult),
                static_cast<unsigned long long>(diag.refreshDuration),
                static_cast<unsigned long long>(diag.refreshInterval),
                int(diag.vrrRejected), int(diag.domainsResult), diag.domainCount,
                int(diag.calibrateResult),
                static_cast<unsigned long long>(diag.calHostNs),
                static_cast<unsigned long long>(diag.calLocalNs),
                static_cast<unsigned long long>(diag.calMaxDevNs),
                int(diag.allocResult), int(diag.usedFallbackGoogle));
        }
        std::lock_guard guard(state.mutex);
        state.chains[*output] = chain;
        return result;
    }

    static void DestroySwapchainKHR(const vkroots::VkDeviceDispatch& d, VkDevice device,
                                    VkSwapchainKHR handle, const VkAllocationCallbacks* alloc)
    {
        if (d.UserData.has()) {
            auto& state = d.UserData.cast<Device>();
            std::shared_ptr<Chain> chain;
            {
                std::lock_guard guard(state.mutex);
                auto it = state.chains.find(handle);
                if (it != state.chains.end()) {
                    chain = std::move(it->second);
                    state.chains.erase(it);
                }
            }
            if (chain && state.debug) {
                std::lock_guard chainLock(chain->mutex);
                logChainStats(*chain, "");
            }
        }
        d.DestroySwapchainKHR(device, handle, alloc);
    }

    static VkResult QueuePresentKHR(const vkroots::VkQueueDispatch& q, VkQueue queue, const VkPresentInfoKHR* info)
    {
        if (!info || info->swapchainCount != 1 || !info->pSwapchains)
            return q.QueuePresentKHR(queue, info);
        const auto& d = *q.pDeviceDispatch;
        auto chain = findChain(d, info->pSwapchains[0]);
        if (!chain) return q.QueuePresentKHR(queue, info);
        Feedback::PresentTicket ticket{};
        PFN_vkQueuePresentKHR presentFn = nullptr;
        {
            std::lock_guard lock(chain->mutex);
            chain->lastPresent = nowNs();
            if (++chain->presents == 1) chain->firstPresent = chain->lastPresent;
            if (chain->presents == 60) chain->warmStart = chain->lastPresent;
            if (chain->active && d.UserData.has()) {
                presentFn = d.UserData.cast<Device>().present;
                if (presentFn) chain->timing.beginPresent(*info, ticket);
            }
        }
        if (!presentFn || !ticket.attached)
            return q.QueuePresentKHR(queue, info);
        auto copy = *info;
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
        VkPresentTimingInfoEXT extTiming{};
        VkPresentTimingsInfoEXT extList{};
#endif
        VkPresentTimeGOOGLE googleTiming{};
        VkPresentTimesInfoGOOGLE googleList{};
        if (ticket.useExt) {
#if defined(VK_EXT_present_timing) && VK_EXT_PRESENT_TIMING_SPEC_VERSION >= 3
            extTiming.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT;
            extTiming.timeDomainId = ticket.timeDomainId;
            extTiming.presentStageQueries = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
            extList = {VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT, info->pNext, 1, &extTiming};
            copy.pNext = &extList;
#endif
        } else {
            googleTiming = {ticket.presentId, 0};
            googleList = {VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, info->pNext, 1, &googleTiming};
            copy.pNext = &googleList;
        }
        const VkResult result = presentFn(queue, &copy);
        {
            std::lock_guard lock(chain->mutex);
            chain->timing.completePresent(ticket, result);
            if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
                chain->lastPresentResult = result;
                chain->disabledByPresent = true;
                chain->active = false;
            }
        }
        return result;
    }

    static uint64_t beforeAcquire(const vkroots::VkDeviceDispatch& d, VkSwapchainKHR handle, uint64_t timeout)
    {
        auto chain = findChain(d, handle);
        if (!chain) return timeout;
        const auto begin = nowNs();
        uint64_t deadline = 0;
        {
            std::lock_guard lock(chain->mutex);
            ++chain->acquires;
            if (!timeout) {
                ++chain->nonblocking;
                return 0;
            }
            if (chain->active) {
                const auto result = chain->timing.poll(nowNs);
                chain->retired = chain->timing.retiredReports();
                chain->accepted = chain->timing.acceptedReports();
                if (result == VK_SUBOPTIMAL_KHR) {
                    const bool domChanged = chain->timing.lastDomainsChanged();
                    if (!domChanged || chain->recalibrates < 16) {
                        Feedback::ConfigureDiag diag{};
                        if (chain->timing.recalibrate(&diag)) {
                            if (domChanged) ++chain->recalibrates;
                            else ++chain->propUpdates;
                            chain->periodNs = chain->timing.periodNs();
                        } else {
                            chain->lastPollResult = result;
                            chain->disabledByPoll = true;
                            ++chain->timingErrors;
                            chain->active = false;
                        }
                    } else {
                        chain->lastPollResult = result;
                        chain->disabledByPoll = true;
                        ++chain->timingErrors;
                        chain->active = false;
                    }
                } else if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
                    chain->lastPollResult = result;
                    chain->disabledByPoll = true;
                    ++chain->timingErrors;
                    chain->active = false;
                }
            }
            const auto now = nowNs();
            const auto baseDelay = chain->pacer.computeWaitNs(now);
            auto delay = baseDelay;
            if (chain->active && chain->leadNs) {
                const auto next = chain->timing.nextRefreshNs(now);
                if (next > now && next - now > chain->leadNs) {
                    const auto phaseDelay = next - now - chain->leadNs;
                    if (phaseDelay > delay) {
                        delay = phaseDelay;
                        ++chain->waitAdjusts;
                    }
                }
            }
            const uint64_t elapsed = now > begin ? now - begin : 0;
            const uint64_t remaining = timeout == UINT64_MAX
                ? UINT64_MAX
                : (timeout > elapsed ? timeout - elapsed : 0);
            if (delay && delay < remaining && delay <= UINT64_MAX - now) {
                ++chain->waits;
                deadline = now + delay;
            }
        }
        if (deadline) {
#ifdef _WIN32
            thread_local open_reflex::WindowsDeadline timer;
            timer.waitUntil(deadline, nowNs, 500000);
#else
            const auto now = nowNs();
            if (deadline > now) std::this_thread::sleep_for(std::chrono::nanoseconds(deadline - now));
#endif
        }
        std::lock_guard lock(chain->mutex);
        const auto end = nowNs();
        if (timeout == UINT64_MAX) return timeout;
        const uint64_t totalElapsed = end > begin ? end - begin : 0;
        return timeout > totalElapsed ? timeout - totalElapsed : 0;
    }

    static void afterAcquire(const vkroots::VkDeviceDispatch& d, VkSwapchainKHR handle, VkResult result)
    {
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) return;
        auto chain = findChain(d, handle);
        if (!chain) return;
        std::lock_guard lock(chain->mutex);
        chain->pacer.recordFrame(nowNs());
    }

    static VkResult AcquireNextImageKHR(const vkroots::VkDeviceDispatch& d, VkDevice device,
        VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* index)
    {
        timeout = beforeAcquire(d, swapchain, timeout);
        const VkResult result = d.AcquireNextImageKHR(device, swapchain, timeout, sem, fence, index);
        afterAcquire(d, swapchain, result);
        return result;
    }

    static VkResult AcquireNextImage2KHR(const vkroots::VkDeviceDispatch& d, VkDevice device,
                                        const VkAcquireNextImageInfoKHR* info, uint32_t* index)
    {
        if (!info) return d.AcquireNextImage2KHR(device, info, index);
        auto copy = *info;
        copy.timeout = beforeAcquire(d, info->swapchain, info->timeout);
        const VkResult result = d.AcquireNextImage2KHR(device, &copy, index);
        afterAcquire(d, info->swapchain, result);
        return result;
    }
};
} // namespace

#ifdef _MSC_VER
extern "C" VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* version)
{
    return vkroots::NegotiateLoaderLayerInterfaceVersion<InstanceHooks, Hooks>(version);
}
#else
VKROOTS_DEFINE_LAYER_INTERFACES(InstanceHooks, Hooks)
#endif

#if defined(__ANDROID__)
// Android discovers layers via exported enumeration functions instead of
// desktop JSON manifests. It also resolves the two proc-address exports.
VK_LAYER_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(
    uint32_t* count, VkLayerProperties* properties)
{
    if (!count) return VK_ERROR_INITIALIZATION_FAILED;
    if (!properties) { *count = 1; return VK_SUCCESS; }
    if (!*count) return VK_INCOMPLETE;
    properties[0] = {"VK_LAYER_OPEN_REFLEX", VK_API_VERSION_1_4, 1,
                     "Open Reflex presentation feedback and acquire pacing"};
    *count = 1;
    return VK_SUCCESS;
}

VK_LAYER_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceLayerProperties(
    VkPhysicalDevice, uint32_t* count, VkLayerProperties* properties)
{
    return vkEnumerateInstanceLayerProperties(count, properties);
}

VK_LAYER_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(
    const char* name, uint32_t* count, VkExtensionProperties*)
{
    if (!name || std::strcmp(name, "VK_LAYER_OPEN_REFLEX")) return VK_ERROR_LAYER_NOT_PRESENT;
    if (!count) return VK_ERROR_INITIALIZATION_FAILED;
    *count = 0;
    return VK_SUCCESS;
}

VK_LAYER_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice, const char* name, uint32_t* count, VkExtensionProperties* properties)
{
    return vkEnumerateInstanceExtensionProperties(name, count, properties);
}

VK_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(
    VkInstance instance, const char* name)
{
    return vkroots::GetInstanceProcAddr<InstanceHooks, Hooks>(instance, name);
}

VK_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(
    VkDevice device, const char* name)
{
    return vkroots::GetDeviceProcAddr<InstanceHooks, Hooks>(device, name);
}
#endif
