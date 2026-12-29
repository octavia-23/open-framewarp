# open-framewarp-overlay

A lightweight, **zero-injection** pure-rotation Frame Warp overlay for Windows 10/11. It uses Windows Graphics Capture (`WGC`), raw mouse input (`WM_INPUT`), and a DirectX 12 flip-model transparent overlay—never injecting DLLs or hooking game processes.

> **Tip:** Set your game to **Borderless Windowed** mode for the lowest latency and cleanest capture. The overlay automatically hides itself when a cursor/menu is visible or when you alt-tab away.

## Quickstart

1. Launch your game in **Borderless Windowed** mode.
2. Double-click `open-framewarp-overlay.exe` (or run it from a terminal).
3. Pick your game's number from the interactive window list and press **Enter**.
4. Play! Your monitor's refresh rate is detected automatically to keep DWM's frame queue empty out of the box.

## Rendering presets

Start with `open-framewarp-overlay.exe --window "Game Title" --preset balanced --auto-delay`.

| Preset | Sampling | Extra work on each distinct capture |
|---|---|---|
| `performance` (default) | Bilinear | Single warp, no reconstruction passes |
| `balanced` | Five-tap Catmull-Rom | Scene continuity check and temporal HUD confidence |
| `quality` | Five-tap Catmull-Rom | Balanced plus reprojected history and multiresolution pull-push fill |

Use `--sampling linear` or `--sampling cubic` to override the filter. The independent `--static-hud` classifier remains available in performance mode. Balanced and quality use the temporal mask instead. HUD confidence increases when a pixel stays stable during a turn while nearby pixels change. Animated text, translucent panels and weapons may still move. Quality uses the previous capture where camera motion predicts valid coverage and fills residual holes from coarser scales. Fast moving objects can leave stale edges. Use balanced if that happens.

The default edge budget allows projected corners to extend up to 6% beyond each screen edge. The overlay smoothly reduces large combined yaw and pitch corrections near the limit. A lower budget trades some correction for less stretching. `--edge-budget 0` disables this limit. The independent `--max-warp-deg` cap still applies. `--black-borders` takes precedence over filling.

## Timing and diagnostics

With `--auto-delay`, make a few varied turns and reversals. The solver rejects ambiguous constant-speed motion. After lock, each captured image keeps its own mouse baseline until the next image arrives. The status shows the age of the last reliable solve. In monitor mode the solver sleeps for a second between bursts, then checks for drift. Changes in capture cadence, persistent disagreement or stale evidence restart acquisition. Manual `--delay-locked` keeps a rolling window. The default leaky tracker needs no delay calibration.

Use `--view split` to compare the original left half with the corrected right half. `--view hud` displays confidence, `--view edges` marks exposed pixels in orange and `--view fill` shows the expanded reconstruction. HUD and fill views activate their respective passes even in performance mode. Return to `--view normal` for measurements.

`--debug-probe` reports asynchronous GPU timestamps for the mask, fill, warp and luma probe in milliseconds at p50, p95 and p99. Skipped passes have near-zero times. The GPU intervals exclude presentation, scanout and the compute path's final backbuffer copy. Capture age at Present return and DXGI display timing are separate. Use `--smoke 3 --window "Test Window"` for a timed capture test that bypasses the usual cursor and focus pause.

## Hotkeys

| Key | Action |
|---|---|
| `F7` | Cycle normal, split, HUD, edges and fill views |
| `F8` | Toggle warp ON / OFF |
| `F9` | Toggle center crosshair lock |
| `F10` | Switch between **leaky** and **delay-locked** mode |
| `F11` | Toggle **auto-delay** optical-flow estimation (enables delay-locked) |
| `F12` | Start / finish **360° sensitivity calibration** (press `Esc` to cancel) |
| `[` / `]` | Decrease / increase vertical FOV by 5° |
| `-` / `=` | Decrease / increase delay or decay by 5 ms |
| `Ctrl+C` or `Ctrl+Shift+Q` | Quit cleanly |

## Calibrating Sensitivity (`F12`)

For the most accurate rotation warp, match the overlay's `deg/count` to your in-game mouse sensitivity once per game:

1. Stand in-game facing a sharp vertical landmark (doorframe, corner, pillar).
2. Press **`F12`** to start counting raw horizontal mouse counts.
3. Rotate **exactly 360°** back to the exact same landmark.
4. Press **`F12`** again. The overlay computes `360 / counts`, applies it immediately, and saves it to that game's INI profile.

Press **`Esc`** at any time before the second `F12` to cancel.

Alternatively, enable `--auto-delay --auto-sens` to let the overlay estimate both delay and horizontal yaw sensitivity automatically while you play (the status line also prints `suggestSens=<value>` when `--auto-delay` detects a large mismatch).

## Per-Game INI Profiles

Settings are stored in **`open-framewarp-overlay.ini`** next to `open-framewarp-overlay.exe`.

- Sections are keyed by the game's lowercase executable basename (e.g. `[ultrakill.exe]`), falling back to the sanitized window title.
- Saved keys: `fov`, `sens`, `delayMs`, `delayLocked`, `vrrHz`, `overscan`, `staticHud`, `invertY`, `maxWarpDeg`, `preset`, `cubic`, `edgeBudget` (percent). Pass `--auto-delay` each launch to enable calibration.
- **Precedence:** CLI flags always override INI values, which override built-in defaults.
- Profiles are written atomically (temp file + flush + replace) so other game sections and your comments are always preserved.
- Use `--save` to persist your current CLI flags immediately, `--config <path>` to use a custom INI file, or `--no-config` to disable profile loading/saving.

## Useful Flags

```text
open-framewarp-overlay --window ULTRAKILL --auto-delay --auto-sens --save
open-framewarp-overlay --list-windows
open-framewarp-overlay --pick
open-framewarp-overlay --selftest
```

| Flag | Description |
|---|---|
| `--window <substr>` | Match a target window title directly |
| `--fov <deg>` | Vertical FOV (default `70`) |
| `--sens <deg/count>` | Degrees per raw mouse count (default `0.022`) |
| `--preset <name>` | performance, balanced or quality |
| `--edge-budget <percent>` | 0 to 12, default 6 |
| `--sampling <mode>` | linear or cubic |
| `--view <mode>` | normal, split, hud, edges or fill |
| `--auto-delay` | Optical-flow auto delay estimation (implies `--delay-locked`) |
| `--auto-sens` | Auto-apply yaw sensitivity estimate when auto-delay locks |
| `--delay-ms <ms>` | Delay-locked ring window (default `33`) |
| `--max-fps <N>` | Overlay FPS cap (`0` = uncapped; default auto VRR cap from monitor Hz) |
| `--vrr-hz <Hz>` | Override target monitor VRR ceiling Hz |
| `--overscan <factor>` | Zoom overscan `1.0..1.25` (default `1.02`) |
| `--static-hud` | Lock stable HUD pixels across three frames |
| `--invert-y` | Invert vertical pitch |
| `--max-warp-deg <deg>` | Maximum rotation warp angle clamp (default `12`) |
| `--allow-capture` | Opt-in: allow external screen recorders/benchmarks to capture the overlay |
| `--scrgb` / `--sdr` | Override automatic HDR desktop detection |
| `--debug-probe` | Print detailed latency and probe diagnostics |

## Troubleshooting

- **Overlay hides in menus / desktop:** This is intentional. Whenever the cursor is visible or the game loses focus, the overlay switches to `SW_HIDE` and stays 100% click-through while pausing delay/sensitivity estimation.
- **No frames captured / black screen:** Make sure the game is not minimized and switch from **Exclusive Fullscreen** to **Borderless Windowed**. DRM-protected windows cannot be captured by WGC.
- **Screen recorders don't see the overlay:** By default, `WDA_EXCLUDEFROMCAPTURE` hides the overlay from monitor capture. Pass `--allow-capture` only when running external capture benchmarks.
- **HDR / SDR toggled:** The overlay watches desktop color space and reinitializes automatically.
- **Wrong aspect or blurry scaling on high-DPI monitors:** The overlay enables Per-Monitor-V2 DPI awareness automatically and renders at physical pixels.
- **Verify your GPU/setup:** Run `open-framewarp-overlay --selftest` to test DX12 warp accuracy, mouse tracking, calibration math, INI persistence, and auto-delay/auto-sens estimation.
