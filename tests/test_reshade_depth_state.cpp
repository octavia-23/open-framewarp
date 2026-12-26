#include "generic_depth_state.hpp"

#include <cstdio>
#include <limits>
#include <unordered_map>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

int main()
{
    using namespace framewarp::depth;

    // 1. Format mapping across all supported DX12 depth/stencil formats.
    CHECK(typelessFormat(DXGI_FORMAT_D32_FLOAT) == DXGI_FORMAT_R32_TYPELESS);
    CHECK(typelessFormat(DXGI_FORMAT_R32_TYPELESS) == DXGI_FORMAT_R32_TYPELESS);
    CHECK(srvFormat(DXGI_FORMAT_D32_FLOAT) == DXGI_FORMAT_R32_FLOAT);
    CHECK(!hasStencilPlane(DXGI_FORMAT_D32_FLOAT));

    CHECK(typelessFormat(DXGI_FORMAT_D24_UNORM_S8_UINT) == DXGI_FORMAT_R24G8_TYPELESS);
    CHECK(typelessFormat(DXGI_FORMAT_R24G8_TYPELESS) == DXGI_FORMAT_R24G8_TYPELESS);
    CHECK(srvFormat(DXGI_FORMAT_D24_UNORM_S8_UINT) == DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
    CHECK(hasStencilPlane(DXGI_FORMAT_D24_UNORM_S8_UINT));

    CHECK(typelessFormat(DXGI_FORMAT_D32_FLOAT_S8X24_UINT) == DXGI_FORMAT_R32G8X24_TYPELESS);
    CHECK(typelessFormat(DXGI_FORMAT_R32G8X24_TYPELESS) == DXGI_FORMAT_R32G8X24_TYPELESS);
    CHECK(srvFormat(DXGI_FORMAT_D32_FLOAT_S8X24_UINT) == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS);
    CHECK(hasStencilPlane(DXGI_FORMAT_D32_FLOAT_S8X24_UINT));

    CHECK(typelessFormat(DXGI_FORMAT_D16_UNORM) == DXGI_FORMAT_R16_TYPELESS);
    CHECK(typelessFormat(DXGI_FORMAT_R16_TYPELESS) == DXGI_FORMAT_R16_TYPELESS);
    CHECK(srvFormat(DXGI_FORMAT_D16_UNORM) == DXGI_FORMAT_R16_UNORM);
    CHECK(!hasStencilPlane(DXGI_FORMAT_D16_UNORM));

    CHECK(typelessFormat(DXGI_FORMAT_R8G8B8A8_UNORM) == DXGI_FORMAT_UNKNOWN);
    CHECK(srvFormat(DXGI_FORMAT_R8G8B8A8_UNORM) == DXGI_FORMAT_UNKNOWN);

    // 2. Resource usability filtering (rejects MSAA, arrays, mips, tiny buffers, non-DSV, non-2D).
    CHECK(isUsableDepthParams(3, 1920, 1080, 1, 1, 1, true, DXGI_FORMAT_D32_FLOAT));
    CHECK(!isUsableDepthParams(3, 1920, 1080, 1, 1, 4, true, DXGI_FORMAT_D32_FLOAT));  // MSAA
    CHECK(!isUsableDepthParams(3, 1920, 1080, 6, 1, 1, true, DXGI_FORMAT_D32_FLOAT));  // array/cubemap
    CHECK(!isUsableDepthParams(3, 1920, 1080, 1, 4, 1, true, DXGI_FORMAT_D32_FLOAT));  // mip chain
    CHECK(!isUsableDepthParams(3, 32, 32, 1, 1, 1, true, DXGI_FORMAT_D32_FLOAT));      // too small
    CHECK(!isUsableDepthParams(3, 1920, 1080, 1, 1, 1, false, DXGI_FORMAT_D32_FLOAT)); // no DSV flag
    CHECK(!isUsableDepthParams(2, 1920, 1080, 1, 1, 1, true, DXGI_FORMAT_D32_FLOAT));  // 1D

    // 3. Per-resource Reverse-Z / Standard-Z / Ambiguous clear tracking + NaN guard.
    Candidate rev{};
    recordClear(rev, 0.0f, true);
    CHECK(rev.polarity == Polarity::ReverseZ);
    recordClear(rev, std::numeric_limits<float>::quiet_NaN(), true);
    CHECK(rev.polarity == Polarity::ReverseZ); // NaN must not clobber polarity.

    Candidate stdz{};
    recordClear(stdz, 1.0f, true);
    CHECK(stdz.polarity == Polarity::StandardZ);

    Candidate mixed{};
    recordClear(mixed, 0.0f, true);
    recordClear(mixed, 1.0f, true);
    CHECK(mixed.polarity == Polarity::Ambiguous);

    // 4. Shadow-cascade pollution regression (16:9 backbuffer):
    //    Square 2048x2048 shadow map cleared to 1.0 with huge vertex count must NOT beat
    //    the 1920x1080 Reverse-Z main scene depth buffer or pollute its polarity.
    std::unordered_map<uint64_t, Candidate> cands;
    {
        Candidate shadow{};
        shadow.handle = 1;
        shadow.width = 2048;
        shadow.height = 2048;
        shadow.format = DXGI_FORMAT_D32_FLOAT;
        shadow.draws = 500;
        shadow.vertices = 2000000;
        recordClear(shadow, 1.0f, true);
        cands[1] = shadow;

        Candidate mainScene{};
        mainScene.handle = 2;
        mainScene.width = 1920;
        mainScene.height = 1080;
        mainScene.format = DXGI_FORMAT_R32G8X24_TYPELESS;
        mainScene.draws = 120;
        mainScene.vertices = 300000;
        recordClear(mainScene, 0.0f, true);
        cands[2] = mainScene;

        const Candidate* best = selectBestCandidate(cands, 1920, 1080);
        CHECK(best != nullptr && best->handle == 2);
        CHECK(best->polarity == Polarity::ReverseZ);
    }

    // 5. Same-frame mixed-clear buffer loses to clean Reverse-Z scene depth.
    cands.clear();
    {
        Candidate polluted{};
        polluted.handle = 10;
        polluted.width = 1920;
        polluted.height = 1080;
        polluted.format = DXGI_FORMAT_D32_FLOAT;
        polluted.draws = 300;
        polluted.vertices = 900000;
        recordClear(polluted, 0.0f, true);
        recordClear(polluted, 1.0f, true);
        cands[10] = polluted;

        Candidate clean{};
        clean.handle = 11;
        clean.width = 1920;
        clean.height = 1080;
        clean.format = DXGI_FORMAT_D32_FLOAT;
        clean.draws = 200;
        clean.vertices = 500000;
        recordClear(clean, 0.0f, true);
        cands[11] = clean;

        const Candidate* best = selectBestCandidate(cands, 1920, 1080);
        CHECK(best != nullptr && best->handle == 11);
        CHECK(best->polarity == Polarity::ReverseZ);
    }

    // 6. Cleared-but-never-drawn buffer and tiny 16:9 thumbnail must be rejected.
    cands.clear();
    {
        Candidate unused{};
        unused.handle = 20;
        unused.width = 1920;
        unused.height = 1080;
        unused.format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        unused.draws = 0;
        recordClear(unused, 0.0f, true);
        cands[20] = unused;

        Candidate thumb{};
        thumb.handle = 21;
        thumb.width = 320;
        thumb.height = 180;
        thumb.format = DXGI_FORMAT_D16_UNORM;
        thumb.draws = 50;
        thumb.vertices = 50000;
        recordClear(thumb, 0.0f, true);
        cands[21] = thumb;

        CHECK(selectBestCandidate(cands, 1920, 1080) == nullptr);
    }

    // 7. Dynamic-resolution (DRS) depth buffer is accepted when no exact match exists,
    //    and exact match wins once resize completes.
    cands.clear();
    {
        Candidate drs{};
        drs.handle = 30;
        drs.width = 1280;
        drs.height = 720;
        drs.format = DXGI_FORMAT_D32_FLOAT;
        drs.draws = 150;
        drs.vertices = 400000;
        recordClear(drs, 0.0f, true);
        cands[30] = drs;

        const Candidate* best = selectBestCandidate(cands, 1920, 1080);
        CHECK(best != nullptr && best->handle == 30);

        Candidate full{};
        full.handle = 31;
        full.width = 1920;
        full.height = 1080;
        full.format = DXGI_FORMAT_D32_FLOAT;
        full.draws = 80;
        full.vertices = 100000;
        recordClear(full, 0.0f, true);
        cands[31] = full;

        best = selectBestCandidate(cands, 1920, 1080);
        CHECK(best != nullptr && best->handle == 31);
    }

    // 8. Per-frame reset clears counters and clear flags while keeping selected handle & polarity,
    //    and evicts stale idle handles.
    resetPerFrameCounters(cands, 31);
    CHECK(cands.count(31) == 1);
    CHECK(cands[31].draws == 0 && cands[31].vertices == 0 && !cands[31].cleared);
    CHECK(!cands[31].clearedLow && !cands[31].clearedHigh && cands[31].clearCountThisFrame == 0);
    CHECK(cands[31].polarity == Polarity::ReverseZ);
    // Second reset with no activity evicts non-kept handle 30.
    resetPerFrameCounters(cands, 31);
    CHECK(cands.count(30) == 0);
    CHECK(cands.count(31) == 1);

    // 9. Exact 1:1 backbuffer still allows 1:1 depth candidate (shadow heuristic disabled).
    cands.clear();
    {
        Candidate sq{};
        sq.handle = 40;
        sq.width = 512;
        sq.height = 512;
        sq.format = DXGI_FORMAT_D32_FLOAT;
        sq.draws = 10;
        sq.vertices = 1000;
        recordClear(sq, 1.0f, true);
        cands[40] = sq;
        CHECK(selectBestCandidate(cands, 512, 512) != nullptr);
    }

    std::printf("test_reshade_depth_state: PASS\n");
    return 0;
}
