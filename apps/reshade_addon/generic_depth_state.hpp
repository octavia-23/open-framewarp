#pragma once

#include <dxgiformat.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>

namespace framewarp::depth {

enum class Polarity : uint8_t {
    Unknown = 0,
    StandardZ = 1,
    ReverseZ = 2,
    Ambiguous = 3,
};

inline DXGI_FORMAT typelessFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32G8X24_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

inline DXGI_FORMAT srvFormat(DXGI_FORMAT fmt)
{
    switch (typelessFormat(fmt)) {
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

inline bool hasStencilPlane(DXGI_FORMAT fmt)
{
    const DXGI_FORMAT t = typelessFormat(fmt);
    return t == DXGI_FORMAT_R24G8_TYPELESS || t == DXGI_FORMAT_R32G8X24_TYPELESS;
}

inline bool isUsableDepthParams(uint32_t dimension, uint64_t width, uint32_t height,
                                uint16_t depthOrArraySize, uint16_t mipLevels,
                                uint32_t sampleCount, bool allowDepthStencil,
                                DXGI_FORMAT format)
{
    // dimension == 3 is D3D12_RESOURCE_DIMENSION_TEXTURE2D
    return dimension == 3 &&
           width >= 64 && height >= 64 &&
           depthOrArraySize == 1 && mipLevels == 1 &&
           sampleCount == 1 && allowDepthStencil &&
           typelessFormat(format) != DXGI_FORMAT_UNKNOWN;
}

// Per-resource polarity tracking prevents shadow cascades (which often clear
// to 1.0 even in Reverse-Z engines) from corrupting the main depth buffer's polarity,
// and detects mid-frame mixed clears on the same resource as Ambiguous.
struct Candidate {
    uint64_t handle = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t draws = 0;
    uint64_t vertices = 0;
    bool cleared = false;
    bool clearedLow = false;   // <= 0.1f this frame
    bool clearedHigh = false;  // >= 0.9f this frame
    float lastClearDepth = 0.0f;
    Polarity polarity = Polarity::Unknown;
    uint32_t clearCountThisFrame = 0;
};

inline void recordClear(Candidate& cand, float clearDepth, bool validDepth)
{
    cand.cleared = true;
    ++cand.clearCountThisFrame;
    if (!validDepth || !std::isfinite(clearDepth)) return;
    cand.lastClearDepth = clearDepth;
    if (clearDepth <= 0.1f) {
        cand.clearedLow = true;
    } else if (clearDepth >= 0.9f) {
        cand.clearedHigh = true;
    }
    if (cand.clearedLow && cand.clearedHigh) {
        cand.polarity = Polarity::Ambiguous;
    } else if (cand.clearedLow) {
        cand.polarity = Polarity::ReverseZ;
    } else if (cand.clearedHigh) {
        cand.polarity = Polarity::StandardZ;
    }
}

inline const char* polarityName(Polarity p)
{
    switch (p) {
    case Polarity::ReverseZ: return "Reverse-Z";
    case Polarity::StandardZ: return "Standard-Z";
    case Polarity::Ambiguous: return "Z-ambiguous";
    default: return "Z-unknown";
    }
}

inline bool isLikelyShadowSquare(uint32_t w, uint32_t h, uint32_t bbW, uint32_t bbH)
{
    if (bbW == bbH) return false;
    const float bbAspect = static_cast<float>(bbW) / static_cast<float>(bbH);
    const float aspect = static_cast<float>(w) / static_cast<float>(h);
    return std::fabs(aspect - 1.0f) < 0.01f && std::fabs(bbAspect - 1.0f) > 0.10f;
}

inline const Candidate* selectBestCandidate(
    const std::unordered_map<uint64_t, Candidate>& candidates,
    uint32_t bbWidth, uint32_t bbHeight)
{
    if (bbWidth < 64 || bbHeight < 64) return nullptr;
    const float bbAspect = static_cast<float>(bbWidth) / static_cast<float>(bbHeight);
    const uint64_t bbArea = static_cast<uint64_t>(bbWidth) * bbHeight;

    const Candidate* best = nullptr;
    for (const auto& [handle, cand] : candidates) {
        (void)handle;
        if (cand.width < 64 || cand.height < 64) continue;
        // Require actual draw geometry (avoid selecting cleared-but-unused shadow/UI targets).
        if (cand.draws == 0) continue;
        if (typelessFormat(cand.format) == DXGI_FORMAT_UNKNOWN) continue;
        if (isLikelyShadowSquare(cand.width, cand.height, bbWidth, bbHeight)) continue;
        const float aspect = static_cast<float>(cand.width) / static_cast<float>(cand.height);
        if (std::fabs(aspect - bbAspect) > 0.05f) continue;

        // Ignore tiny thumbnails (< 25% of backbuffer dimension) even if aspect matches.
        if (cand.width * 4u < bbWidth || cand.height * 4u < bbHeight) continue;

        if (!best) {
            best = &cand;
            continue;
        }

        const bool candExact = (cand.width == bbWidth && cand.height == bbHeight);
        const bool bestExact = (best->width == bbWidth && best->height == bbHeight);
        // Prefer full-res exact match over DRS/half-res; prefer cleared scene depth over uncleared temp buffers;
        // prefer non-ambiguous polarity; then highest vertex count, draw count, and area closeness.
        if (candExact != bestExact) {
            if (candExact) best = &cand;
            continue;
        }
        if (cand.cleared != best->cleared) {
            if (cand.cleared) best = &cand;
            continue;
        }
        const bool candKnown = (cand.polarity == Polarity::ReverseZ || cand.polarity == Polarity::StandardZ);
        const bool bestKnown = (best->polarity == Polarity::ReverseZ || best->polarity == Polarity::StandardZ);
        if (candKnown != bestKnown) {
            if (candKnown) best = &cand;
            continue;
        }
        if (cand.vertices != best->vertices) {
            if (cand.vertices > best->vertices) best = &cand;
            continue;
        }
        if (cand.draws != best->draws) {
            if (cand.draws > best->draws) best = &cand;
            continue;
        }
        const uint64_t candArea = static_cast<uint64_t>(cand.width) * cand.height;
        const uint64_t bestArea = static_cast<uint64_t>(best->width) * best->height;
        const uint64_t candDiff = candArea > bbArea ? (candArea - bbArea) : (bbArea - candArea);
        const uint64_t bestDiff = bestArea > bbArea ? (bestArea - bbArea) : (bbArea - bestArea);
        if (candDiff < bestDiff) best = &cand;
    }
    return best;
}

inline void resetPerFrameCounters(std::unordered_map<uint64_t, Candidate>& candidates,
                                  uint64_t keepHandle)
{
    for (auto it = candidates.begin(); it != candidates.end();) {
        if (it->second.draws == 0 && !it->second.cleared && it->first != keepHandle) {
            it = candidates.erase(it);
        } else {
            it->second.draws = 0;
            it->second.vertices = 0;
            it->second.cleared = false;
            it->second.clearedLow = false;
            it->second.clearedHigh = false;
            it->second.clearCountThisFrame = 0;
            ++it;
        }
    }
}

} // namespace framewarp::depth
