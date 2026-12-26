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
- **No silent dropping**: Every Feature 15 field that cannot yet be honored by
  `Dx12FrameWarp` shaders (non-zero subrect origin, cropped subrect dimensions,
  unknown `evalFlags` bits, or non-zero jitter paired with a precomputed GPU
  `matrixBuffer`) is explicitly rejected with a typed negative error code and a
  descriptive per-thread `GetLastError()` message.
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
| `GetFeatureRequirements` | `OpenReflex_Feature15_QueryCaps` | Probes D3D12 `SHADER_MODEL` (6.6→6.0), `OPTIONS1` (`WaveOps`, `Int64ShaderOps`), and `UAV_TYPED_STORE` support for `RGBA16F`, `R11G11B10F`, `R10G10B10A2_UNORM`, `RGBA8_UNORM`, `BGRA8_UNORM`. Reports `supportsJitterOffset = 1`, `supportsSkipPrefillFlag = 1`, `supportsSubrectCrop = 0`. |
| `Latewarp.Output.{Width,Height}` | `CreateDesc.{maxWidth,maxHeight}` / `EvalDesc.{width,height}` | Clamped to `1..8192`; eval dims must fit inside handle max dims. |
| `Latewarp.HudlessColor`, `Depth`, `Output` | `hudless`, `depth`, `output` | Required 2D textures (`output` requires `ALLOW_UNORDERED_ACCESS`). |
| `Latewarp.Backbuffer`, `Latewarp.UIColorAlpha` | `backbuffer`, `uiColorAlpha` | Optional delta-composite resources. |
| `Latewarp.NoWarpMask` | `noWarpMask` | Optional mask resource locking masked pixels in place. |
| `*.Subrect.{Base.X,Base.Y,Width,Height}` | `*Subrect` (`OpenReflexFeature15Subrect`) | `{0,0,0,0}` defaults to full expected extent. Negative origins, zero non-empty dims, non-zero subrects on null resources, or out-of-bounds rects return `ORFX_F15_ERR_INVALID_SUBRECT (-7)`. Valid cropped/offset subrects return `ORFX_F15_ERR_UNSUPPORTED_SUBRECT (-8)`. |
| `Latewarp.MatrixBuffer` | `matrixBuffer` | Validated as buffer ≥128 bytes; takes precedence over 4-matrix pointers when `isRenderedFrame == 0`. Paired with non-zero jitter returns `-9`. |
| `WorldToView`/`ViewToClip` ×2 | `target*` / `rendered*` | All four pointers required when `isRenderedFrame == 0` and `matrixBuffer == NULL`. |
| `Latewarp.IsRenderedFrame` | `isRenderedFrame` | `1` = Passthrough composite (no warp); `0` = warped frame. |
| `Latewarp.DepthInverted` | `depthInverted` | `1` = reversed-Z, `0` = standard-Z. |
| `Latewarp.UsePremultiplyUIAlpha` | `premultipliedUiAlpha` | `0` = straight alpha, `1` = premultiplied. |
| `Latewarp.EvalFlags` | `evalFlags` | Bit 0 (`ORFX_F15_EVAL_FLAG_SKIP_PREFILL`) maps deterministically to `OPEN_REFLEX_HOLE_FILL_UNWARPED`. Unknown bits return `ORFX_F15_ERR_UNSUPPORTED_OPTION (-9)`. |
| `Jitter.Offset.{X,Y}` | `jitterX`, `jitterY` | Forwarded as `renderedJitterX/Y` to `planFrameWarp()` CPU projection unjittering (`OpenReflex_Latewarp_EvaluateFencedEx` also accepts independent `targetJitterX/Y`). Non-finite returns `-1`. Non-zero paired with GPU `matrixBuffer` returns `-9`. |
| `Latewarp.FrameID` | `frameId` | Seeded into `EdgeDither`. |
| HDR / sRGB | `hdrOutput`, `colorFlags` | Forwarded directly to ABI v2 (`OpenReflexLatewarpColorFlags`). |
| Lifecycle / ring | `EvaluateFenced`, `Retire`, `Discard`, `Reset`, `Release` | Mandatory token ownership over the 8-slot ring (`-6` on exhaustion). `Reset` recreates the provider handle (GPU must be idle). |

## Remaining Work for ABI v3 / Shader Subrects

CPU projection unjittering (`renderedJitterX/Y`, `targetJitterX/Y`) and
`evalFlags` bit 0 (`SKIP_PREFILL`) are now live via
`OpenReflex_Latewarp_EvaluateFencedEx`. The remaining items require
`Dx12FrameWarp` / shader changes:

1. **Per-resource subrects** (`Base.X`, `Base.Y`, `Width`, `Height`) across
   `hudless`, `depth`, `output`, `backbuffer`, `uiColorAlpha`, and `noWarpMask`.
   Requires adding subrect rects into `WarpConstants` and sampling/clamping
   inside the HLSL/GLSL gather, scatter, and resolve kernels (at which point
   `OpenReflex_Feature15_QueryCaps()` can advertise `supportsSubrectCrop = 1`
   and `EvaluateFencedEx` will stop returning `-8`).
2. **GPU-timeline unjittering with `matrixBuffer`** (currently rejected with
   `-9` because `matrixBuffer` bypasses CPU matrix construction).
3. **Additional `evalFlags` bits** beyond bit 0 (`SKIP_PREFILL`).
