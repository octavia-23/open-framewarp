# Standalone overlay verification

Both `open-framewarp-overlay.exe --selftest` on the RTX 4050 Laptop GPU and `--selftest --igpu` on Intel UHD Graphics passed 227 checks. The repo CTest run passed 14 tests and skipped the interactive DXGI step benchmark because it had no game target. The ReShade add-on was rebuilt. Shader reflection showed three SRVs on its regular pixel shader and five on the standalone overlay shader.

## Timing and calibration

The replay feeds 1 kHz timestamped mouse reports, 35, 60 and 120 FPS sources and 1×, 2× and 3× capture cadences into a simulated 144 Hz presentation loop. It holds every nineteenth capture. With a known 36 ms source delay, the largest mean absolute residual among the nine anchored cases was 0.0024°. The 35 FPS 1× rolling-window reference averaged 0.499°. These are deterministic ideal-pose tests. Real frame generators can assign poses and timestamps differently.

The synthetic drift test switched from 67 ms to 112 ms delay. The monitor skipped 82 captures and reached 106.34 ms by the end of the 5.2 second trace. A sustained change in capture interval triggered reacquisition. Separate tests cover repeated captures, pauses, ambiguous score plateaus, delay aliases, true delay near the search boundary and wrapped readback slots.

## GPU and Windows capture

The GPU fixtures exercise both compute-copy and direct RTV rendering. They check fractional and exact pixel sampling, odd dimensions, scene cuts, history coverage, fallback fill, confidence during repeats, split and heatmap views, and live swapchain timestamps. The test changes image contents independently of actual user input.

Short 1920×1080 SDR smoke runs used a changing synthetic Windows Forms window, an RTX 4050 Laptop GPU, a 144 Hz desktop, direct RTV, `--auto-delay --debug-probe --no-config` and a separate 2.3 second run per preset. The table uses the final full one-second reporting interval. Times in milliseconds are p50 / p95 from DX12 timestamp pairs.

| Preset | Captures over entire run | Mask incl. continuity | Fill | Warp |
|---|---:|---:|---:|---:|
| Performance | 125 | off | off | 0.052 / 0.054 |
| Balanced | 133 | 0.062 / 0.063 | off | 0.103 / 0.103 |
| Quality | 131 | 0.062 / 0.063 | 0.131 / 0.133 | 0.103 / 0.104 |

These are individual GPU intervals. They exclude capture, the history copy, queue waits, presentation and panel response. Input-only refreshes can reuse masks and fill. The color-changing window has no game camera motion and did not produce a calibration lock. Smaller-window tests included a resize, Intel UHD direct RTV, all three NVIDIA compute-copy presets and forced scRGB. A forced scRGB path does not establish HDR display accuracy.

Live game feel, end-to-end user input latency, real LSFG 2×/3× output and visual quality on complex translucent HUDs remain unmeasured in this pass. The numbers here should not replace the game benchmarks. Use the [benchmark guide](BENCHMARKING.md) for matched game runs.
