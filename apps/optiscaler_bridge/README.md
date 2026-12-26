# Open Reflex bridge for OptiScaler (DX12 & Vulkan)

These opt-in prototypes run from the native standalone `Reprojection_Dx12` and `Reprojection_Vk` outputs in OptiScaler commit `7c1637024a855841db088d96e5eb40f22ab5317f`. Both use OptiScaler's tagged HUD-less color, depth, and newer CPU camera snapshot (`CameraLatch::readNewest`), falling back seamlessly to OptiScaler's native reprojection for any frame the bridge declines. [OptiScaler source](https://github.com/optiscaler/OptiScaler/tree/7c1637024a855841db088d96e5eb40f22ab5317f)

## Build and use

From the Open Reflex workspace in PowerShell, set `$opti` to a separate OptiScaler checkout at the pinned commit.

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

Build OptiScaler with its upstream build procedure and Open Reflex with its DX12 and/or Vulkan providers enabled.

- **DX12**: set `OPEN_REFLEX_OPTISCALER_DLL` to the absolute path of `open_latewarp_provider.dll`.
- **Vulkan**: set `OPEN_REFLEX_OPTISCALER_VK_DLL` to the absolute path of `open_latewarp_provider_vk.dll`, and `OPEN_REFLEX_OPTISCALER_VK_SPV_DIR` to the directory containing Open Reflex's compiled default (RGBA16F) `latewarp_gather.comp.spv` plus either the 64-bit pair (`latewarp_scatter.comp.spv`, `latewarp_resolve.comp.spv`) or the 32-bit fallback trio (`latewarp_scatter32_depth.comp.spv`, `latewarp_scatter32_coord.comp.spv`, `latewarp_resolve32.comp.spv`).

Select the native Reprojection output in OptiScaler and check the OptiScaler log for the provider load message.

## DX12 bridge (`optiscaler_bridge.hpp`, `Reprojection_Dx12`)

- **4-slot fenced ring (`PresentBridge::kFrameSlots = 4`)**: matches OptiScaler's `BUFFER_COUNT` and fits inside the provider's 8-slot ring. Each slot owns its own command allocator, command list, `output`, `backbufferCopy`, retained input `ComPtr`s, provider token, and fence value. Completed slots are retired on every `apply()` instead of dropping alternating frames when the prior GPU warp is still in flight.
- **Resize / format-swap drain**: `ensureBuffers()` drains and retires every in-flight slot before destroying the old provider handle or swapping slot buffers, checks `D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE`, allocates replacement provider and all slot textures before committing, and rejects the frame without destroying live resources if drain times out.
- **Error / device-removal safety**: `evaluate()` failures discard any valid token and close the command list; `cmd->Close()` failures discard the token without executing; `queue->Signal()` failures track `unsignaledFence`, halt future submissions, return `true` (because `ExecuteCommandLists` already mutated the backbuffer), and retry `Signal()` during `drain()`. `drain()` uses a bounded 5 s fence event wait and checks `GetDeviceRemovedReason()`, leaking `state_` on unresolved timeout to prevent GPU use-after-free.
- **Formats and color encoding**: supports full-frame `R8G8B8A8_UNORM`, `B8G8R8A8_UNORM` (checked for `UAV_TYPED_STORE`), and linear `R16G16B16A16_FLOAT` backbuffers. Creates `*_TYPELESS` `backbufferCopy` resources for SDR swapchains. Validates `hudless` (`*_TYPELESS`, `*_UNORM_SRGB`, or `R16G16B16A16_FLOAT`), `depth` (formats handled by `Dx12FrameWarp::resolveSrvFormat`), and optional `ui` (`*_UNORM`, `*_UNORM_SRGB`, `*_TYPELESS`, or `R16G16B16A16_FLOAT`). Rejects ambiguous `*_TYPELESS` `hudless`/`ui` on linear HDR backbuffers, resource aliasing (`hudless == depth`, `depth == backbuffer`, etc.), and non-zero `left`/`top` or cropped `width`/`height` subrects.
- **Resource state transitions**: skips redundant input barriers when a resource is already in a read-only state containing `D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE`; transitions `D3D12_RESOURCE_STATE_COMMON` (`0`) and non-SRV states to `NON_PIXEL_SHADER_RESOURCE` and restores them afterward.
- **Separate UI (`FGDrawUIOverFG`)**: `Reprojection_Dx12::Present()` snapshots `UIColor` under its own brief lock (avoiding a 4th nested shared lock) and defers `_renderUI->Dispatch` until after `TryOpenReflex()` fails, eliminating double-UI compositing when Open Reflex handles `frame.ui` + `premultipliedUi`.

## Vulkan bridge (`optiscaler_bridge_vk.hpp`, `Reprojection_Vk`)

- **C ABI v2 integration**: dynamically loads `open_latewarp_provider_vk.dll` (`OPEN_REFLEX_PROVIDER_VK_ABI_VERSION 2u`) and records directly into `Reprojection_Vk`'s existing `cmdBuffer`, reusing its `CopyImage` sRGB alignment and `SHADER_READ_ONLY_OPTIMAL` input barriers.
- **Per-slot output & fence ownership (`PresentBridgeVk::kMaxSlots = 4`)**: allocates one `VK_FORMAT_R16G16B16A16_SFLOAT` (`STORAGE | TRANSFER_SRC`) output image per `commandIndex` slot, matching `Reproject_Vk::OutputFormat`, and blits into the swapchain image via `vkCmdBlitImage` (supporting `RGBA8`/`BGRA8`/`RGB10_A2`/`RGBA16F` and sRGB swapchains).
- **Exact token lifecycle**: calls `retireSlot(commandIndex)` immediately after `BeginCommandBuffer(commandIndex)` waits on `_fence[commandIndex]`; calls `discardSlot(commandIndex)` on `vkEndCommandBuffer` or `vkQueueSubmit` failure; calls `resetProvider()` after `vkDeviceWaitIdle` in `ReleaseSwapchainResources()`; refuses to recreate provider/images if any slot still holds an unretired token.
- **Submit-failure fence recovery**: fixes the upstream `Reprojection_Vk` hang where a failed `vkQueueSubmit` after `vkResetFences` left `_fence[commandIndex]` unsignaled forever (1 s stall per reuse) by recreating the fence with `VK_FENCE_CREATE_SIGNALED_BIT`.
- **Automatic 64-bit / 32-bit selection**: queries `VkPhysicalDeviceVulkan12Features::shaderBufferInt64Atomics` (Vulkan 1.2+) and uses the 64-bit pair when supported and present, otherwise forces the universal 32-bit fallback trio.

## Verified build status

- **MSVC Release x64 build (PASS, 0 errors, 0 bridge/reprojection warnings)**:
  - Command: `MSBuild.exe refs/OptiScaler-upstream/OptiScaler.sln /t:OptiScaler /p:Configuration=Release /p:Platform=x64 /p:PlatformToolset=v145 /m /nologo /v:minimal` (VS 18 BuildTools MSVC 14.51; `v143` toolset not installed locally).
  - Both `Reprojection_Dx12.cpp` and `Reprojection_Vk.cpp` (with `OpenReflexBridge/optiscaler_bridge.hpp`, `optiscaler_bridge_vk.hpp`, and `latewarp_provider{,_vk}.h`) compiled cleanly with zero warnings or errors.
  - Output DLL: `refs/OptiScaler-upstream/x64/Release/a/OptiScaler.dll` (`29,848,064` bytes, built `2026-12-26 19:32:30` local time).
  - Only linker warning was pre-existing `LNK4098: defaultlib 'LIBCMT' conflicts with use of other libs` from upstream OptiScaler dependencies.
  - Note: post-build copy step logs one pre-existing `The system cannot find the path specified.` (0 files copied) unrelated to Open Reflex.
- **Vulkan bridge real-GPU test (`tests/test_optiscaler_bridge_vk.cpp`)**:
  - Verified on `NVIDIA GeForce RTX 4050 Laptop GPU` (`int64Atomics=1`) against `build/open_latewarp_provider_vk.dll` and `build/shaders/`: **`62 passed, 0 failed`**.
  - Verified `Identity MAE: 64-bit=0 32-bit=0`, pan+parallax `deltaVsUnwarped=0.0187212`, `parity64=0` between 64-bit and forced 32-bit paths, 4-slot pipelined recording & busy-slot rejection, resize refusal while busy + clean `resetProvider()` recreate after idle, 16-cycle `discardSlot()` non-leak check, and view-aliasing / non-finite matrix guards (fixed missing checks in `PresentBridgeVk::record()`).

## Limitations and non-goals

- **Native Reprojection fallback**: retains responsibility for generated frames, orbit-camera warps, DX12 GPU camera waits (`cameraHeld`), unsupported surfaces/subrects (including cropped DRS extents), rotation-only frames where `DepthWarp == 0`, and multi-update camera ticks where `CameraLatch::readNewest` advances past `TargetCameraSeq = Next(rendered)`.
- **FSR / FFX callbacks (`framegen/ffx/`)**:
  - `FSRFG_Dx12::PresentCallback` is disabled in upstream OptiScaler `7c16370` (`HasReprojection()` is commented out in `FSRFG_Dx12.h`), does not read `CameraLatch`, and runs on FFX's callback thread without a frame-completion fence hook for `OpenReflex_Latewarp_Retire`.
  - `FSRFG_Vk` has no `PresentCallback` or `CameraLatch` integration in upstream `7c16370`.
- **Still requires live-game verification**: end-to-end runtime testing with `OPEN_REFLEX_OPTISCALER_DLL` (SDR RGBA8/BGRA8, HDR FP16, `FGDrawUIOverFG` straight/premultiplied UI, swapchain resize, DXGI device removal) and `OPEN_REFLEX_OPTISCALER_VK_DLL` + `OPEN_REFLEX_OPTISCALER_VK_SPV_DIR` (64-bit/32-bit paths, sRGB/HDR swapchains, resize, submit-failure recovery).

The bridge headers are part of Open Reflex. The patch modifies GPL-3.0 OptiScaler source and should be distributed with the upstream project under its license.
