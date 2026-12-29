# Benchmarking Pixel-Step Latency

This guide explains how Open Reflex measures real-world latency and what each tool can and cannot claim.

## Comparing the Three Measurement Methods

| Method | What It Measures | Includes Game / Input / DWM? | Includes Scanout & Panel GtG? | Use It For |
|---|---|---|---|---|
| `bench_dxgi_step` (`tests/bench_dxgi_step.cpp`) | QPC time from `SendInput(MOUSEEVENTF_MOVE)` to first horizontal pixel shift `>= min-shift` in DXGI Desktop Duplication | Yes (same path for Frame Warp OFF and ON) | No (stops at composited desktop framebuffer) | Apples-to-apples A/B testing of live apps and overlays |
| `warplab` (external DX12 harness) | Synthetic DX12 provider render loop, fences, GPU warp time, and visual parity against reference frames | No (synthetic camera/input) | No | Provider correctness, shader regression, and GPU cost |
| High-speed camera / photodiode | Physical LED/button click to panel photon change | Yes | Yes (USB polling, display scanout, overdrive, GtG) | True end-to-end click-to-photon claims |

**Honest caveat:** Desktop Duplication captures the composited frame before display scanout and pixel response. Never report `bench_dxgi_step` numbers as full click-to-photon latency.

## Running `bench_dxgi_step`

Target a running, non-minimized game window:

```powershell
# Baseline (Frame Warp OFF)
.\build\bench_dxgi_step.exe --window "ULTRAKILL" --label off `
    --trials 20 --warmup 2 --step-dx 40 --hold-ms 180 --settle-ms 120 `
    --csv build\bench_off.csv --json build\bench_off.json

# Frame Warp ON (overlay MUST be launched with --allow-capture!)
.\build\bench_dxgi_step.exe --window "ULTRAKILL" --label on_vrr `
    --trials 20 --warmup 2 --step-dx 40 --hold-ms 180 --settle-ms 120 `
    --csv build\bench_on.csv --json build\bench_on.json
```

> **Important:** `open-framewarp-overlay.exe` enables `WDA_EXCLUDEFROMCAPTURE` by default so WGC does not recursively capture the overlay. When measuring it with `bench_dxgi_step`, pass `--allow-capture` to the overlay—otherwise Desktop Duplication sees only the unwarped game behind it.

### Key Flags

- `--window <substring>`: case-insensitive visible window title match.
- `--label <name>`: run tag printed in summary, CSV, and JSON.
- `--trials <N>`: measured alternating `±step-dx` impulses (default `20`).
- `--warmup <N>`: unrecorded warmup steps before trial `0` (default `2`). Use `--warmup 0` to intentionally inspect cold-start latency.
- `--step-dx <px>`: relative horizontal mouse impulse (default `40`).
- `--hold-ms <ms>`: pre-step hold and baseline capture window (default `180`).
- `--settle-ms <ms>`: post-first-move watch window for `peak_shift_px` and `settle` (default `120`).
- `--min-shift <px>`: minimum horizontal shift magnitude to trigger detection (default `4`).
- `--timeout-ms <ms>`: max wait for the first pixel shift per trial (default `400`).
- `--csv <path>` / `--json <path>`: structured outputs for A/B diffing.
- `--no-focus`: skip `SetForegroundWindow`.

Exit code `77` indicates an honest skip (no `--window`, target missing/minimized, or `IDXGIOutputDuplication` unavailable under headless/RDP/session lock).

## Cold Trial 0 vs. Warm Steady-State

First-frame pipeline/PSO/cache warmup can produce a large outlier on trial `0`. For example, in the recorded ULTRAKILL runs under `build/uk_bench/`:

- `final_off.log` (vanilla, 20/20 valid): `p50=15.37ms`, `p95=21.51ms`, `min=14.91ms`, `max=21.71ms` (`trial 0 = 15.10ms`).
- `final_on_vrr.log` (overlay + VRR144 pacing, 20/20 valid): `p50=5.21ms`, `p95=12.19ms`, `min=2.59ms`, `max=40.83ms` (**`trial 0 = 40.83ms` cold outlier**, trials 1–19 were `2.59–12.19ms`).
- `final_on_uncap.log` (overlay uncapped, 20/20 valid): `p50=18.17ms`, `p95=24.07ms`, `min=4.56ms`, `max=50.65ms`.

`bench_dxgi_step` reports both overall stats (`mean`, `p50`, `p95`, `p99`, `min`, `max`) and separated `cold_trial0_ms` vs `warm` (`mean`, `p50`, `p95`, `max` excluding trial `0`) so startup spikes never hide steady-state behavior or get silently dropped.

## Practical Caveats

- **Low-contrast / flat ROIs:** Aim at a textured horizontal band (the tool samples `y` in `[0.22H, 0.42H]` of the target window to avoid crosshairs and bottom HUDs). Flat skies or menus trigger `[low-contrast]` warnings.
- **Mouse acceleration & raw input:** Keep in-game sensitivity and FOV identical between OFF and ON runs. `bench_dxgi_step` balances net sent mouse counts back to zero on exit.
- **HDR / scRGB & exclusive fullscreen:** `bench_dxgi_step` matches the staging texture to the DXGI output format (`B8G8R8A8`, `R8G8B8A8`, `R10G10B10A2`, `R16G16B16A16_FLOAT`). Exclusive fullscreen or session locks can trigger `DXGI_ERROR_ACCESS_LOST` or skip (`77`).
- **Release packaging:** Build the overlay with `-DOPEN_REFLEX_BUILD_OVERLAY=ON` and run `scripts/package_overlay.ps1` to generate `build/open-framewarp-overlay-win64.zip` with `SHA256SUMS.txt`.
