# Open Reflex shared roadmap

Start at [AGENT_STATUS.md](AGENT_STATUS.md) and claim the turn before writing.
Use [CHECKPOINT.md](CHECKPOINT.md) for evidence, commands and the next action.
Keep IDs stable. Mark a row verified only when all its exit checks have evidence.

## Work queue

Start with R3. If the title or hardware is unavailable, continue R7, R9 or R10.
Keep outstanding platform checks open. The secondary FSR3 Android checkout is separate.

| ID | Implemented or explored | Remaining work and evidence needed |
| --- | --- | --- |
| R3 | OptiScaler DX12 4-slot fenced ring + `FGDrawUIOverFG` separate-UI support + Vulkan bridge (`optiscaler_bridge_vk.hpp`) wired into `Reprojection_Vk` with unsignaled-fence recovery; patch reverse-check clean; full MSVC Release x64 `OptiScaler.dll` build PASS (`29,848,064` B, 0 warnings in bridge TUs); **real-GPU `test_optiscaler_bridge_vk` 62/0 on RTX 4050** (`parity64=0`, 4-slot pipeline, resize drain, 16 `discardSlot()` cycles, aliasing/NaN guards fixed) | Live supported DX12/Vulkan title testing (SDR RGBA8/BGRA8, HDR FP16, UI composite, resize, device removal, latency A/B). |
| R5 | Capture fences, batched raw input, FP16/scRGB, dirty reports, ReShade teardown/device/mutex/resize fixes, `input_observer` payload/window guards, 11-suite isolated unload/burst/race tests (`test_input_observer` PASS), release zip rebuilt (`open-framewarp-reshade-win64.zip`, `open_framewarp.addon64` `107,520` B) | Exercise isolated live ReShade DLL unload fixture, Control 10-bit regression copy, physical high-rate input, static scenes, real HDR transitions and physical input-to-display latency. |
| R7 | CPU `motion_pose` (isotropic median-depth normalization, 80-trial distinct RANSAC, 45% outlier recovery, scale invariance), opt-in non-Control `GenericDepthCapture=1` with shadow-cascade polarity filtering, dual-plane `D24S8`/`D32S8` plane-0-only barrier fix (`test_reshade_depth_state` PASS), **opt-in `generic_depth_warp.hlsl` wired into `addon_main.cpp` (`OPEN_REFLEX_HAS_GENERIC_DEPTH_WARP`, Control path untouched) and real-D3D12 `test_reshade_depth_warp_gpu` 20/0 on RTX 4050** (`RevZ`/`StdZ` `D32F` & `D24S8`, `maxRedBleed=0`, `NaN` fallback), HDR-safe `static_hud.hlsli` | Validate motion accuracy, moving objects, translucent HUD, generic depth-aware warp visuals and cost in live games. |
| R9 | `cardSteps[4]={1,5,15,40}` depth-aware wide-hole fallback (34 px zero-bleed RevZ/StdZ, `parity64=0.00`, interior MAE `0.71`) + 4-layer temporal rejection with anchor color consistency; **GPU perf regression eliminated** (`0.3188 -> 0.1441 ms` DX12 RTX 64-bit, `res` `2.96x` faster, temporal `114.30-117.57 us` beating `~136 us` baseline; Intel UHD `4.07 -> 2.46 ms`; Vulkan `0.275 -> 0.138 ms`); DX12 3217/0 (64/32/iGPU), Vulkan 1784/0 | Validate live dynamic objects and real-game VRAM/GPU cost against spatial output. |
| R10 | Continuous-time rate-adaptive `CameraPredictor` (0% overshoot at 60/120/240 Hz, cached inverse, `stationary_jitter` MAE `0.2000 -> 0.0119`, `var_dt_flick` settle `88f -> 32f`, 0 warnings), `motion_pose` CPU benchmarks (`test_open_reflex` 1253/0) | Profile mobile GPU cost, tune rest damping (`min_hz`) in real games, and document any rejected shader variants. |
| R1 | Hardened `dx12_timing.hpp`, `latency_pacer.cpp`, `windows_deadline.hpp` (`test_latency_pacer` 175/0) + **real GPU `bench_dx12_pacer` PASS on RTX 4050 & Intel UHD** (**-42% to -53% p95 latency** vs uncapped at `Q<=1` and `94-99.6%` GPU util, `240/240` accepted, `0` resets/recalibrations) | Integrate into a real engine before input; measure latency percentiles and jitter under real game workloads. |
| R2 | Gather `srcPx` border clamping, non-finite jitter rejection, DX12 T19 / Vulkan T17 passing (`gMAE=0.00 sMAE=0.00 nonFinite=0 maskDelta=0.00`), half-res depth MAE `1.42` | Check jitter alignment, borders, masks and SDR/HDR color against live game captures on both backends. |
| R6 | Concurrency/race/`DestroyDevice`/timeout/EXT-vs-GOOGLE fixes, `.metainfo.xml`, `CMAKE_INSTALL_LIBDIR`, `build/layer` **5/5**, **live Windows `VK_EXT_present_timing` v3 + `PRESENT_STAGE_LOCAL_EXT` / QPC calibration in GZDoom 4.14.2 on RTX 4050 (`timing=1 ext=1 calRes=0 calMaxDev=3 waitAdjusts=877 retired=1932 accepted=877 timingErrors=0`, `60.00`/`59.94`)**, Linux/Android cross-builds (0 warnings) | Verify Linux, Proton, DXVK, VKD3D and Flatpak runtime (WSL Ubuntu `ext4.vhdx` missing). |
| R4 | `open_latewarp_provider_vk` C ABI v2 (8/8 exports on Windows & Android arm64 API 28 with `-Wl,--exclude-libs,ALL`), `winlator_framewarp_shim` (**239/0**), **real RTX 4050 GPU `test_latewarp_provider_vk_gpu` (168/0: `LateLatch=0`, `parity64=0`, `passthrough=0`, `noWarpMask=0`, `MT ok=128`)** | Validate device synchronization, formats, mobile bandwidth and sustained frame times on a physical Android/Winlator device (no adb devices attached). |
| R8 | Clean-room `open_reflex_feature15` DLL (9/9 exports, real D3D12 `QueryCaps`, `supportsJitterOffset=1`), **additive `OpenReflex_Latewarp_EvaluateFencedEx` (8/8 exports on `open_latewarp_provider.dll`, ABI v2 untouched)** forwarding native dual projection jitter & `evalFlags` with strict subrect validation; **`test_feature15_fixture` 470/0 on RTX 4050** (`jitter unjittered vs ref MAE=0`, `SKIP_PREFILL vs UNWARPED MAE=0`) | Backend shader support for cropped/offset subrects (`-8`) and GPU-timeline `matrixBuffer` unjittering (`-9`); keep strict clean-room constraints. |

## Shared verification

Run relevant builds and tests before release. Record commands, hardware, results,
skips and failures separately. Preserve 32/64-bit parity, mask and occlusion
regressions, eight-slot fenced ownership, ABI compatibility and error handling.
Cross-builds, mocks and GPU fixtures each prove different things. Keep live
validation separate. Never overwrite an installed game or another agent's edits.
