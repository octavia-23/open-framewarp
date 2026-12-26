#pragma once

#include "open_reflex/frame_warp.hpp"
#include <algorithm>
#include <array>
#include <iostream>

// Interleave batches so warm-up and changing GPU clocks affect each path.
// Report raw GPU query times, never assert a hardware-specific speedup.
template<class Run>
void benchmarkTemporalFill(Run& run, const open_reflex::WarpPlan& spatial,
                           const open_reflex::WarpPlan& history, const open_reflex::WarpPlan& confidence)
{
    const open_reflex::WarpPlan* plans[] = {&spatial, &history, &confidence};
    std::array<std::array<double, 3>, 3> ms{};
    for (unsigned round = 0; round < 3; ++round) {
        for (unsigned i = 0; i < 3; ++i) {
            const auto path = (i + round) % 3;
            run(*plans[path], 32, &ms[path][round]);
        }
    }
    std::cout << "[Temporal] median GPU us spatial/history/confidence";
    for (auto& samples : ms) {
        std::sort(samples.begin(), samples.end());
        std::cout << " " << samples[1] * 1000;
    }
    std::cout << "\n";
}
