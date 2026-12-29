# AsyncWarp and Open Reflex on the same captured frame

**Implementation update.** The findings below describe the pre-change overlay. The [overlay guide](../apps/rot_overlay/README.md) covers the implemented presets and switches. See [verification results](OVERLAY_VERIFICATION.md) for the tests and their limits.

This review compares [AsyncWarp 357d82b](https://github.com/Soptik1290/async-warp/tree/357d82b9f09f6a1c2ebc41dca02c52ff4d197588) with the local Open Reflex working tree based on d950f2c, including uncommitted overlay changes. The comparison covers the standalone Windows overlays. The depth-aware Vulkan and DX12 library and the ReShade add-on have different inputs. The numbers below come from projection math and a timing model. Neither application was benchmarked against the other.

## 1. Keep the input baseline attached to the captured frame

Open Reflex [capture.cpp](../apps/rot_overlay/capture.cpp#L221) records WGC SystemRelativeTime. [overlay_dx12.cpp](../apps/rot_overlay/overlay_dx12.cpp#L681) associates it with the luma readback. [delay_estimator.cpp](../apps/rot_overlay/delay_estimator.cpp#L323) compares motion between two captures with mouse history shifted back by a candidate delay. Thus the fitted delay ends at capture time.

The live [main loop](../apps/rot_overlay/main.cpp#L1823) passes -1 to [sampleWarpDelta](../apps/rot_overlay/mouse_input.cpp#L198), which selects the current time. In locked mode the lower endpoint consequently advances on each overlay refresh, even when the game frame is identical. A quick flick can leave the window before the next game frame contains it. The default leaky mode follows a separate decay model.

[AsyncWarp's timing code](https://github.com/Soptik1290/async-warp/blob/357d82b/src/pipeline/ReprojectionEngine.cpp#L380-L397) subtracts latency from the capture timestamp, guards against time reversal and [queries input just before warp](https://github.com/Soptik1290/async-warp/blob/357d82b/src/pipeline/ReprojectionEngine.cpp#L1107-L1117).

**Example.** Assume the capture is stamped at 100 ms, represents input through 70 ms, and the estimated delay is exactly 30 ms. At 121 ms the current rolling window starts at 91 ms. A flick at 80 ms is missing from both the image and the correction. At a steady 90 degrees per second, the omitted 21 ms amounts to 1.89 degrees. This is angular error, not a measured latency improvement.

**Change.** For a valid automatic lock, freeze the lower endpoint at capture time minus estimated delay per capture number. Read the upper endpoint from the latest raw input on every presentation. Keep the manual rolling-window behavior for existing profiles. Preserve resume baselines, reject invalid or future timestamps, bound stale captures and reset on discontinuities. Avoid passing capture time as the existing now argument because that argument also drives decay. Check LSFG separately since generated frames can represent intermediate poses.

## 2. Reject convincing but ambiguous estimates

The [current solver](../apps/rot_overlay/delay_estimator.cpp#L309-L381) compares 111 offsets from 0 to 220 ms in 2 ms steps, refines the best peak, and locks at a score of 0.65. Equal scores favor the earliest offset. Under ideal constant-speed motion every offset with full history can produce the same displacement and a perfect score. The current flat-image test cannot catch this textured, moving case. A low score alone also leaves the previous lock set.

[AsyncWarp's calibrator](https://github.com/Soptik1290/async-warp/blob/357d82b/src/pipeline/LatencyCalibrator.cpp#L198-L272) compares the winning cost against distant candidates and nearby offsets, then filters multiple solves. Its cost thresholds do not transfer directly to our correlation score.

**Change.** Keep our wider range for frame generation. Require a distinct peak relative to unrelated candidates and a measurable decline on the flanks. Treat boundary peaks separately. Hold the last reliable delay on short ambiguous stretches, expose its age, then reacquire after persistent disagreement. Test textured constant pans, periodic pans with tied peaks, starts and stops, direction changes and a sudden delay step. Only update sensitivity from fresh, reliable evidence.

## 3. Preserve temporal order and spend less on calibration

Our [probe submission and polling](../apps/rot_overlay/overlay_dx12.cpp#L550-L715) can reuse a completed pending slot and poll by slot index. If both slots become ready across ring wrap, index order can disagree with capture order. An older sample arriving second moves the estimator's previous timestamp backward in its invalid-interval branch. This is a possible ordering failure, not an observed live trace.

Drain ready probes by increasing fence value before reuse, or take only the newest and explicitly retire older completed samples. Reject nonincreasing timestamps without replacing the baseline. Count drops and out-of-order probes. Force a wrapped completion sequence in a test.

Our [auto-delay loop](../apps/rot_overlay/main.cpp#L1824) requests luma for each new capture even after locking. [AsyncWarp](https://github.com/Soptik1290/async-warp/blob/357d82b/src/pipeline/AutoSetupController.cpp#L183-L233) uses paired frames about once a second in eligible locked modes. Our solver needs at least six motion events. Use a short burst of adjacent captures covering enough informative motion, explicitly prime the first frame, and return to continuous sampling immediately on cadence changes or drift. Measure CPU solve time, readback traffic and time to reacquire. Our small 64 by 36 probe may make the savings modest.

## 4. Limit exposed edges before reconstructing them

The standalone [graphics shader](../apps/rot_overlay/rot_warp_gfx.hlsl) clamps out-of-bounds coordinates by default. [rotation_guard.hpp](../apps/rot_overlay/rotation_guard.hpp) already checks projected corners, but its 1.04 zoom and 3 degree cap belong to a different path. The standalone [constant builder](../apps/rot_overlay/overlay_dx12.cpp#L387) uses the supplied angles directly with configurable zoom.

For 1920 by 1080, vertical FOV 70 degrees, zoom 1.02, zero pitch and no HUD exclusions, these are output pixels whose source coordinates lie outside the image before clamping.

| Yaw | Fully exposed columns | All exposed pixels | Share |
|---:|---:|---:|---:|
| 1° | 15 | 16,254 | 0.78% |
| 3° | 79 | 98,814 | 4.77% |
| 6° | 167 | 214,876 | 10.36% |
| 12° | 318 | 405,038 | 19.53% |

To reproduce, set T = tan(35°) × 16/9. For each pixel center form x = (2u − 1)T / 1.02 and z = cos(yaw) − x sin(yaw). Count a pixel if |x cos(yaw) + sin(yaw)| > Tz or |1 − 2v| > 1.02z. These shares measure exposure, not perceived quality.

[AsyncWarp](https://github.com/Soptik1290/async-warp/blob/357d82b/src/core/HardwareBudget.cpp#L153-L190) computes separate horizontal and vertical limits, then smoothly reduces gain beyond 80% of each limit. Its [render pipeline](https://github.com/Soptik1290/async-warp/blob/357d82b/src/pipeline/ReprojectionPipeline.cpp#L2090-L2096) can also fill holes using a multiresolution pull-push pass.

**Change.** Offer a configurable edge budget with a smooth transition and preserve small movements exactly. Use actual zoom, aspect and combined yaw/pitch. A strict zero-exposure limit with zoom 1.0 would suppress all correction. Measure lost center motion alongside the improvement at the border. Keep the single-pass path and test optional reconstruction only when needed.

## 5. Improve HUD isolation and diagnostics

Our [static HUD shader](../apps/rot_overlay/static_hud.hlsli) checks the current pixel and the warped source against two previous captures. Returning the unwarped destination suppresses duplicate HUD elements but can pin scenery beside text. The separate Control path has same-frame scene and HUD layers and should keep using them.

AsyncWarp's [HUD mask](https://github.com/Soptik1290/async-warp/blob/357d82b/shaders/HudMask.hlsl) accumulates evidence during motion. Its [sampling shader](https://github.com/Soptik1290/async-warp/blob/357d82b/shaders/Reproject.hlsl#L347-L396) expands the mask and searches for nearby background. Crucially the [default preset](https://github.com/Soptik1290/async-warp/blob/357d82b/src/ui/ControlPanel.cpp#L21-L37) disables HUD masking, which also disables [effective history](https://github.com/Soptik1290/async-warp/blob/357d82b/src/pipeline/ReprojectionPipeline.h#L83). Do not attribute history reconstruction to default output.

Build a confidence mask once per distinct capture, update only during reliable camera motion, decay stale pixels and clear on cuts or resize. Start with a mask heatmap and a split view. Test scrolling text, translucent minimaps, crosshairs over foliage and stationary weapons. Color alone cannot reliably recover every hidden background.

## Validation order

1. Replay timestamped input against known camera poses. Compare the current and proposed baselines with repeated captures, pauses and dropped frames. Measure angular residual and reverse jumps after a flick.
2. Run the same test scene at 35, 60 and 120 game FPS with a 144 Hz overlay, then repeat with LSFG 2× and 3×. Match effective FOV, sensitivity, output resolution and present mode. Separate actual capture cadence from game cadence.
3. Add asynchronous GPU timestamps around warp, HUD and fill passes, following the measurement approach in [AsyncWarp's profiler](https://github.com/Soptik1290/async-warp/blob/357d82b/src/pipeline/GpuProfiler.cpp#L86-L98). Our live CPU render-through-Present duration includes waiting. Report GPU time, capture age, displayed step latency and angular error separately at median and p95.
4. Stress capture backlog. [AsyncWarp drains queued frames](https://github.com/Soptik1290/async-warp/blob/357d82b/src/capture/WgcCapture.cpp#L61-L86). Our callback dequeues one and can skip empty dirty regions. If testing a drain, force a complete refresh after skipping intervening frames so an empty final dirty list cannot leave an obsolete baseline. Compare capture age and copies per displayed frame.
