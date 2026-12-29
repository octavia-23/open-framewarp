# Open Reflex bridge for OptiScaler (DX12 & Vulkan)

Drop-in latewarp bridge for the native standalone `Reprojection_Dx12` and `Reprojection_Vk` outputs in OptiScaler commit `7c1637024a855841db088d96e5eb40f22ab5317f`. Works on NVIDIA, AMD, and Intel GPUs with zero proprietary NVIDIA DLLs and **zero environment variables required**. Any frame Open Reflex declines falls back seamlessly to OptiScaler's native reprojection. [OptiScaler source](https://github.com/optiscaler/OptiScaler/tree/7c1637024a855841db088d96e5eb40f22ab5317f)

## Quick start (drop-in install)

1. Extract `open-reflex-optiscaler-win64.zip` into your game folder (next to the game `.exe`):
   ```text
   <game>\
     dxgi.dll                         (OptiScaler.dll renamed per game/API; see OptiScaler docs)
     open_latewarp_provider.dll       (DX12 provider)
     open_latewarp_provider_vk.dll    (Vulkan provider)
     shaders\latewarp_*.spv           (Vulkan SPIR-V shaders)
   ```
   You can also put the Open Reflex DLLs and `shaders\` inside `<game>\open_reflex\` — both paths are auto-discovered relative to `OptiScaler.dll`.
2. Copy the settings from [OptiScaler-openreflex.ini.example](OptiScaler-openreflex.ini.example) into `OptiScaler.ini` (or select **Reprojection** output in the OptiScaler overlay menu with `Source=camera`, `CameraTranslation=full`, `CameraWaitMs=0`).
3. Launch the game and check `OptiScaler.log` for the `OpenReflex [DX12]` or `OpenReflex [VK ...]` load line.

### Optional environment variable overrides

Auto-discovery is the default. Set these only if you keep provider files in a custom folder:
- **DX12**: `OPEN_REFLEX_OPTISCALER_DLL` — path to `open_latewarp_provider.dll` (relative paths are normalized).
- **Vulkan**: `OPEN_REFLEX_OPTISCALER_VK_DLL` — path to `open_latewarp_provider_vk.dll`.
- **Vulkan shaders**: `OPEN_REFLEX_OPTISCALER_VK_SPV_DIR` — folder containing default (RGBA16F) `latewarp_gather.comp.spv` plus either the 64-bit pair (`latewarp_scatter.comp.spv`, `latewarp_resolve.comp.spv`) or the 32-bit fallback trio (`latewarp_scatter32_depth.comp.spv`, `latewarp_scatter32_coord.comp.spv`, `latewarp_resolve32.comp.spv`).

## Reading the diagnostic logs

Both bridges emit one-line status logs on load, on every active/fallback transition, and every 300 frames:

```text
OpenReflex [DX12]: loaded C:\Game\open_latewarp_provider.dll (auto-discovered)
OpenReflex [DX12 HDR-FP16]: state=active applied=298/300 top_fallback=cameraSeqMismatch(2)
OpenReflex [VK 64-bit SDR]: state=active applied=300/300 top_fallback=none(0)
```

| `top_fallback` reason | Meaning |
|---|---|
| `generatedFrame` | Interpolated/generated FG frame (handled by native OptiScaler Reprojection). |
| `cameraHeld` | DX12 GPU camera gate wait is active (`CameraWaitMs` > 0 or `auto`). Set `CameraWaitMs=0` if you want Open Reflex on every eligible frame. |
| `noNewerCamera` | No camera snapshot newer than the rendered frame is available yet. |
| `cameraSeqMismatch` | Live camera ticked more than 1 sequence ahead of `RenderedCameraSeq`; intentionally deferred to native Reprojection to match `TargetCameraSeq = Next(rendered)`. |
| `notCameraLatch` | `Source=mouse` or auto-switched away from game camera. |
| `noDepthWarp` / `orbitCamera` | Rotation-only or 3rd-person orbit camera (handled natively). |
| `noHudless` / `noDepth` | Required frame resource not tagged this frame (check `FGInput` / Hudfix). |
| `subrect` | Cropped DRS subrect (`left`/`top` != 0 or extent mismatch). |
| `badBasisOrHandedness` / `rotationTooLarge` / `moveTooLarge` | Safety guard rejected degenerate, flipped, >35°, or teleport camera delta. |
| `formatUnsupported` / `aliasing` / `nonFiniteMatrix` | Surface format, encoding, view alias, or NaN/Inf rejected safely. |
| `ringFull` / `slotBusy` / `drainOrResize` / `resizeBlocked` | All 4 fenced slots busy or resize drain did not complete cleanly. |
| `providerError` / `submitFailed` / `signalFailed` | Provider evaluation or queue submit error; safe fallback or fence recovery executed. |

## Troubleshooting

| Symptom | Fix |
|---|---|
| Log says `not found (searched: ...)` | Put `open_latewarp_provider{,_vk}.dll` (and `shaders\`) directly beside `OptiScaler.dll` or inside `open_reflex\`. |
| Mostly `top_fallback=cameraHeld` on DX12 | Set `CameraWaitMs=0` under `[Reprojection]` in `OptiScaler.ini`. |
| Mostly `top_fallback=noHudless` | Enable Hudfix when using `FGInput=upscaler`, or use a game/FG input that supplies HUD-less color. |
| Double/warped HUD | Set `DrawUIOverFG=true` and match `UIPremultipliedAlpha` (`true` for premultiplied, `false` for straight alpha). |
| Vulkan always shows `32-bit` | Expected if your GPU/driver lacks `shaderBufferInt64Atomics` or the 64-bit `.spv` pair is omitted. |
| Vulkan `submitFailed` in log | `RecoverUnsignaledFence()` recreates the failed slot fence in signaled state to prevent 1 s stalls. |

## DX12 & Vulkan technical details

- **DX12 (`optiscaler_bridge.hpp`, `Reprojection_Dx12`)**:
  - **4-slot fenced ring (`kFrameSlots = 4`)** matching OptiScaler `BUFFER_COUNT` (<= provider's 8-slot ring). Each slot owns its allocator, command list, `output`, `backbufferCopy`, retained input `ComPtr`s, provider token, and fence value.
  - **Resize / HDR↔SDR drain**: `ensureBuffers()` drains and retires every busy slot before destroying the old provider or swapping textures, checks `D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE`, allocates replacements before committing, and leaves live resources intact if drain fails.
  - **Error & device-removal safety**: discards valid tokens on `evaluate() != 0` and `cmd->Close()` failure; tracks `unsignaledFence` on `queue->Signal()` failure (returns `true` to prevent double-warping since `ExecuteCommandLists` already mutated the backbuffer); uses a bounded 5 s event wait and checks `GetDeviceRemovedReason()`.
  - **Formats & UI**: full-frame `R8G8B8A8_UNORM`, `B8G8R8A8_UNORM`, and linear `R16G16B16A16_FLOAT` backbuffers (`*_TYPELESS` `backbufferCopy` for SDR), validated depth SRV formats, optional `uiColorAlpha` + `OPEN_REFLEX_COLOR_UI_SRGB`, explicit `OPEN_REFLEX_COLOR_HUDLESS_SRGB`, rejects ambiguous `*_TYPELESS` on HDR, rejects aliasing and subrects, and skips redundant SRV barriers.
  - **Separate UI (`FGDrawUIOverFG`)**: snapshots `UIColor` under its own brief lock (avoiding a 4th nested shared lock) and defers `_renderUI->Dispatch` until Open Reflex declines the frame, preventing double-UI compositing.
- **Vulkan (`optiscaler_bridge_vk.hpp`, `Reprojection_Vk`)**:
  - **C ABI v2 integration**: loads `open_latewarp_provider_vk.dll` (`OPEN_REFLEX_PROVIDER_VK_ABI_VERSION 2u`) and records directly onto `Reprojection_Vk`'s `cmdBuffer`, reusing `CopyImage` sRGB alignment, `SHADER_READ_ONLY_OPTIMAL` barriers, and `vkCmdBlitImage`.
  - **Per-slot output & fence ownership (`kMaxSlots = 4`)**: `VK_FORMAT_R16G16B16A16_SFLOAT` (`STORAGE | TRANSFER_SRC`) output per `commandIndex` slot with explicit layout tracking (`UNDEFINED`/`TRANSFER_SRC_OPTIMAL` -> `GENERAL` -> `TRANSFER_SRC_OPTIMAL`). Retires right after `BeginCommandBuffer` waits on `_fence[commandIndex]`, discards on `vkEndCommandBuffer` or `vkQueueSubmit` failure, calls `vkEndCommandBuffer` on `CopyImage` failure, and resets after `vkDeviceWaitIdle` in `ReleaseSwapchainResources()`.
  - **Guards & fence recovery**: rejects view aliasing, non-finite matrices, bad handedness, subrects, and busy resize; `RecoverUnsignaledFence()` prevents the upstream 1 s hang after failed `vkQueueSubmit`.
  - **Automatic 64-bit / 32-bit selection**: queries `VkPhysicalDeviceVulkan12Features::shaderBufferInt64Atomics` (Vulkan 1.2+) and falls back to the universal 32-bit trio otherwise.

## FG / MFG audit notes

- **Generated / interpolated frames**: both bridges require `params.FakeFrame == FrameRendered`; generated/fake frames cleanly pass through to OptiScaler's native reprojection (`top_fallback=generatedFrame`).
- **Multi-update camera ticks**: `CameraLatch::readNewest()` is mutex-protected and tear-free. When the live camera advances >1 tick past `RenderedCameraSeq`, both bridges intentionally defer (`cameraSeqMismatch`) to match OptiScaler's `TargetCameraSeq = Next(rendered)` cadence invariant.
- **FSR / FFX callbacks (`framegen/ffx/`)**: `FSRFG_Dx12::PresentCallback` is disabled in upstream OptiScaler `7c16370` (`HasReprojection()` commented out) and lacks a retirement fence hook; `FSRFG_Vk` has no `PresentCallback` or `CameraLatch` integration in upstream `7c16370`.

## Building from source & packaging

Apply the patch to a clean OptiScaler checkout at `7c1637024a855841db088d96e5eb40f22ab5317f`:

```powershell
$patch = (Resolve-Path apps/optiscaler_bridge/optiscaler-7c16370.patch).Path
git -C $opti apply --check $patch
git -C $opti apply $patch
$bridge = Join-Path $opti 'OptiScaler/framegen/reprojection/OpenReflexBridge'
New-Item -ItemType Directory -Force (Join-Path $bridge 'open_reflex')
Copy-Item apps/optiscaler_bridge/optiscaler_bridge.hpp $bridge
Copy-Item apps/optiscaler_bridge/optiscaler_bridge_vk.hpp $bridge
Copy-Item include/open_reflex/latewarp_provider.h (Join-Path $bridge 'open_reflex')
Copy-Item include/open_reflex/latewarp_provider_vk.h (Join-Path $bridge 'open_reflex')
```

Bundle the drop-in zip after building Open Reflex and OptiScaler:

```powershell
.\apps\optiscaler_bridge\package_bundle.ps1
# Or without OptiScaler.dll:
.\apps\optiscaler_bridge\package_bundle.ps1 -AllowMissingOptiScaler
```

## Verified build & test status

- **MSVC Release x64 build** (verified post-polish):
  - `MSBuild.exe refs/OptiScaler-upstream/OptiScaler.sln /t:OptiScaler /p:Configuration=Release /p:Platform=x64 /p:PlatformToolset=v145 /m /nologo /v:minimal` -> exit `0`, 0 errors, 0 warnings in `Reprojection_Dx12.cpp` and `Reprojection_Vk.cpp`.
  - Output DLL: `refs/OptiScaler-upstream/x64/Release/a/OptiScaler.dll` (`29,874,176` bytes).
  - Pre-existing upstream warnings only: `LNK4098: defaultlib 'LIBCMT' conflicts with use of other libs` and one unrelated post-build copy step message.
- **Vulkan bridge real-GPU test (`tests/test_optiscaler_bridge_vk.cpp`)**:
  - `NVIDIA GeForce RTX 4050 Laptop GPU` (`int64Atomics=1`): **`62 passed, 0 failed`** (`Identity MAE: 64-bit=0 32-bit=0`, `deltaVsUnwarped=0.0187212`, `parity64=0`, 4-slot ring, resize refusal + recreate, 16-cycle `discardSlot`, aliasing/NaN guards).
- **Still requires live-game verification**: end-to-end game runs with auto-discovered DX12 (`SDR RGBA8/BGRA8`, `HDR FP16`, `FGDrawUIOverFG` straight/premultiplied UI, swapchain resize, device removal) and Vulkan (`64-bit`/`32-bit`, sRGB/HDR swapchains, resize, submit-failure recovery).

## Licensing

The Open Reflex bridge headers, providers, shaders, INI example, and bundler script are MIT-licensed (`LICENSE`). The patch and compiled `OptiScaler.dll` modify/contain GPL-3.0 OptiScaler source and must be distributed with the upstream project under GPL-3.0.
