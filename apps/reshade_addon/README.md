# Open Framewarp for ReShade

Copy both `open_framewarp.addon64` and `open_framewarp_input.dll` into a single-player DX12 game's directory alongside the full add-on build of ReShade. The add-on embeds its shader.

The small input DLL observes the game window's message thread without replacing its window procedure or changing raw input registration. It stays mapped until process exit so pending Windows callbacks can finish safely. Exit the game before updating the files. A game that consumes all input through buffered reads may not expose relative mouse reports to the observer.

Press **F8** to toggle reprojection. Press **F9** to start sensitivity calibration, make one full horizontal turn, then press **F9** again. The bracket keys adjust vertical field of view. **F10** switches mouse tracking modes. Minus and equals adjust delay or decay. Settings are saved in `open_framewarp.ini`.

The supported Control DX12 renderer keeps the native field of view and the HUD and crosshair at their original screen positions. Fast turns get less correction, and the correction fades near the image edges. Control uses its native frame when the add-on cannot identify the expected 10-bit render passes.

Other DX12 games use full-frame rotation within a fixed 4% zoom, which can move composited HUD elements.

## Optional Settings (`open_framewarp.ini`)

- `GenericDepthCapture=1` (default `0`, non-Control DX12 only): enables opt-in depth buffer detection (`clear_depth_stencil_view` per-resource Reverse-Z / Standard-Z / Ambiguous tracking, shadow-cascade square-map filtering, aspect-matched draw/vertex scoring, typeless copy + depth-plane SRV creation on exit from depth-write via `barrier`, plane-0-only `CopyTextureRegion` barriers for dual-plane `D24S8`/`D32S8` so stencil subresource states are untouched, and automatic rotation-only fallback when depth is MSAA, missing, `Ambiguous`, or resized). When built with `OPEN_REFLEX_HAS_GENERIC_DEPTH_WARP`, the captured depth-plane SRV feeds `generic_depth_warp.hlsl` (near-field foreground lock, 2×2 disocclusion cliff guard, NaN/Inf fallback, and clean pure-rotation fallback when polarity is unknown).

## Known Limitations

- Translucent HUD elements blended over a moving background cannot be separated from color history alone (`static_hud.hlsli` only locks opaque static pixels adjacent to moving pixels; it scales stability tolerances for HDR/scRGB values `> 1.0` and guards against NaN/Inf). Use Control's separate scene/HUD capture path for true translucent HUD preservation.
- `open_framewarp_input.dll` stays pinned until process exit so already-dispatched USER32 hook callbacks remain valid after unhook or add-on unload.

## Manual Live ReShade Unload & Verification Fixture Steps

Automated coverage in `tests/test_input_observer.cpp` verifies invalid HWNDs, null/zero drains, cross-thread install and installer exit, subclass coexistence, focus transitions, synthetic null `WM_INPUT`, 2,000-event alternating bursts, ring overflow recovery, 10 `LoadLibraryW`/`FreeLibrary` cycles, and 10 cross-thread `DestroyWindow` races. Before deploying updates to any game (never overwrite an existing Control installation), run these live fixtures against an isolated DX12 test directory:

1. **Isolated ReShade unload/reload fixture**: copy a standalone DX12 sample (e.g., a minimal D3D12 swapchain app), ReShade full add-on build (`dxgi.dll`), `open_framewarp.addon64`, and `open_framewarp_input.dll` into a scratch folder. Launch, move the mouse until `received relative mouse movement` appears in `ReShade.log`, open the ReShade overlay, disable/unload the add-on (or press reload), confirm no crash or hang and that `open_framewarp_input.dll` callbacks stay inert, then re-enable and exit cleanly.
2. **Swapchain resize & device-loss check**: toggle fullscreen/windowed and resize the test window repeatedly while moving the mouse; confirm `ReShade.log` reports no D3D12 debug-layer errors, fence errors, or stale resource barriers.
3. **Physical `WM_INPUT` & F8 hitch check**: move a high-polling-rate mouse (1–8 kHz) during gameplay and across an intentional frame hitch; verify F8 toggles cleanly once per press and does not double-toggle while held across a >75 ms hitch.
4. **Opt-in generic depth capture check (non-Control DX12)**: set `GenericDepthCapture=1` in `open_framewarp.ini`, enable the D3D12 debug layer if available, and confirm `ReShade.log` reports the expected depth resolution, DXGI/SRV format, and `Reverse-Z`/`Standard-Z` polarity (or cleanly logs `rotation-only fallback` when MSAA or no depth is present).
5. **Control 10-bit regression check (separate copy only)**: verify HUD/crosshair stay locked on `Control_DX12.exe` with `GenericDepthCapture=0` and no regressions in `missedControlFrames` warnings.
