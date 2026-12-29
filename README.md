# Open Reflex

Clean-slate, cross-GPU, cross-platform late-reprojection (**Frame Warp**) and low-latency pacing core with zero proprietary runtime dependencies (no `nvngx_latewarp.dll`).

Works across **NVIDIA, AMD, Intel, Qualcomm Adreno, and Arm Mali** via matching Vulkan (GLSL 450, 1.1/1.2) and DirectX 12 / ReShade (HLSL SM 6.0/6.6) compute shaders, including an automatic **32-bit universal scatter fallback** for GPUs without 64-bit buffer atomics (e.g., Intel UHD Graphics, older mobile GPUs).

## Benchmarks

Live results on RTX 4050 (`1920×1080`, `144 Hz`) and black-box comparisons against `nvngx_latewarp.dll` — see **[BENCHMARKS.md](BENCHMARKS.md)** for full tables, methodology, and caveats.

| Benchmark | Warp OFF | Open Reflex | Change |
| --- | :---: | :---: | :---: |
| **GZDoom `35 FPS`** (overlay, `p50` DXGI step) | `21.12 ms` | **`3.83 ms`** | **`-17.29 ms` (`-81.9%`)** |
| **Lossless Scaling `LSFG3 2×`** (`35/70 FPS`, matched) | `59.56 ms` | **`20.03 ms`** *(matrix `12.92 ms`)* | **`-39.53 ms` (`-66.4%`)** |
| **Lossless Scaling `LSFG3 3×`** (`35/104 FPS`, matched) | `143.94 ms` | **`27.72 ms`** *(matrix `29.10 ms`)* | **`-116.22 ms` (`-80.7%`)** |
| **ULTRAKILL `144 Hz`** (overlay, ABBA `holdMs=300` `p50`) | `20.83–21.61 ms` | **`8.36–9.37 ms`** | **`-12.36 ms` (`-58.2%` avg)** |
| **`warplab` accuracy** (`vs truth B`, lower = better) | `4.93` *(NGX)* | **`4.00`** | **19% lower error** |
| **4K `4deg_parallax`** (`time` / `Int MAE`, lower = better) | `2.23 ms` / `3.67` *(NGX)* | **`1.76 ms` / `1.59`** | **1.26× faster, 2.3× lower MAE** |

> *Live latency numbers measure camera-rotation pixel-step latency via DXGI `LastPresentTime` (excludes USB polling, monitor GtG, and click-to-photon latency). Under LSFG3, the overlay presented `48–65 fps` on a shared laptop GPU. Use Lossless Scaling's **WGC** Capture API with `--follow-lsfg` so LSFG's output window isn't hidden by `WDA_EXCLUDEFROMCAPTURE`.*

## Layout

| Path | Purpose |
|---|---|
| `include/open_reflex/math.hpp`, `src/math.cpp` | Double-precision camera-relative warp matrices (`[M, inv(M)]`, 128 bytes), rotation angle, clamped pose prediction |
| `include/open_reflex/frame_warp.hpp`, `src/frame_warp.cpp` | Path selector (`Passthrough` / `Gather` / `ScatterResolve`), GPU constant buffer planner, lossless 64-bit scatter payload packing |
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

An engine can call `LatencyPacer::computeSimulationWaitNs` before sampling input. Feed it the number of render frames whose fences are still pending and the latest CPU submission timestamp. As frames complete, call `recordCompletedFrameTiming` with CPU and GPU timestamps in the same monotonic clock domain. Recheck fences after each wake. The fixed-rate deadline grid remains available through `computeWaitNs` and accepts fractional refresh rates.

For DX12, `Dx12QueueClock` in `dx12_timing.hpp` calibrates a direct queue against QPC. Call `nowNs()` at input and immediately before submission. Pass resolved GPU begin and end ticks to `record()` only after the frame fence signals. The DX12 selftest exercises this with alternating gather and scatter workloads.

For fixed-refresh Vulkan on a CLOCK_MONOTONIC host, keep one `VulkanPresentFeedback` from `vulkan_timing.hpp` per swapchain. With EXT revision 3 headers, call `requestTiming` before creation using the enabled feature and queried surface capabilities. Pass its result to `configure` with enabled device functions. Set the GOOGLE fallback flag only when fixed refresh is known. Use `present` for single-swapchain submissions, `poll` before input and `waitNs` with a calibrated pacer. The host must own the timing queue. Reconfigure on display mode changes or a suboptimal poll. Missing, stale or incompatible reports leave queue pacing active.

`estimateMotionPose` in `motion_pose.hpp` fits relative camera motion from a 64×36 motion grid. Supply rendered-to-target pixel offsets, a centered perspective field of view and positive view-space depth for translation. Set confidence to zero for UI and invalid samples. The rotation-only path needs no depth. The returned row-vector view transform describes the measured interval. Check the boolean result before using it.

## Submission & Lifetime Contract

The optional [Vulkan layer](apps/vulkan_layer/README.md) provides acquire pacing and presentation feedback for applications without an engine integration. It has a separate build so the core library can continue to use older Vulkan headers.

- **Fenced slot ring (`8` slots, Provider ABI v2):** `record()` returns a `WarpFrameToken` and refuses to overwrite any live slot (returning `false` on the 9th unretired call). In `open_latewarp_provider.dll` (ABI v2), the tokenless legacy `Evaluate()` export was removed — callers must use `OpenReflex_Latewarp_EvaluateFenced()` with a non-null `outToken`, then call `OpenReflex_Latewarp_Retire()` (after GPU completion) or `OpenReflex_Latewarp_Discard()` (if dropped unsubmitted).
- **Per-token late-latch:** `updateLateLatchMatrices(token, matrices)` targets that exact recording's slot and rejects invalid or retired tokens.
- **Vulkan GPU late-latch:** provide a transfer-source `VulkanWarpViews::matrixBuffer` for a ScatterResolve plan to copy its matrices at GPU execution time. Make the source writes visible to transfer reads before recording the warp and keep the source alive until the frame token can be retired.
- **Temporal hole fill:** for NeighborInpaint on ScatterResolve, provide the previous rendered camera as `WarpDispatchConfig::historyCamera` and its HUD-less color and depth as `historyHudless` and `historyDepth` in the backend resources. The resolve pass checks the four history depth samples around the projected background before using its color. Omit history across camera cuts and resource or depth-convention changes.
- **History validity** can also use `historyConfidenceInAlpha` when the caller supplies reliability in the history color alpha channel. Set moving or invalid pixels to zero and reliable ones to one. The minimum across the four sampled texels controls blending with spatial fill. The default ignores alpha. Supply `historyProjectionJitter` for a jittered projection paired with a stable history image. Retaining RGBA16F color and R32F depth costs 12 bytes per pixel before allocation padding, about 23.7 MiB at 1080p.
- **Discarded clears:** if an unsubmitted recording carried a scatter buffer clear (`token.clearedScatter`), `discardFrame(token)` forces the next `ScatterResolve` to re-clear automatically. Callers that discard a clear must also discard or re-record any later unsubmitted scatter frames.
- **HDR `BackbufferDelta`:** set `WarpOptions::hdrOutput = true` to preserve extended-range values (`> 1.0`, clamped only at `0.0`); leave `false` for SDR `[0, 1]` clamping.
- **DX12 sRGB:** typed sRGB inputs decode through their SRVs. For sRGB content in typeless RGBA8 or BGRA8 textures, select sRGB views with the input `colorFlags` on `Dx12WarpResources` or `OpenReflexLatewarpEvalDesc`. Set the output flag to encode RGB for an SDR UNORM UAV with typed-store support. UI alpha remains linear. If the UI is premultiplied, premultiply its RGB in linear space before encoding the input.
- **Vulkan output formats:** the default SPIR-V uses RGBA16F. Use the `.rgba8.spv` or `.rgb10_a2.spv` variants of Gather and both Resolve shaders for `VK_FORMAT_R8G8B8A8_UNORM` or `VK_FORMAT_A2B10G10R10_UNORM_PACK32` on a device with storage support for the chosen format. BGRA8 uses the formatless `.bgra8.spv` variants and requires device and format support for formatless storage writes. Declare the output format in `VulkanWarpCreateInfo` and `VulkanWarpViews`. The `open_reflex_spirv` target builds all variants.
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

See the [overlay guide](apps/rot_overlay/README.md) for the performance, balanced and quality presets. Use `--preset quality --auto-delay` for capture-relative input, temporal HUD protection and historical edge reconstruction. `--debug-probe` includes GPU pass timings. The default performance preset retains the single-pass warp and uses a 6% projected edge budget. Pass `--edge-budget 0` to disable the soft limit.

Hotkeys: `F7` cycle diagnostic views · `F8` toggle warp · `F9` crosshair lock · `F10` leaky ↔ delay-locked · `F11` auto-delay · `[` / `]` FOV · `-` / `=` decay/delay · `Ctrl+Shift+Q` quit.

Use `--debug-probe` for capture and input age percentiles at CPU Present return. When DXGI reports a matching present ID and a clock sample from the same refresh, the overlay also reports display age separately.

The experimental `--static-hud` option keeps small stable details in place when nearby pixels change over three captures. It can misclassify scenery or miss animated and translucent UI. It keeps three full-resolution GPU textures for repeated input-only updates, about 24 MiB at 1080p SDR or 48 MiB at 1080p scRGB, and copies each new capture once.

The overlay selects FP16 capture and scRGB presentation for HDR desktops and checks for output changes once a second. Use `--scrgb` or `--sdr` to force a mode. On supported Windows builds it requests a zero minimum capture interval and skips empty dirty regions after a full baseline copy. The x64 mouse thread reads the current WM_INPUT report before draining queued reports in batches.

`--max-fps` accepts fractional rates. Set `--vrr-hz 144` for a 138.46 FPS overlay cap on a 144 Hz VRR panel. A lower explicit FPS cap takes precedence. This setting affects the overlay only. `--precise-pacing` trades CPU time for a final 0.5 ms spin after the waitable timer.

## Standalone DLSS-Free ReShade DX12 Add-on (`apps/reshade_addon/`)

A standalone ReShade API 20 add-on (`open_framewarp.addon64`) for single-player DX12 games. It reads recent relative mouse movement and reprojects the scene.

In the supported Control DX12 renderer, the add-on keeps the native field of view and limits correction near the edges. It captures the scene before and after the HUD to keep health, objective text, subtitles, and the crosshair in their original positions while updating the scene behind translucent HUD pixels. Control builds or display paths that do not match the detected 10-bit render passes display the native frame. Other games use full-frame rotation within a fixed 4% zoom, which can move composited HUD elements.

```powershell
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DOPEN_REFLEX_BUILD_RESHADE_ADDON=ON `
  -DOPEN_REFLEX_RESHADE_INCLUDE_DIR="path/to/reshade/include" `
  -DOPEN_REFLEX_DXC="path/to/dxc.exe"
cmake --build build --target open_framewarp_release
```

The release target packages the add-on and install instructions in `build/open-framewarp-reshade-win64.zip`. Install both `open_framewarp.addon64` and `open_framewarp_input.dll` next to the full add-on build of ReShade in the game directory. The input helper stays loaded until the game exits. The shader is embedded in the add-on. Settings persist in `open_framewarp.ini`. Set `FovY` to the game's vertical field of view.

See the [overlay guide](apps/rot_overlay/README.md) for the performance, balanced and quality presets. Use `--preset quality --auto-delay` for capture-relative input, temporal HUD protection and historical edge reconstruction. `--debug-probe` includes GPU pass timings. The default performance preset retains the single-pass warp and uses a 6% projected edge budget. Pass `--edge-budget 0` to disable the soft limit.

Hotkeys: `F7` cycle diagnostic views · `F8` toggle warp · `F9` start and finish 360° sensitivity calibration · `F10` switch between leaky and delay-locked tracking · `[` / `]` adjust vertical FOV · `-` / `=` adjust delay or decay.

## Reference Notes

Research/design notes live in `refs/` (cloned separately, not required to build):
- `refs/reflex2-warp-lab/docs/FINDINGS.md`
- `refs/reflex2-framewarp-reshade/`
- `refs/FPSWarpDemo/`
