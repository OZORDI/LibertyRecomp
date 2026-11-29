# FusionFix modern shaders: research and backport plan

Status: research completed; implementation plan. The new fog, shafts, tone-mapping,
and bloom work described here has **not** been implemented or validated in game.
Existing depth-of-field work is a dependency to preserve.

The requested control is the existing **Modern shaders** frontend row. On enables
the four upgrades together on Vulkan and Metal. Off restores their stock behavior,
including stock bloom, while retaining independent motion-blur compatibility fixes
and the user's film-grain setting. Settings change at the next complete guest-frame
boundary and persist through the existing configuration mechanism.

## Reference baseline and evidence

The supplied `tools/GTAIV.EFLC.FusionFix-master` directory is an unversioned source
snapshot. Its FusionShaders submodule directory is empty. Running `git -C` there
resolves to LibertyRecomp's parent repository; that HEAD must not be reported as a
FusionFix revision.

Shader research uses the independently fetched
[FusionShaders revision a8514056851f60b9332d772f37d536be9bc61883](https://github.com/Parallellines0451/GTAIV.EFLC.FusionShaders/tree/a8514056851f60b9332d772f37d536be9bc61883).
The local FusionFix host code and this shader revision are separate, explicit
baselines. Their original release pairing has not been established. Before
vendoring, preserve those facts and the corresponding licenses.

[The research manifest](research.json) records SHA-256
fingerprints for the key source files, the verified default LUT, numerical checks,
and a fog shader inventory. This makes the comparison reproducible without
depending on a moving upstream branch.

Primary implementation references:

| Feature | FusionFix/FusionShaders source |
|---|---|
| Fog equation and sky color | `win32_30_nv8/rage_postfx/rage_postfxPS20.asm`, `rage_postfxVS0.asm` |
| Sky/reflection fog and cloud mask | `gta_atmoscatt_cloudsVS0.asm`, `gta_atmoscatt_cloudsPS8.asm` |
| Forward material fog | Representative `gta_glass/gta_glassPS1.asm`; full inventory in the manifest |
| Sun shafts | Local `source/resources/SunShafts_PS.hlsl`; `source/postfx.ixx:1255` |
| Sky and effect constants | Local `source/shaders.ixx:49`, `:443`, `:572` |
| Weather/time/interior tuning | Local `source/timecycext.ixx:238`, `:342`; episode `timecycext.dat` and `timecyclemodifiersext.dat` |
| Tone mapping and bloom threshold | `rage_postfxPS11.asm:154`, `:225`, corresponding episode/composite variants |
| Default tone LUT | `resources/pc/textures/stipple.wtd`, `assets/luts/samples/Frostbite_Custom_Hue_Preserve.dds` |
| Bloom dilation and blur | `rage_postfxPS6.asm`, `rage_postfxPS7.asm`, `rage_postfxPS8.asm` |

The [official feature descriptions](https://fusionfix.io/iv) establish the intended
visual behavior. The shader and host sources establish the actual implementation.

## Findings in LibertyRecomp

| Area | Current state | Required work |
|---|---|---|
| Menu and frame state | `LR_MODSHADER` already binds `gta4_modern_shaders`; both renderers use `ModernShaderFramePolicy` | Extend that same policy to every new pass, parameter, and shader branch |
| Fog | Replacement VS/PS exist, but `CaptureEnvironmentalData` deliberately leaves fog fields invalid | Implement the producer; replace the incomplete distance/color calculation |
| Sun shafts | Vulkan pass exists behind a separate, default-off cvar; its math and inputs differ from FusionFix | Port the reference behavior, supply the missing textures, wire the same pass sequence into Metal |
| Tone mapping | Stock composite exposure/color correction and presentation HDR exist; the FusionFix LUT stage is absent | Add the LUT at the composite stage before output clamping |
| Bloom | Both blur overrides already use FusionShaders' kernel values and UV spacing | Verify the full chain, alpha/sampler contracts, dilation, and the composite threshold change |
| Environment | Typed snapshot carries matrices and captured sun values, but lacks the complete sky/timecycle state | Extend and version the shared contract, producer, validators, uploads, and cache keys together |

Relevant local entry points:

- `glue/rexglue-sdk-main/gta4-recomp/src/gta4_frontend_hooks.cpp:402`.
- `glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp:3323` and `:4578`.
- `glue/rexglue-sdk-main/include/rex/graphics/gta4_native/environmental_data.h`.
- `glue/rexglue-sdk-main/src/graphics/gta4_native/modern_shader_policy.h`.
- `glue/rexglue-sdk-main/src/graphics/gta4_native/graphics_system.cpp:28574`.
- `glue/rexglue-sdk-main/src/graphics/gta4_metal/draw.mm` and `renderer.mm`.
- `LibertyRecompLib/shader_overrides/{fog,bloom,depth_of_field,motion_blur,film_grain}`.

### Fog is a wider change than one fullscreen shader

FusionFix reconstructs the camera-to-world vector, uses its **radial length**, and
integrates exponential density with height. It computes the fog color from the
sky's azimuth/east colors, height/strength, sky color, sun direction/color, and HDR
exposures. It also handles the below-horizon sky and blends the title's near-fog
color. The implementation is analytic height fog; it does not require a new
ray-marched volumetric grid.

LibertyRecomp currently substitutes only the extinction factor, uses axial depth
as the distance, and retains the stock fog colors. Its vertex shader normalizes
the view ray before interpolation. The reference preserves ray length until
reconstruction in the pixel shader. The current required validity mask prevents
the new branch from running with the existing producer.

FusionShaders also applies fog in sky/reflection, forward-material, and light-volume
paths. The source inventory finds **257 shader files across 77 families whose
summary mentions fog**. This is a discovery list, not a claim that every PC
permutation needs a separate Xbox override. It proves that a fullscreen-only
replacement cannot establish full visual parity. Map the applicable Xbox passes
and deduplicate their common fog code, including glass, water/reflections, and
other surfaces drawn after opaque fog.

Preserve the upstream near-horizontal epsilon behavior for the initial parity
reference. Any later analytic-limit/numerical-stability adjustment must be tested
and documented as an intentional difference, not silently called exact parity.

FusionFix also selects a configurable far clip when fog is enabled
(`source/timecyc.ixx:95`; default `4500.0`). Trace its Xbox counterpart and its
interaction with LibertyRecomp's Draw Distance control before changing it. A shader
cannot hide missing geometry reliably if culling and horizon treatment disagree.

### Sun shafts have concrete arithmetic and input mismatches

Upstream runs a half-resolution prepass, two radial-scatter passes, and a full-size
add. Each scatter pass uses 24 offset samples, density `0.9`, and decay `0.95` by
default. The first offset sample has decay weight one; the shader adds the samples
without normalization. Intensity comes from the interpolated timecycle extension.

The existing implementation normalizes the accumulation and advances decay before
the first offset sample. A Python check gives upstream's uniform-image gain as
`15.160219513224542` per scatter pass and `229.83225568915415` across both passes.
That explains why reusing the small upstream intensity with normalized sums is
not equivalent. These are synthetic kernel gains, not in-game brightness readings.

Other differences to remove or explicitly adapt:

- The reference uses an angular sun mask (`dot >= 0.996`), actual cloud
  transmittance, edge fade, and fog-dependent horizon fade. The existing shader
  uses a UV circle, a scene-luminance substitute, and an extra sun-color multiplier.
- The reference adds a linearly sampled shafts texture; the existing shader uses
  a depth-weighted upsample and a different alpha contract.
- The current host supplies sky thresholds `0.9` and `1.0` to a shader reading raw
  Xbox depth. The title's fog decode explicitly recognizes **zero** as sky;
  FusionFix's PC shader recognizes **one** in its logarithmic depth encoding.
- FusionFix converts the sky shader's sun basis to world space. The existing
  capture copies the raw sky vector. Verify the Xbox basis and forward-facing
  projection sign against a captured sun position before using it for shafts or
  horizon fade.
- FusionFix's cloud shader writes transmittance to a second color target. Identify
  the Xbox equivalent or add a dedicated host-owned mask output. Scene brightness
  is insufficient evidence of cloud transmission.

The local Metal pass compiler already compiles the GLSL source, but no Metal
sun-shafts encoder sequence consumes it. Compiled shader availability is not
feature integration.

### Tone mapping's default is now identified exactly

The packaged `stipple.wtd` contains `pack:/all_stips.dds`, a `1024 x 32` texture.
Python decompression and byte comparison proved its complete pixel payload equals
`Frostbite_Custom_Hue_Preserve.dds` at the pinned shader revision. The payload
SHA-256 is:

`84e9f4ca7e876f9ed490212546a12bfa74286e8a3707ba04dd9d011d3f0ef153`

The reference applies the title's exposure, bloom, and color correction first,
then interprets the resulting RGB using its gamma-2.2 convention, converts to the
PQ lookup domain, and samples the flattened color cube with interpolation between
adjacent blue slices. Preserve the texture's channel layout and numerical sampling;
automatic sRGB texture decoding would change the lookup values.

Use this verified asset as the default. Adding an unrelated ACES or Reinhard curve
would not reproduce the requested FusionFix appearance. Existing presentation HDR
maps the final image to the display and cannot recover highlights already clipped
by a guest composite. Keep the new operator at the composite stage and validate
the Xbox gamma/exposure boundary explicitly. HUD, movies, and menus must not pass
through a scene tone-mapping operation merely because they share a present target.

### Bloom should build on the existing port

The existing `rage_postfx_scalable_bloom.hlsl` uses the same broad and center
Gaussian coefficients, positive-detail reconstruction, and resolution-dependent
UV spacing as the pinned horizontal/vertical shaders. Python verifies both kernels
sum to one within floating-point precision. Retain that implementation after
confirming its bindings and physical-resolution inputs on both backends.

Complete the surrounding behavior: verify the Xbox max-filter/dilation stage
already performs the operation that FusionFix ports from Xbox, preserve its order,
and port the luminance-based bloom threshold used with tone mapping to prevent
channel-dependent hue shifts. Check the current output alpha of one against
upstream's zero and the actual Xbox consumers before choosing an alpha adaptation.
Do not add a second bloom chain on top of the guest's existing one.

## Data and pipeline design

Use one versioned environment/effect snapshot for both backends, with validity and
source-frame information. Add the sky fields, interpolated fog parameters and
shaft intensity, depth/projection convention, and relevant effect state. Texture
references need handle **and generation**, extent, and producing phase. Reject
stale scene, depth, cloud-mask, and half-size resources after resize, reload, or
frame transitions.

The Xbox sky parameter registration (`sub_8266FD88`) and upload
(`sub_82670840`) provide concrete mapping leads. Hex-Rays identifies the parameter
names; generated PPC instructions corroborate the upload layout. Python converted
the offsets below:

| Sky object field | Offset |
|---|---|
| SunDirection | `0x90` |
| SkyColor | `0x100` |
| AzimuthColor | `0x110` |
| AzimuthColorEast | `0x120` |
| AzimuthHeight / AzimuthStrength | `0x140` / `0x144` |
| SunColor | `0x1C0` |
| HDRExposure | `0x30` |
| HDRSunExposure / HDRExposureClamp | `0x40` / `0x50` |

Capture the values at the actual upload point or after their producer has finished.
The upload function can invoke a callback that updates sky color, so extending the
existing entry hook with more early reads could capture stale values. Also track
the viewport: a reflection sky draw must not overwrite the main view's snapshot.

The existing cloud hooks at `sub_822CD0E0`, `sub_82521D10`, and `sub_8266F7D8`
identify publication and time-of-day paths. Recover and validate the retail clock,
weather interpolation, active episode, and timecycle-modifier inputs. Then port
the extension table interpolation and modifier blending from FusionFix. Its
fallback defaults are not substitutes for the episode/weather tables; among other
things those tables suppress shafts at night and change their daylight strength.

The intended ordering follows the title's existing phases:

```mermaid
flowchart TD
  E[Validated environment and frame settings] --> S[Sky and scene rendering; cloud mask]
  S --> F[Capture pre-alpha depth; opaque height fog]
  F --> T[Transparency and matching material/reflection fog]
  T --> B[Existing bloom extraction, dilation, scalable blur]
  T --> D[Existing stipple and split depth of field]
  D --> R[Sun prepass, scatter twice, add]
  R --> C[Guest composite: bloom, exposure, color correction, FusionFix LUT]
  B --> C
  C --> P[Existing AA/upscaling, UI composition, display transfer at their title boundaries]
```

The exact Xbox resolve placement for pre-alpha depth, cloud mask, and bloom must
be established with phase/resource traces before editing those boundaries.
`NewFog()` in FusionFix's host code captures depth and HDR; the actual new fog
equation is in the replacement shader. Porting that hook alone would not add fog.

Share effect math and parameter contracts across APIs. Use the existing shader
override compilation path for guest replacements and the canonical GLSL-to-SPIR-V
and SPIRV-Cross-to-Metal path for host passes. Vulkan and Metal still need separate
resource allocation, binding, synchronization, and lifetime code.

## Implementation sequence

1. **Pin references and map coverage.** Vendor the required source/LUT/table assets
   with provenance. Map Xbox hashes and phase roles for fog, sky/clouds, materials,
   bloom, and all applicable base-game/TLAD/TBoGT composites. Record which upstream
   variants share an Xbox implementation. Build independent arithmetic references
   from the pinned shaders, not from the replacement code.

2. **Complete the shared inputs.** Implement the timecycle extension producer and
   correct sky capture timing/basis. Extend the environment and title command ABI,
   both command validators, Vulkan/Metal uploads, and semantic cache keys together.
   Establish cloud-transmittance and pre-alpha-depth resource ownership. Add
   explicit diagnostics for missing or stale inputs.

3. **Backport complete fog behavior.** Replace the partial fullscreen VS/PS with
   radial reconstruction, reference extinction, dynamic sky color, and sky/horizon
   handling. Apply the shared fog model to the mapped later material and
   reflection paths. Integrate far-clip policy with Draw Distance deliberately;
   keep the user's chosen scale and avoid a second fog application to opaque pixels.

4. **Replace and wire sun shafts.** Port the upstream prepass/scatter/add sequence,
   including its sampling and intensity semantics. Adapt depth and pixel centers
   once for the Xbox/host convention. Use the proven cloud mask. Implement Metal
   encoders and Vulkan transitions with the same intermediates and effect order.
   Preserve the input scene if an effect cannot be recorded successfully.

5. **Integrate tone mapping and finish bloom.** Bind the verified LUT through a
   dedicated host resource contract, with no collision with guest texture slots.
   Add a shared tone-map helper at each composite variant's correct boundary and
   port the accompanying hue-preserving bloom threshold. Validate existing bloom
   dilation, UV scaling, filtering, alpha, exposure, and resolve formats. Preserve
   the existing split-DoF bypass and the user's film-grain selection.

6. **Connect the frontend master switch.** Derive fog, shafts, tone mapping, and
   upgraded bloom from `ModernShaderFramePolicy` on both backends. Remove the
   separate default-off sun-shafts requirement from normal operation. Debug vetoes,
   if retained, must not enable an effect while the master is off. Existing
   motion-blur compatibility overrides remain selected; their new visual branches
   must read the master state separately. Keep a successful-application flag per
   effect so a shafts failure does not invalidate successful DoF or apply it twice.

7. **Validate and package both renderers.** Complete the checks below, regenerate
   the shader artifacts and Metal archives through the existing build, and run
   bounded gameplay captures with the actual frontend setting. Document any
   remaining difference instead of calling an approximation equivalent.

## Acceptance checks

- **Independent shader comparison:** render identical synthetic inputs through the
  pinned reference and production implementations on Vulkan and Metal. Cover fog
  at equal radial distances across screen positions, horizontal/negative-slope
  rays, below-horizon sky, high altitude, and near-color blending. Compare bloom
  impulse/constant/highlight patterns, shaft occlusion and scatter weights, and
  tone-map black, gray, saturated colors, bright values, and LUT slice boundaries.
  Use float intermediates to isolate shader math, then test shipping formats.
- **Depth and coordinate adaptation:** encode the same synthetic geometry in PC
  logarithmic and Xbox reciprocal depth. Prove equivalent reconstruction and sky
  classification. Test sun alignment through camera rotations, zoom, ultrawide,
  behind-camera positions, viewport changes, and reflections.
- **Backend integration:** exercise resize, odd dimensions, multiple frames in
  flight, partial command flushes, load/reload, missing assets/inputs, and allocation
  failures. Validate Vulkan image transitions and Metal encoder hazards. Confirm
  fallback leaves a usable stock scene and does not publish incomplete resources.
- **Menu behavior:** toggle repeatedly in gameplay and pause menus; verify one
  consistent policy per guest frame, persistence after restart, correct off-state
  output, and execution of all four effects on both renderers. Test DoF, motion
  blur, and film-grain combinations across the supported episode composites.
- **Visual scenarios:** compare fixed camera/time/weather captures at 720p, 1080p,
  1440p, and 4K, including ultrawide. Include sunrise/sunset, noon, night, rain/fog,
  high-altitude horizon, tunnels/interiors, glass, foliage/cloud occlusion,
  water/reflections, cutscenes, headlights/emissive signs, and SDR/HDR output.
- **Performance:** report per-effect GPU timings and peak intermediate memory per
  backend and resolution. Reuse persistent pipelines and textures. Measure rather
  than promise a frame-time budget before real gameplay data is available.

Compile success or a startup smoke test is insufficient to establish feature
activation, cloud occlusion, horizon blending, or in-game parity. The remaining
research gates are the Xbox clock/weather/modifier mapping, sun coordinate basis,
per-view capture timing, and resource/variant coverage. They are implementation
work items; no additional user preference is needed to proceed with this design.
