# Open Reflex Vulkan layer

`VK_LAYER_OPEN_REFLEX` is an opt-in vkroots layer for swapchain pacing. It tracks each swapchain separately and waits before a blocking image acquisition. The application may have sampled input earlier. Use the native pacer API at the simulation boundary when engine integration is available. This layer does not read game images or run a reprojection shader.

## Build

Use a compiler with C++20 library support including `<format>`. From the project root, prepare the [vkroots](https://github.com/Joshua-Ashton/vkroots) and [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) checkouts once.

```sh
git clone https://github.com/Joshua-Ashton/vkroots.git refs/vkroots
git -C refs/vkroots checkout 20733b938267dcac60f6ac105dbb757f9cc8df9c
git clone --depth=1 --branch v1.4.350 https://github.com/KhronosGroup/Vulkan-Headers.git refs/layer-headers
cmake -S . -B build/layer -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DOPEN_REFLEX_BUILD_LAYER=ON -DOPEN_REFLEX_BUILD_TESTS=OFF \
  -DOPEN_REFLEX_BUILD_VULKAN=OFF -DOPEN_REFLEX_BUILD_DX12=OFF \
  -DOPEN_REFLEX_VKROOTS_DIR="$PWD/refs/vkroots" \
  -DOPEN_REFLEX_LAYER_HEADERS="$PWD/refs/layer-headers/include" \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build build/layer --target VkLayer_open_reflex
cmake --build build/layer --target open_reflex_layer_release
```

On Linux, `cmake --install build/layer` installs the shared library and implicit manifest under the configured prefix. Keep the same prefix at configure and install time. For a process-local test without installation, run the following command with a Vulkan application in place of `vkcube`.

```sh
VK_LAYER_PATH="$PWD/build/layer" VK_INSTANCE_LAYERS=VK_LAYER_OPEN_REFLEX \
  ENABLE_OPEN_REFLEX=1 OPEN_REFLEX_LOG=1 OPEN_REFLEX_FPS=60 vkcube
```

For an installed Linux layer, a Steam launch option is `ENABLE_OPEN_REFLEX=1 OPEN_REFLEX_FPS=60 OPEN_REFLEX_LOG=1 %command%`. Match the architecture of the Vulkan loader used by the game. The experimental Flatpak extension manifest targets the 25.08 runtime. Run `flatpak-builder --user --install build/flatpak apps/vulkan_layer/org.freedesktop.Platform.VulkanLayer.openreflex.yml` with the matching SDK installed. Restart the sandbox after installing.

For Android, add the NDK CMake toolchain, `-DANDROID_ABI=arm64-v8a` and `-DANDROID_PLATFORM=android-28` in a separate build directory. The Android loader discovers the exported layer properties and proc-address functions in `libVkLayer_open_reflex.so`. Match the ABI of the Vulkan loader (`arm64-v8a` for native 64-bit apps, or the loader's ABI if using a translated desktop environment).

To enable the layer via Android debug properties on a development device (push `libVkLayer_open_reflex.so` into the app's native lib directory or package it in the APK under `lib/<abi>/`):

```sh
adb shell settings put global enable_gpu_debug_layers 1
adb shell settings put global gpu_debug_app <package.name>
adb shell settings put global gpu_debug_layers VK_LAYER_OPEN_REFLEX
# Or for system-wide loader testing on rooted/userdebug builds:
adb shell setprop debug.vulkan.layers VK_LAYER_OPEN_REFLEX
```

Native Android (`bionic`) and a translated desktop Vulkan loader can require different ABIs and libc targets. Confirm the selected loader and `libVkLayer_open_reflex.so` architecture before testing in Winlator.

## Settings

| Environment variable | Behavior |
| --- | --- |
| `ENABLE_OPEN_REFLEX=1` | Enable for this process. `DISABLE_OPEN_REFLEX=1` takes precedence. |
| `OPEN_REFLEX_FPS=59.94` | Optional acquire-rate cap, 1–1000 Hz. Zero-timeout calls bypass pacing. Finite waits deduct elapsed time from the original timeout. |
| `OPEN_REFLEX_FIXED_REFRESH=1` | On CLOCK_MONOTONIC platforms, opt into exclusive timing feedback for fixed-refresh displays. Leave unset for VRR or applications consuming timing reports. |
| `OPEN_REFLEX_LEAD_MS=8` | Optional estimated time from acquisition to display. The layer delays toward the next refresh minus this interval when reports are available. Tune for the workload. |
| `OPEN_REFLEX_LOG=1` | Print timing availability and per-swapchain call counts, waits and present-call rate at teardown. The after60 rate excludes startup. |

The layer checks explicitly enabled EXT present timing features, surface support, monotonic domain and fixed refresh. GOOGLE timing can be enabled when advertised and unused by the host. Timing requests are limited to single-swapchain presents. Existing timing chains pass through. Stale reports or mode changes disable phase prediction. The fixed cap remains independent. Windows currently uses only the fixed cap and QPC timing.

The release target writes `open-reflex-layer.zip` to the build directory. Keep its desktop JSON beside the library. To include the EXT and GOOGLE mock tests, set `OPEN_REFLEX_BUILD_TESTS=ON`, build the default target and run `ctest --test-dir build/layer --output-on-failure`.

## Windows Driver Timing Capabilities (Measured)

Probed on Windows with `vulkaninfo` and a standalone `VkPhysicalDevicePresentTimingFeaturesEXT` / `VkPresentTimingSurfaceCapabilitiesEXT` / `vkGetPhysicalDeviceCalibrateableTimeDomains{KHR,EXT}` check:

| GPU | Vulkan API / Driver | `VK_EXT_present_timing` | `VK_GOOGLE_display_timing` | `VK_KHR_calibrated_timestamps` | `VK_EXT_calibrated_timestamps` | Calibrateable Time Domains |
| --- | --- | --- | --- | --- | --- | --- |
| NVIDIA GeForce RTX 4050 Laptop GPU | 1.4.357 / `621.47` | spec v3 (`presentTiming=1`, surface `supported=1`, `abs=0`, `rel=1`, `stageQueries=0x5`: `QUEUE_OPERATIONS_END \| IMAGE_FIRST_PIXEL_OUT`) | absent | spec v1 | spec v2 | `DEVICE_KHR`, `QUERY_PERFORMANCE_COUNTER_KHR`, `PRESENT_STAGE_LOCAL_EXT` |
| Intel(R) UHD Graphics | 1.3.280 / `101.5542` | absent | absent | absent | spec v2 | `DEVICE_KHR`, `QUERY_PERFORMANCE_COUNTER_KHR` |

Neither Windows driver exposes `VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR` or `VK_GOOGLE_display_timing`. On `VK_EXT_present_timing` v3 drivers (such as RTX 4050 `621.47`), when `OPEN_REFLEX_FIXED_REFRESH=1` is set the layer injects `VK_KHR_get_surface_capabilities2` (instance) plus `VK_KHR_present_id2`, `VK_KHR_calibrated_timestamps`, and `VK_EXT_present_timing` (device), calibrates the swapchain's `VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT` domain against `VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR` via `vkGetCalibratedTimestampsKHR` (`VkSwapchainCalibratedTimestampInfoEXT`), and shares the exact `QueryPerformanceCounter` + `ticksToNs()` clock between `nowNs()` and `FIRST_PIXEL_OUT` reports. Harmless `timingPropertiesCounter`-only updates (the RTX 4050 driver jitters `refreshDuration` by ~1–3 µs at 144 Hz) refresh `periodNs` without dropping `pending_`, while domain counter changes trigger bounded recalibration (max 16 per swapchain).

## Flatpak Audit Notes

- `apps/vulkan_layer/org.freedesktop.Platform.VulkanLayer.openreflex.yml` matches the pinned `refs/vkroots` (`20733b938267dcac60f6ac105dbb757f9cc8df9c`) and `refs/layer-headers` (`8864cdc896bbc2a9b6eb36b3218fc9ef57908d77`) commits and uses `prefix: /usr/lib/extensions/vulkan/openreflex` for `org.freedesktop.Platform` `25.08`.
- `CMakeLists.txt` now uses `GNUInstallDirs` / `${CMAKE_INSTALL_LIBDIR}` for both the installed `VkLayer_open_reflex.json` `library_path` and `install(TARGETS ...)`, keeping the manifest and shared library consistent even if a distro or SDK overrides `CMAKE_INSTALL_LIBDIR` (`lib`, `lib64`, or `lib/<multiarch>`).
- Verified `build/linux-layer/cmake_install.cmake` installs:
  - `/usr/lib/extensions/vulkan/openreflex/lib/libVkLayer_open_reflex.so` (matching `library_path` in `build/linux-layer/install/VkLayer_open_reflex.json`)
  - `/usr/lib/extensions/vulkan/openreflex/share/vulkan/implicit_layer.d/VkLayer_open_reflex.json`
  - `/usr/lib/extensions/vulkan/openreflex/share/metainfo/org.freedesktop.Platform.VulkanLayer.openreflex.metainfo.xml`
  - `/usr/lib/extensions/vulkan/openreflex/share/licenses/open-reflex/{LICENSE,MIT.txt}` (both MIT-licensed)
- `org.freedesktop.Platform.VulkanLayer.openreflex.metainfo.xml` is well-formed XML with matching addon `id` and `extends` (`org.freedesktop.Platform`). Strict `appstreamcli validate` / `flatpak-builder` runtime validation and 32-bit multiarch packaging still need a Linux host.

Tested with GZDoom 4.14.2 and Freedoom2 MAP01 (`NVIDIA GeForce RTX 4050 Laptop GPU`, Vulkan `1.4.357`, driver `621.188.0`, 144 Hz fixed panel `periodNs=6944400`, ~8.5 s per run).

**Cap-only baseline** (`build/layer/VkLayer_open_reflex.dll` prior to Windows EXT hookup):

| Mode | `device` log | `timing` | `presents` | `acquires` | `waits` | `after60` FPS |
| --- | --- | --- | --- | --- | --- | --- |
| `FIXED_REFRESH=1 FPS=60` | `fps=60.000 ext=0 google=0` | `0` | 225 | 225 | 221 | `60.00` |
| `FIXED_REFRESH=1 FPS=59.94` | `fps=59.940 ext=0 google=0` | `0` | 332 | 332 | 328 | `59.94` |
| `FIXED_REFRESH=0` (uncapped) | `fps=0.000 ext=0 google=0` | `0` | 2638 | 2638 | 0 | `485.37` |

**Live Windows `VK_EXT_present_timing` v3 + QPC calibration** (`calRes=0`, `calMaxDev=4–6` ticks, `timingErrors=0`, `recalibrates=0`):

| Mode | `timing`/`ext` | `presents` | `retired` | `accepted` | `waits` | `waitAdjusts` | `propUpdates` | `after60` FPS |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `FIXED_REFRESH=1 LEAD_MS=2` | `1`/`1` | 1261 | 1259 | 550 | 552 | 552 | 217 | `329.25` |
| `FIXED_REFRESH=1 FPS=60 LEAD_MS=8` | `1`/`1` | 345 | 344 | 33 | 341 | 0 | 310 | `60.00` |
| `FIXED_REFRESH=1 FPS=59.94 LEAD_MS=8` | `1`/`1` | 348 | 346 | 53 | 344 | 0 | 294 | `59.94` |

Linux and Android builds have been cross-compiled. Real Linux driver timing, Proton, Flatpak and Winlator runtime testing remain outstanding.
