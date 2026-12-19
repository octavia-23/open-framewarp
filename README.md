# Open Reflex

Clean-slate, cross-GPU, cross-platform late-reprojection (**Frame Warp**) and low-latency pacing core with zero proprietary runtime dependencies (no `nvngx_latewarp.dll`).

Works across **NVIDIA, AMD, Intel, Qualcomm Adreno, and Arm Mali** via matching Vulkan (GLSL 450, 1.1/1.2) and DirectX 12 / ReShade (HLSL SM 6.0/6.6) compute shaders, including an automatic **32-bit universal scatter fallback** for GPUs without 64-bit buffer atomics (e.g., Intel UHD Graphics, older mobile GPUs).

## Layout

| Path | Purpose |
|---|---|
| `include/open_reflex/math.hpp`, `src/math.cpp` | Double-precision camera-relative warp matrices (`[M, inv(M)]`, 128 bytes), rotation angle, clamped pose prediction |
| `include/open_reflex/frame_warp.hpp`, `src/frame_warp.cpp` | Path selector (`Passthrough` / `Gather` / `ScatterResolve`), 192-byte GPU constant buffer planner, lossless 64-bit scatter payload packing |
| `include/open_reflex/latency_pacer.hpp`, `src/latency_pacer.cpp` | Phase-preserving frame pacer & double-charge-free input-to-display latency tracker |
| `include/open_reflex/vulkan_backend.hpp`, `src/vulkan_backend.cpp` | Dynamic Vulkan compute backend (automatic 64-bit Vulkan 1.2 fast path / 32-bit Vulkan 1.1 fallback) |
| `include/open_reflex/dx12_backend.hpp`, `src/dx12_backend.cpp` | DirectX 12 compute backend (automatic 64-bit SM 6.6 fast path / 32-bit SM 6.0 fallback) + external GPU `matrixBuffer` late-latch |
| `include/open_reflex/latewarp_provider.h`, `src/latewarp_provider.cpp` | Standalone `open_latewarp_provider.dll` with embedded DXIL shaders |
| `shaders/vulkan/` | GLSL 450 compute shaders (`gather`, `scatter`, `resolve`, `scatter32_depth`, `scatter32_coord`, `resolve32`) |
| `shaders/dx12/` | HLSL compute shaders (identical layout and math; SM 6.0 universal + SM 6.6 fast path) |
| `tests/` | Unit tests (`test_open_reflex`), Vulkan selftest (`test_vulkan_warp_selftest`), DX12 selftest (`test_dx12_warp_selftest` with `scatter32` / `igpu` modes) |

## Key Design Decisions

- **Row-vector matrix convention**: `clip = worldPos * worldToView * viewToClip`, stored explicitly as 4 `vec4`/`float4` rows in shaders to avoid `row_major`/`column_major` driver quirks across GPU vendors.
- **Double-precision camera-relative math**: avoids catastrophic float32 cancellation far from world origin before narrowing `[M, inv(M)]` to float32.
- **Order-preserving IEEE-754 depth key + 6-bit generation stamp**: `packDepthKey` packs `[31..26] scatterGen (1..63) | [25..1] depth25 | [0] noWarp` using NaN-safe raw float32 bit-casting (`bits >> 5`) — zero overflow at the near plane (`1.0` RevZ / `0.0` StdZ), full dynamic range for distant Reverse-Z surfaces, and **skips buffer clears 62 out of 63 frames (98.4% fewer clears)**.
- **Adaptive execution path**:
  - `Gather` (single pass, zero atomics) when rotation ≤ 2° and center shift stays within bounds (`0.023–0.025 ms` at 720p on RTX 4050).
  - `ScatterResolve` (barrier-free adaptive 1/2/4-texel splat) for larger rotations, translations, or async late-latched matrix buffers:
    - **64-bit fast path** (DX12 SM 6.6 / Vulkan 1.2): single `atomicMax` on `uint64_t` `(depthKey << 32) | packedCoord` (`0.074–0.138 ms` at 720p on RTX 4050).
    - **32-bit universal fallback** (DX12 SM 6.0 / Vulkan 1.1): same VRAM budget split into `[0..N)` depth keys and `[N..2N)` generation-stamped packed coords, 2-pass `atomicMax` (`scatter32_depth` -> `scatter32_coord` -> `resolve32`) — bit-for-bit identical output to the 64-bit path, including depth-tie resolution (`0.099–0.172 ms` at 720p on RTX 4050; runs natively on Intel UHD Graphics).
- **Three hole-fill modes**: `UnwarpedFallback`, `EdgeDither` (16-dir LUT, zero trig), and `NeighborInpaint` (bounds-free unrolled 4-cardinal `{1, 5, 15}` background-biased depth-aware pull with direct integer texel loads, max 12 reads vs 128 — prevents foreground bleed into disoccluded holes and beats `nvngx_latewarp.dll` in both speed and MAE at 720p/1080p/4K).
- **Two UI composite modes**: `Plain` (straight or premultiplied alpha) and `BackbufferDelta`.

## Build & Test

**CPU-only build** (core math, planning, pacing & CPU unit tests):
```powershell
cmake -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

**Full GPU build** (Windows — adds Vulkan 1.1/1.2 backend, DX12 SM 6.0/6.6 backend, `open_latewarp_provider.dll`, and GPU selftests):
```powershell
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DOPEN_REFLEX_BUILD_VULKAN=ON `
  -DOPEN_REFLEX_VULKAN_INCLUDE_DIR="path/to/Vulkan-Headers/include" `
  -DOPEN_REFLEX_GLSLC="path/to/glslc.exe" `
  -DOPEN_REFLEX_BUILD_DX12=ON `
  -DOPEN_REFLEX_DXC="path/to/dxc.exe"
cmake --build build
ctest --test-dir build --output-on-failure
```
CMake prints an explicit configuration summary showing which backends are `ON` / `OFF`.

## Submission & Lifetime Contract

- **Fenced slot ring (`8` slots, Provider ABI v2):** `record()` returns a `WarpFrameToken` and refuses to overwrite any live slot (returning `false` on the 9th unretired call). In `open_latewarp_provider.dll` (ABI v2), the tokenless legacy `Evaluate()` export was removed — callers must use `OpenReflex_Latewarp_EvaluateFenced()` with a non-null `outToken`, then call `OpenReflex_Latewarp_Retire()` (after GPU completion) or `OpenReflex_Latewarp_Discard()` (if dropped unsubmitted).
- **Per-token late-latch:** `updateLateLatchMatrices(token, matrices)` targets that exact recording's slot and rejects invalid or retired tokens.
- **Discarded clears:** if an unsubmitted recording carried a scatter buffer clear (`token.clearedScatter`), `discardFrame(token)` forces the next `ScatterResolve` to re-clear automatically. Callers that discard a clear must also discard or re-record any later unsubmitted scatter frames.
- **HDR `BackbufferDelta`:** set `WarpOptions::hdrOutput = true` to preserve extended-range values (`> 1.0`, clamped only at `0.0`); leave `false` for SDR `[0, 1]` clamping.
- **License:** MIT (`LICENSE`). Reference repos (`refs/`) and proprietary NVIDIA DLLs (`reflex 2 dll/`) are excluded by `.gitignore` and must not be redistributed.

## Optional Zero-Injection Pure-Rotation Overlay (`apps/rot_overlay/`)

A standalone Windows companion app (`open-framewarp-overlay.exe`) using **Windows.Graphics.Capture** (zero-copy shared NT texture + GPU fence into D3D12), **Raw Input (`WM_INPUT`)**, and a single-pass `3×3` pure-rotation homography shader (`rot_warp.hlsl`, zero depth buffer / zero atomics). Works on any borderless DX11/DX12/Vulkan/OpenGL window with `WDA_EXCLUDEFROMCAPTURE` self-capture exclusion and `GetCursorInfo` menu auto-passthrough. Includes an optional async GPU optical-flow delay estimator (`luma_probe.hlsl` `64×36` probe + coarse-to-fine SAD block matching & `[0, 220] ms` NCC cross-correlation) that automatically locks onto the captured game's effective render-to-capture delay (`1×/2×/4× MFG`).

```powershell
cmake -B build -G Ninja -DOPEN_REFLEX_BUILD_OVERLAY=ON -DOPEN_REFLEX_DXC="path/to/dxc.exe"
cmake --build build --target open-framewarp-overlay
.\build\open-framewarp-overlay.exe --selftest
.\build\open-framewarp-overlay.exe --list-windows
.\build\open-framewarp-overlay.exe --window "Game Title" --fov 70 --sens 0.022 --auto-delay
```

Hotkeys: `F8` toggle warp · `F9` crosshair lock · `F10` leaky ↔ delay-locked · `F11` auto-delay · `[` / `]` FOV · `-` / `=` decay/delay · `Ctrl+Shift+Q` quit.

## Reference Notes

Research/design notes live in `refs/` (cloned separately, not required to build):
- `refs/reflex2-warp-lab/docs/FINDINGS.md`
- `refs/reflex2-framewarp-reshade/`
- `refs/FPSWarpDemo/`
