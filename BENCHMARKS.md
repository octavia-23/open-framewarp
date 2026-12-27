# Open Reflex Benchmarks

Measured results collected on real hardware, strictly separating live end-to-end game runs, black-box runtime comparisons, and GPU micro-benchmarks.

> **Methodology caveat:** Live latency numbers below measure **camera-rotation pixel-step latency** via external Desktop Duplication (`IDXGIOutputDuplication`, QPC delta from `SendInput(±dx)` to the first `≥4 px` horizontal shift using `LastPresentTime`). They **do not** include physical USB mouse polling, monitor pixel response time (GtG), or click/shoot latency — Frame Warp itself only reduces camera-look latency, not click-to-photon latency.

## Test System

- **GPU:** NVIDIA GeForce RTX 4050 Laptop GPU (secondary iGPU checks on Intel UHD Graphics)
- **Driver / SDK:** NVIDIA 621.47, Vulkan 1.4.357 (Intel UHD 1.3.280)
- **Display:** `1920×1080`, `144 Hz` (125% Windows DPI scaling)
- **Tool:** `bench_dxgi_step` (`tests/bench_dxgi_step.cpp`, promoted from `build/uk_bench/dxgi_step_bench.cpp`)

---

## 1. Lossless Scaling LSFG3 (2× & 3×) + Open Reflex Overlay

**Setup:** GZDoom 4.14.2 (`Freedoom: Phase 2` MAP01, `1920×1080` borderless, Vulkan backend) capped at **`35 FPS`** (`vid_maxfps 35`, GZDoom's floor), `stepDx=60`, `holdMs=250`, `settleMs=150`, native shift **`±69.0 px`**. Lossless Scaling (`LSFG3`, `FIXED`, `MaxFrameLatency=1`, `QueueTarget=1`, **`CaptureApi=WGC`**, `ScalingType=Off`, `DrawFps=true`). Overlay run with `--follow-lsfg --fov 73.7 --overscan 1.04 --delay-locked --allow-capture --no-config`.

> **Key discovery:** Under `CaptureApi=DXGI`, Lossless Scaling's output window (`cls='LosslessScaling'`, `title=''`, `WS_EX_NOACTIVATE`) sets `WDA_EXCLUDEFROMCAPTURE` (`0x11`), hiding it from WGC, `CopyFromScreen`, and Desktop Duplication. Switching LSFG's Capture API to **`WGC`** keeps `aff=0` even in fullscreen borderless, letting `--follow-lsfg` capture LSFG's generated frames directly while keeping focus, minimize, and INI profiles keyed on the game window.

### 16-trial apples-to-apples matrix (`16/16 valid` every run, `sens=0.091`)

| Condition | Display FPS | `p50` | `mean` | `p95` | `min` / `max` | Shift (1st / peak) | Delta vs Warp OFF (`p50`) |
| --- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`BASE_35_OFF`** | `35` | `21.12 ms` | `21.29 ms` | `22.36 ms` | `20.11` / `22.36` | `69.0` / `69.0 px` | — |
| **`BASE_35_WARP`** (`delay=28 ms`) | `35` | **`3.83 ms`** | `5.92 ms` | `14.79 ms` | `2.95` / `14.79` | `80.0` / `89.2 px` | **`-17.29 ms` (`-81.9%`)** |
| **`LSFG_2X_OFF`** (`35/70` verified) | `70` | `59.56 ms` | `69.39 ms` | `87.29 ms` | `52.07` / `87.29` | `37.0` / `69.0 px` | — |
| **`LSFG_2X_WARP`** (`delay=55 ms`) | `70` | **`12.92 ms`** | `15.35 ms` | `34.38 ms` | `4.81` / `34.38` | `80.0` / `108.0 px` | **`-46.64 ms` (`-78.3%`)** |
| **`LSFG_3X_OFF`** (`35/104` verified) | `104` | `143.94 ms` | `135.05 ms` | `146.25 ms` | `104.01` / `146.25` | `46.4` / `69.0 px` | — |
| **`LSFG_3X_WARP`** (`delay=75 ms`) | `104` | **`29.10 ms`** | `29.56 ms` | `41.51 ms` | `2.28` / `41.51` | `80.0` / `80.0 px` | **`-114.84 ms` (`-79.8%`)** |

*Note: `sens=0.091` slightly over-rotated (`80 px` vs `69 px`), and `delay=55 ms` on `LSFG_2X_WARP` was below LSFG 2×'s real ~60–70 ms delay (causing a mild `108 px` peak double-count when the real frame arrived).*

### Sensitivity- & delay-matched confirmation (`12/12 valid`, `sens=0.078`, flushed `--smoke 12` logs)

Both runs confirmed `[lsfg] Attached to Lossless Scaling output window (aff=0)` and `clean exit`.

| Condition | Overlay FPS | `p50` | `mean` | `min` / `max` | Shift (1st / peak) | Delta vs Warp OFF (`p50`) |
| --- | :---: | :---: | :---: | :---: | :---: | :---: |
| **`CHECK_LSFG_2X`** (`delay=70 ms`) | `48–59` | **`20.03 ms`** | `22.63 ms` | `6.63` / `39.52` | `64.5` / `78.7 px` | **`-39.53 ms` (`-66.4%`)** |
| **`CHECK_LSFG_3X`** (`delay=135 ms`) | `57–65` | **`27.72 ms`** | `29.95 ms` | `10.45` / `41.02` | `64.5` / `65.2 px` | **`-116.22 ms` (`-80.7%`)** |

- `CHECK_LSFG_3X` achieved **zero double-count overshoot** (`64.5` / `65.2 px` vs `69.0 px` native).
- **Honest trade-off:** Because coarse-idle `WaitForSingleObject` sleeps near `50–65 Hz` (and LSFG3 optical flow + WGC + DX12 overlay + Desktop Duplication all share the same laptop GPU), overlay presentation dropped from `70`/`104 fps` to **`48–65 fps`** during these runs. Latency dropped sharply (`-66%` to `-81%`), but full-rate output pacing under heavy LSFG remains an open optimization target.

---

## 2. High-FPS Live Game: ULTRAKILL (`1920×1080`, `144 Hz`)

Measured identically via `IDXGIOutputDuplication` (`±40 px`, `20/20 valid` per run, `fmt=87`).

### Clean back-to-back ABBA repeatability (`holdMs=300`, exact same spot, current build)

Overlay flags: `--window ULTRAKILL --overscan 1.04 --sens 0.10 --fov 70 --delay-locked --delay-ms 18 --vrr-hz 144 --precise-pacing --allow-capture --no-config --smoke 15`.

| Run | `cold_trial0` | `p50` | `mean` | `p95` | `min` / `max` | Shift (1st / peak) | Delta vs paired OFF (`p50`) |
| --- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`UK_B2B_OFF_1`** (vanilla) | `21.70 ms` | `21.61 ms` | `20.16 ms` | `22.31 ms` | `15.14` / `22.36` | `131.8` / `135.0 px` | — |
| **`UK_B2B_ON_1`** (overlay) | **`4.97 ms`** | **`8.36 ms`** | **`8.68 ms`** | **`14.33 ms`** | **`4.85` / `14.76`** | `70.3` / `134.2 px` | **`-13.25 ms` (`-61.3%`)** |
| **`UK_B2B_ON_2`** (overlay) | **`9.25 ms`** | **`9.37 ms`** | **`9.38 ms`** | **`12.46 ms`** | **`5.02` / `13.03`** | `70.6` / `133.5 px` | **`-11.46 ms` (`-55.0%`)** |
| **`UK_B2B_OFF_2`** (vanilla) | `21.66 ms` | `20.83 ms` | `18.72 ms` | `21.88 ms` | `14.99` / `22.05` | `130.4` / `135.2 px` | — |

- Across all 40 warped trials (`UK_B2B_ON_1` + `ON_2`), **even the slowest warped frame (`14.76 ms`) beat the fastest vanilla frame (`14.99 ms`)**, with zero cold trial-0 outlier (`4.97 ms` / `9.25 ms`, overlay steady at `63–66 fps` idle / `~135 fps` capture).
- Combined mean across the ABBA pair: **`21.22 ms → 8.86 ms` p50 (`-12.36 ms` / `-58.2%`)**.

### Earlier `holdMs=180` A/B: why coarse idle waits beat a high-res waitable timer

| Run | Overlay FPS | `cold_trial0` | `p50` | `mean` | `p95` | `min` / `max` |
| --- | :---: | :---: | :---: | :---: | :---: | :---: |
| **`POLISH_OFF`** (vanilla) | — | `16.34 ms` | **`16.31 ms`** | `17.72 ms` | `22.35 ms` | `15.34` / `22.42` |
| **`POLISH_ON_AUTOHZ`** (`paceTimer`, before fix) | `90–112` | `13.20 ms` | `20.60 ms` | `20.12 ms` | `23.95 ms` | `9.04` / `24.76` |
| **`POLISH_ON_EXACT`** (`paceTimer`, before fix) | `90–112` | `22.54 ms` | `21.88 ms` | `20.84 ms` | `24.83 ms` | `6.91` / `29.65` |
| **`POLISH_AB_WFSO`** (`WaitForSingleObject`, fixed) | `65` idle → `123.5` active | **`11.75 ms`** | **`12.96 ms`** | **`13.78 ms`** | **`20.04 ms`** | **`4.11` / `22.08`** |

A controlled `vrr-hz` sweep with `paceTimer` confirmed monotonic DWM flip-queue buildup: `60 Hz → 10.62 ms`, `72 Hz → 15.45 ms`, `100 Hz → 18.27 ms`, `144 Hz → 21.88 ms`. Restoring coarse `WaitForSingleObject(inputEvent, waitMs)` keeps DWM's queue empty while `WM_INPUT` wakes immediately (`<50 µs`) on mouse motion, and `RotOverlayDx12::warmup()` cut the earlier cold trial-0 outlier from **`40.83 ms` → `4.97–9.25 ms`**.

### Earlier `FINAL_*` reference run (`1b5351f`, `holdMs=300`, `20/20 valid`)

| Run | `p50` | `mean` | `p95` | `min` / `max` | Delta vs `FINAL_OFF` (`p50`) |
| --- | :---: | :---: | :---: | :---: | :---: |
| **`FINAL_OFF`** (vanilla) | `15.37 ms` | `17.10 ms` | `21.51 ms` | `14.91` / `21.71` | — |
| **`FINAL_ON_VRR144`** (`WaitForSingleObject`) | **`5.21 ms`** | **`7.76 ms`** | **`12.19 ms`** | **`2.59` / `40.83`** *(trial 0 cold)* | **`-10.16 ms` (`-66.1%`)** |
| **`FINAL_ON_UNCAPPED`** (`--max-fps 0`) | `18.17 ms` | `17.41 ms` | `24.07 ms` | `4.56` / — | `+2.80 ms` (fills DWM queue) |

*(An independent 16-trial repeatability run measured `15.14 ms → 6.14 ms` p50, `-9.00 ms` / `-59.4%`.)*

---

## 3. Black-Box Kernel Comparison vs Official `nvngx_latewarp.dll`

Strictly black-box runtime comparisons (no proprietary binary inspection or redistribution).

| Benchmark | Open Reflex | `nvngx_latewarp.dll` |
| --- | :---: | :---: |
| **`warplab --selftest --openreflex`** (`1280×720`, `vs truth B`, lower = better) | **`4.00`** *(Dec 26; `4.04` earlier)* | `4.93` |
| **`warplab` GPU warp cost** (`1280×720`) | **`0.140 ms`** *(down from `0.990 ms`)* | — |
| **`warplab --smoke --openreflex`** (`1600×900`, `20 scene → 480 presented FPS`) | **`106.8–107.7 ms → 0.26–0.49 ms`** (`2,880/2,880` OK) | — |
| **`bench_vs_ngx` 720p `4deg_parallax`** (`time` / `Full MAE`) | **`0.1270 ms` / `7.33`** | `0.1548 ms` / `9.86` |
| **`bench_vs_ngx` 1080p `4deg_parallax`** (`time` / `Full MAE`) | **`0.3479 ms` / `7.45`** | `0.3814 ms` / `9.81` |
| **`bench_vs_ngx` 4K `4deg_parallax`** (`time` / `Full MAE` / `Int MAE`) | **`1.7635 ms` / `7.61` / `1.59`** | `2.2302 ms` / `9.70` / `3.67` |

*(4K `OR_Inpaint` snapshot: **1.26× faster** and **2.3× lower interior MAE** than `nvngx_latewarp.dll` on the same synthetic scene.)*

---

## 4. Core Shader, Pacer & Fixture Benchmarks

| Suite / Backend | Result |
| --- | --- |
| **DX12 `NeighborInpaint`** (`cardSteps[4]={1,5,15,40}`, RTX 4050 64-bit) | `0.3188 ms →` **`0.1441 ms`** (`res` `2.96×` faster; temporal `114.30–122.82 µs`) |
| **DX12 `NeighborInpaint`** (Intel UHD, forced 32-bit fallback) | `4.07 ms →` **`2.46–2.55 ms`** (`3,217/0` assertions on 64/32/iGPU) |
| **Vulkan `NeighborInpaint`** (RTX 4050) | `0.275 ms →` **`0.138 ms`** (`1,784/0` assertions) |
| **`bench_dx12_pacer`** (RTX 4050 & Intel UHD, `Q<=1`) | **`-42%` to `-53%` p95 latency** vs uncapped (`94–99.6%` GPU util, `0` resets) |
| **`test_optiscaler_bridge_vk`** (RTX 4050, ABI v2) | **`62/0`** (`parity64=0`, 4-slot pipeline, resize drain, 16 `discardSlot()` cycles) |
| **`test_feature15_fixture`** (R8 subrect + GPU dual jitter) | **RTX 4050 `593/0`**, **Intel UHD `592/0`** (`0` atlas mismatches, `0` jitter MAE) |
| **`open-framewarp-overlay --selftest`** | **`164/0`** (Test 6 delay err `0.0007–0.054 ms`, Test 9 auto-sens err `0.57–0.58%`) |

---

## 5. Honest Comparison vs Official NVIDIA Reflex 2

- **Headline numbers:** Official NVIDIA Reflex 2 cites **up to ~74–75% lower system latency** (Reflex 1 render-queue reduction + Frame Warp, hardware-measured in supported games such as *THE FINALS*). Our **66–82%** figures measure **camera-rotation pixel-step latency** on a high-lag 35 FPS + LSFG 2×/3× stack — higher baseline lag yields a larger percentage drop, and neither Frame Warp nor this overlay lowers click-to-photon latency by itself.
- **Where official Reflex 2 still wins:** native engine access (exact camera, depth, UI mask, jitter, zero HUD shift), driver-level Reflex 1 `Sleep` pacing for click latency, AAA-tuned hole filling, and minimal frame-pacing overhead.
- **Where Open Reflex wins today:** works across **NVIDIA, AMD, Intel, Qualcomm Adreno, and Arm Mali**, runs in any Borderless Windowed game today (including **Lossless Scaling 2×/3×** via `--follow-lsfg`), and is MIT-licensed with zero proprietary runtime DLLs.

## Not Yet Verified

- Live DX12/Vulkan AAA titles with native FG/MFG using the OptiScaler bridge (`open-reflex-optiscaler-win64-r8.zip`).
- Physical photodiode / high-speed camera mouse-to-photon latency and high-rate USB mouse firmware tests.
- Real HDR monitor transitions in live games, Linux/Proton/Flatpak runtime, and physical Android/Winlator devices.
