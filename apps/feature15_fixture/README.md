# Clean-Room Feature 15 Adapter & D3D12 Development Fixture

This directory documents the clean-room `OpenReflex_Feature15_*` C ABI adapter
([latewarp_feature15.h](../../include/open_reflex/latewarp_feature15.h),
[latewarp_feature15.cpp](../../src/latewarp_feature15.cpp)) and its authorized
standalone DirectX 12 test fixture
([test_feature15_fixture.cpp](../../tests/test_feature15_fixture.cpp)).

## Clean-Room Contract

- **No proprietary dependencies**: Zero use of `nvngx.dll`, `nvngx_latewarp.dll`,
  NGX signatures, or private GUIDs.
- **No hooking or spoofing**: Callers integrate directly through the vendor-neutral
  `OpenReflex_Feature15_*` C ABI backed by `open_latewarp_provider.dll` ABI v2.
- Invalid rectangles and unsupported flag bits return typed errors with a
  per-thread `GetLastError()` message.
- **Additive ABI v2 coexistence**: `OPEN_REFLEX_PROVIDER_ABI_VERSION` remains
  `2u` and all existing ABI v2 structs/exports (`OpenReflexLatewarpEvalDesc`,
  `OpenReflex_Latewarp_EvaluateFenced`, etc.) remain 100% binary compatible.
  `OpenReflex_Latewarp_EvaluateFencedEx` adds `renderedJitterX/Y`,
  `targetJitterX/Y`, `evalFlags`, and per-resource subrect validation as an
  additive export in `open_latewarp_provider.dll`.
- **Thread safety**: Instance state is protected by `std::mutex`. Error strings
  are isolated per calling thread (both for `handle == NULL` calls and for
  concurrent calls sharing a single handle).

## Mapping Public Feature 15 Semantics onto Provider ABI v2 + `EvaluateFencedEx`

| Public Feature 15 parameter | `OpenReflexFeature15EvalDesc` / API | `EvaluateFencedEx` mapping & validation |
|---|---|---|
| `GetFeatureRequirements` | `OpenReflex_Feature15_QueryCaps` | Probes D3D12 `SHADER_MODEL` (6.6→6.0), `OPTIONS1` (`WaveOps`, `Int64ShaderOps`), and `UAV_TYPED_STORE` support for `RGBA16F`, `R11G11B10F`, `R10G10B10A2_UNORM`, `RGBA8_UNORM`, `BGRA8_UNORM`. Reports `supportsJitterOffset = 1`, `supportsSkipPrefillFlag = 1`, `supportsSubrectCrop = 1`. |
| `Latewarp.Output.{Width,Height}` | `CreateDesc.{maxWidth,maxHeight}` / `EvalDesc.{width,height}` | Clamped to `1..8192`; eval dims must fit inside handle max dims. |
| `Latewarp.HudlessColor`, `Depth`, `Output` | `hudless`, `depth`, `output` | Required 2D textures (`output` requires `ALLOW_UNORDERED_ACCESS`). |
| `Latewarp.Backbuffer`, `Latewarp.UIColorAlpha` | `backbuffer`, `uiColorAlpha` | Optional delta-composite resources. |
| `Latewarp.NoWarpMask` | `noWarpMask` | Optional mask resource locking masked pixels in place. |
| `*.Subrect.{Base.X,Base.Y,Width,Height}` | `*Subrect` (`OpenReflexFeature15Subrect`) | `{0,0,0,0}` defaults to full expected extent. Negative origins, zero non-empty dims, non-zero subrects on null resources, or out-of-bounds rects return `ORFX_F15_ERR_INVALID_SUBRECT (-7)`. Each texture may use a different in-bounds origin and size. |
| `Latewarp.MatrixBuffer` | `matrixBuffer` | Validated as buffer ≥128 bytes; takes precedence over 4-matrix pointers when `isRenderedFrame == 0`. The GPU corrects jitter on the late-latched matrix pair. |
| `WorldToView`/`ViewToClip` ×2 | `target*` / `rendered*` | All four pointers required when `isRenderedFrame == 0` and `matrixBuffer == NULL`. |
| `Latewarp.IsRenderedFrame` | `isRenderedFrame` | `1` = Passthrough composite (no warp); `0` = warped frame. |
| `Latewarp.DepthInverted` | `depthInverted` | `1` = reversed-Z, `0` = standard-Z. |
| `Latewarp.UsePremultiplyUIAlpha` | `premultipliedUiAlpha` | `0` = straight alpha, `1` = premultiplied. |
| `Latewarp.EvalFlags` | `evalFlags` | Bit 0 (`ORFX_F15_EVAL_FLAG_SKIP_PREFILL`) maps deterministically to `OPEN_REFLEX_HOLE_FILL_UNWARPED`. Unknown bits return `ORFX_F15_ERR_UNSUPPORTED_OPTION (-9)`. |
| `Jitter.Offset.{X,Y}` | `jitterX`, `jitterY` | Forwarded as `renderedJitterX/Y` for CPU or GPU correction (`OpenReflex_Latewarp_EvaluateFencedEx` also accepts independent `targetJitterX/Y`). Non-finite returns `-1`. |
| `Latewarp.FrameID` | `frameId` | Seeded into `EdgeDither`. |
| HDR / sRGB | `hdrOutput`, `colorFlags` | Forwarded directly to ABI v2 (`OpenReflexLatewarpColorFlags`). |
| Lifecycle / ring | `EvaluateFenced`, `Retire`, `Discard`, `Reset`, `Release` | Mandatory token ownership over the 8-slot ring (`-6` on exhaustion). `Reset` recreates the provider handle (GPU must be idle). |

## Using texture atlases and late latching

The output rectangle defines the written pixels. The depth rectangle defines
the scatter grid. Color, UI, backbuffer and mask rectangles map independently
to normalized frame coordinates. Filtering clamps to the outer texel centers
of the selected color region. For an omitted rectangle the base frame size
(or depth size) applies at the origin.

Pass signed NDC offsets for jitter still present in the projections used to
build the GPU matrix pair. Use zero for matrices already corrected. The
shader adds source jitter before projection and removes destination jitter
afterward. The inverse transform swaps these roles.

Run `test_feature15_fixture.exe` from the build directory for the preferred
high-performance GPU, or add `igpu` to prefer the low-power adapter.
