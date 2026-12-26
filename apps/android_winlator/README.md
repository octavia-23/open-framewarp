# Android / Winlator `VulkanRenderer` Shim

Clean-room C++20 integration shim connecting Open Reflex's Vulkan C provider ABI (`include/open_reflex/latewarp_provider_vk.h`) to an Android/Winlator host `VulkanRenderer`.

Zero proprietary dependencies, zero direct `libvulkan.so` link requirement (all device functions load dynamically via `vkGetDeviceProcAddr`), and zero mutation of `vulkan_backend.{hpp,cpp}`.

## Host vs Guest ABI Boundary

In Winlator, two separate ABI domains coexist:

| Domain | C Runtime / Arch | Vulkan Loader | What belongs here |
| --- | --- | --- | --- |
| **Android Host Process** | `bionic` `arm64-v8a` | Native Android `libvulkan.so` / Turnip / Mali | `libopen_latewarp_provider_vk.so`, `WinlatorRendererShim`, swapchain format selection, layout barriers, `VulkanPresentFeedback`, JNI bridge |
| **Wine / Guest Process** | PE `x86_64` / `glibc` via `box64` or `FEX` | Translated DXVK / vkd3d-proton / Vortek ICD | Guest rendering, game camera pose capture, IPC forwarding into host `VulkanRenderer` |

Do **not** `dlopen` a `bionic` `arm64-v8a` `.so` inside a Wine/glibc/box64/FEX guest process. Keep the provider and `WinlatorRendererShim` inside the native Android host process where the real `VkDevice`, `VkSwapchainKHR`, and hardware fences live.

## Components

- **`selectSwapchainFormat` / `pickPreferredSwapchainFormat`**:
  - Allows `VK_FORMAT_R16G16B16A16_SFLOAT`, `VK_FORMAT_R8G8B8A8_UNORM`, and `VK_FORMAT_A2B10G10R10_UNORM_PACK32`.
  - Allows `VK_FORMAT_B8G8R8A8_UNORM` **only** when `shaderStorageImageWriteWithoutFormat` is enabled on the `VkDevice` AND optimal-tiling `VkFormatFeatureFlags2` report both `STORAGE_IMAGE` and `STORAGE_WRITE_WITHOUT_FORMAT`.
  - Match the chosen `ShaderVariant` to the SPIR-V variant compiled from `shaders/vulkan/`:
    - `Rgba16f` -> `latewarp_{gather,resolve,resolve32}.comp.spv`
    - `Rgba8` -> `latewarp_{gather,resolve,resolve32}.comp.rgba8.spv`
    - `Rgb10A2` -> `latewarp_{gather,resolve,resolve32}.comp.rgb10_a2.spv`
    - `Bgra8Formatless` -> `latewarp_{gather,resolve,resolve32}.comp.bgra8.spv`
- **`buildImageBarrier` / `recordWarpEntryBarriers` / `recordWarpExitBarrier`**:
  - Explicit `VkImageMemoryBarrier` emission with exact stage/access masks and queue-family-ignored ownership.
  - Refuses to transition readable inputs (`hudless`, `depth`, `backbuffer`, `ui`, `noWarpMask`) from `VK_IMAGE_LAYOUT_UNDEFINED`.
  - Automatically applies `VK_IMAGE_ASPECT_DEPTH_BIT` (plus optional `STENCIL_BIT`) for depth images and `VK_IMAGE_ASPECT_COLOR_BIT` for color images.
- **`SwapchainTokenRing`**:
  - Strict 8-slot bound matching `OPEN_REFLEX_PROVIDER_VK_RING_SIZE` (rejects `imageCount == 0` or `> 8`).
  - Handles out-of-order `vkAcquireNextImageKHR` indices, duplicate/stale `tokenId` rejection, `discardUnsubmitted()`, `discardOnSubmitFailure()` (invokes `OpenReflex_LatewarpVk_Discard` so scatter clears are invalidated), `retireImage()` / `retireByFence()`, and resize `drainAll()`.
- **`WinlatorPacingHelper`**:
  - Optional wrapper over `LatencyPacer` and `VulkanPresentFeedback` (`VK_EXT_present_timing` v3 or `VK_GOOGLE_display_timing` fixed refresh). When disabled, waits return `0` and `vkQueuePresentKHR` passes straight through.
- **`WinlatorRendererShim`**:
  - Combines the format selector, token ring, pacing helper, and `OpenReflexLatewarpVkHandle` behind one minimal API.

## Cross-Building for Android (`arm64-v8a`, API 28)

```sh
cmake -S . -B build/android-winlator -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-28 \
  -DOPEN_REFLEX_VULKAN_INCLUDE_DIR="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/<host>/sysroot/usr/include" \
  -DOPEN_REFLEX_BUILD_VULKAN=ON \
  -DOPEN_REFLEX_BUILD_DX12=OFF \
  -DOPEN_REFLEX_BUILD_TESTS=ON
cmake --build build/android-winlator --target open_latewarp_provider_vk open_reflex_winlator_shim test_android_winlator_shim
```

Verify exported C symbols with `llvm-readelf --dyn-syms libopen_latewarp_provider_vk.so` (only `OpenReflex_LatewarpVk_*` should be exported when built with hidden visibility).

## Deployment Steps in Winlator

1. Bundle `libopen_latewarp_provider_vk.so` (and SPIR-V variants matching supported swapchain formats) in the APK's `jniLibs/arm64-v8a/` directory.
2. Load it in the native `bionic` host renderer (`VulkanRenderer` JNI library) and create one `OpenReflexLatewarpVkHandle` per `VkDevice` using `OpenReflex_LatewarpVk_Create`.
3. On swapchain creation, call `shim.configureSwapchain(imageCount, format, caps)`. Do **not** force `BGRA8` unless `caps` confirms formatless storage writes.
4. Before dispatching warp compute: call `recordWarpEntryBarriers(...)`, then `shim.recordWarp(imageIndex, cmd, evalDesc, fence, &tok)`.
5. Optionally call `OpenReflex_LatewarpVk_UpdateLateLatch` right before `vkQueueSubmit`.
6. After `vkQueueSubmit`:
   - On `VK_SUCCESS`: call `shim.markSubmitted(imageIndex, tok.tokenId, fence)`.
   - On failure: call `shim.discardOnSubmitFailure(imageIndex, tok.tokenId)`.
7. Call `recordWarpExitBarrier(..., output, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)` before present.
8. When the submit fence signals, call `shim.retireByFence(fence)` (or `shim.retireImage(imageIndex, tok.tokenId)`).
9. On `VK_ERROR_OUT_OF_DATE_KHR` / resize, call `shim.resizeSwapchain(newCount, newFormat, caps, waitFenceFn)`.

## Verification Status

- **Verified offline**: C ABI null/invalid guards, 8-slot fenced token ownership, `thread_local` error isolation, swapchain format gating, layout barrier masks, out-of-order acquire, resize drain, failed-submit discard, and optional pacing mock tests (`tests/test_android_winlator_shim.cpp`), plus NDK `arm64-v8a` API 28 compile check (`libopen_latewarp_provider_vk.so` exports exactly the 8 `OpenReflex_LatewarpVk_*` symbols with `-Wl,--exclude-libs,ALL`).
- **Verified on desktop GPU**: `tests/test_latewarp_provider_vk_gpu.cpp` executes `open_latewarp_provider_vk.dll` end-to-end on real Vulkan hardware (RTX 4050, 64-bit + forced 32-bit `forceScatter32=1`, `UpdateLateLatch` parity `0.0000`, `parity64 = 0.0000`, `isRenderedFrame=1` passthrough `MAE=0.0000`, `noWarpMask` lock `MAE=0.0000`, 8-slot ring exhaustion/discard recovery, and multi-thread stress).
- **Requires physical adb device**: Adreno/Mali memory bandwidth & occupancy, real `VkFence` timeline latency, driver `VK_EXT_present_timing` / `VK_GOOGLE_display_timing` behavior, and end-to-end Winlator APK runtime testing.
