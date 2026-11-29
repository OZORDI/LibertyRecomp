# Temporal implementation and verification — 2026-09-23

The reviewed 4K TAA allocation defect, missing upscale material bias, and stale
live-test expectations are fixed. Metal now produces camera rotation motion for
the uncovered far background and geometry motion for depth-only passes. Frame
generation checks the correspondence of the visible surfaces instead of treating
every reactive overlay or occluded missing-history draw as a frame-wide failure.
Uninstrumented scene writes and visible unknown geometry still reject generation.

Actual GPU verification on Apple M1 Pro passes both Metal suites: 661 component
cases / 4,033,717 checks and 79 live integration cases / 3,466,706 checks. The
additive Vulkan archive contains all 2,699 required variants and preserves the
original 1,356-shader stock cache byte-for-byte. Its background/coverage compute
shader also passes 13 actual Vulkan GPU cases with synchronization validation.
The production FSR SDK separately passes 16 real frames and 14 generated outputs
with zero synchronization-validation errors; its exact library identity, fixes,
and reproduction command are recorded in the
[FSR GPU qualification](2026-09-23-fsr-gpu-qualification.md).
These results establish the tested components. A current-build title capture
demonstrating sustained generated-frame delivery and correct moving objects,
HUD, and display pacing is still required before claiming gameplay completeness.

The three earlier review reports remain historical evidence of the original
findings; this document records the subsequent implementation. Work followed the
repository LibertyRecomp and build/run skills, preserved the dirty worktree, and
did not regenerate PPC code. Python was used for derived sizes, offsets, counts,
coordinates, and binary16 bounds.

## Metal fixes

**History allocation and retry policy.** `temporal/effects.mm` preflights the
complete retained texture set using Metal's size/alignment query before allocating
individual textures. `Live` now uses a device-dependent effect-local budget:
one quarter of `recommendedMaxWorkingSetSize`, capped at 1 GiB. Native 4K's three
RGBA16F plus R32F history pairs require at least 298,598,400 bytes before alignment;
the old 256 MiB limit could never hold them. The configured maximum native extent
is also exercised by the GPU suite. Deterministically impossible budgets,
unsupported capabilities, and missing compiled entries are cached by complete
configuration/device/library/budget identity. Driver allocation and pipeline
creation failures remain retryable after transient memory pressure. Resetting
temporal history does not trigger repeated partial allocation for a known
impossible configuration. This budget is for an effect's owned textures, not a
claim that all renderer or private MetalFX allocations fit within that amount.
[Apple texture sizing](https://developer.apple.com/documentation/metal/mtldevice/heaptexturesizeandalign(descriptor:)),
[Apple recommended working set](https://developer.apple.com/documentation/metal/mtldevice/recommendedmaxworkingsetsize).

**Material detail during upscaling.** `temporal/draw_policy.h` computes Apple's
suggested `log2(render/output) - 1` adjustment for scaled MetalFX rendering. The
draw path combines it with the existing material bias only for eligible
mipmapped world materials sampled by the pixel shader. Vertex samples, UI,
postprocessing, GPU-produced textures, and unrelated passes keep their original
sampling contract. Native-resolution TAA/MetalFX AA does not receive an upscale
bias. The draw-policy suite verifies both eligible and excluded classes. The
default remains subject to visual tuning on roads, fences, foliage, and shiny
materials; the policy test does not measure final texture quality.
[Apple MetalFX integration and LOD guidance](https://developer.apple.com/videos/play/wwdc2022/10103/).

**Actual motion producers.** `temporal/projection.h` builds a background
reprojection from the executed current/previous projection and view rotation.
Camera translation is removed only for the infinite environment. The production
`liberty_temporal_background_motion` kernel requires clear far depth and missing
correspondence, removes the actual raster jitter/half-pixel offset, and writes
current-to-previous pixel displacement plus previous far depth. It cannot repair
unknown foreground or overwrite an existing object's vectors. Cuts and first
frames keep invalid correspondence. The live GPU fixture checks normal/reversed
depth, static and rotating cameras, translation invariance, camera cuts, and
preservation of known object motion against independent camera-ray calculations.

Depth-writing draws without a pixel shader now use the original temporal vertex
variant and the production `liberty_temporal_depth_motion` fragment. It exports
the same current/prior clips, input-pixel motion, reactivity, and previous device
depth as color passes. Existing material pixel shaders retain their original
alpha/discard behavior. Full previous vertex/shared constant banks still carry
object and bone transforms; camera reprojection is limited to the clear-depth
environment. Missing or ambiguous object history remains invalid.

**Coverage and transparency.** `temporal_motion_coverage.metal` tests finite
motion, current depth, and expected previous surface depth at every visible
sample. A negative previous-depth sentinel rejects newly visible unknown geometry.
A missing-history draw that is completely occluded does not erase the visible
surface's valid data. Alpha overlays can preserve the underlying geometry while
remaining reactive for AA. Host vetoes remain for opaque/depth writes that could
not produce trustworthy attachments. Apple's guidance explains why particles
can require reactive color treatment while using underlying depth/motion; our
sentinel and coverage policy is the project's implementation of that distinction,
not an Apple API guarantee about GTA IV's specific passes.
[Apple interpolation, transparency, and UI guidance](https://developer.apple.com/videos/play/wwdc2025/211/).

Title-hook changes coordinated by the root agent retain executed model identity
through nested mesh scopes and correct the wrapper argument interpretation.
These are necessary producer fixes: broad draw-count guard changes alone do not
create previous object or pose history. Sampled diagnostics now identify missing
owner/history classes rather than recording only a generic frame rejection.

**Live regression corrections.** Recovery of an already executed final composite
legitimately permits the UI stage; the old fixture asserted the opposite. The
native-TAA recovery fixture also now expects its actual native output extent.
Two numeric fixtures were corrected using real GPU readback, without changing
the production exposure or vector equations. The M1 R16 exposure conversion
produced the lower half-float neighbor of the independently computed value; that
single case accepts the two bracketing representable results. Separately
interpolated clip positions can put an exact nominal pixel delta just below its
float value before RG16 conversion. Valid depth-only vectors allow only the
immediate binary16 neighbors; unknown history still requires exact zero motion
and invalid previous depth.

## Additive Vulkan archive and scene coverage

`tools/vulkan/temporal_shader_variants.py` recovers every existing embedded source
through the authoritative source-only cache reader and compiles all stock and
override identities offline. It never overwrites `shader_cache.cpp`. Original
material bodies, deformation/bone transforms, alpha/discard operations, and
early/late testing variants remain present. The original vertex body runs again
against immutable previous constants. Raster jitter is separate from the
unjittered clip positions used for motion.

The host/shader ABI is documented in `tools/vulkan/README.md` and enforced by
`temporal/shader_contract.h`: six GPU addresses in a 48-byte push block, current
and previous clip varyings at locations 18/19, and motion/reactivity/previous-depth
outputs at locations 4/5/6. Every module passes `spirv-val` and reflected entry,
stage, offset/type, and temporal-interface checks before atomic archive
publication. The runtime parser rejects malformed, overlapping, duplicate, or
out-of-range records and preserves a prior valid archive after a failed load.
[DXC's primary SPIR-V mapping documentation](https://github.com/microsoft/DirectXShaderCompiler/blob/main/docs/SPIR-V.rst).

The selected DXC executable and its actual shared library participate in cache
identity. The repository's native CMake selects a newer host `libdxcompiler` on
this Mac because the bundled library crashes on the original Bink shader; Bink
was not skipped or rewritten to pass compilation. The GLSL override additionally
fingerprints its actual glslang executable. Source-only recovery imports the
preservation/range parsers and embedded-source reader; it does not instantiate
the SMOL-V decoder bridge. Build dependencies therefore include those Python
readers, the stock cache, override manifest/helpers, and actual compilers, rather
than adding unused SMOL-V build steps.

The F6 override already contains the scene-linear filter split in both native
shader branches. Hash-specific `split_postfx_applied` values are **0: full
composite, 1: filtered scene-linear output, 2: color/tone tail without neighbor
filtering**. HDR input uses sampler stage 1 and adaptation stage 2. The native
renderer must select the override variant for this split.

The Vulkan scene helper now records a visible-pixel coverage audit after depth
capture/background repair. Four workgroup-reduced counters record visited pixels,
invalid motion, invalid current depth, and invalid previous correspondence.
Generation requires the complete current extent and no invalid samples. A
transfer clear, compute dependency, shader-to-host barrier, submission fence wait,
and mapped-memory invalidation protect the readback. Results are invalidated at
frame/configuration changes and consumed once. The caller performs the private
submission/wait before encoding vendor generation and retains normal final
mailbox publication. This deliberate wait is a correctness baseline and still
needs runtime cost measurement. It supports noncoherent host-visible heaps as
well as coherent ones.
[Khronos GPU-to-host synchronization example](https://docs.vulkan.org/guide/latest/synchronization_examples.html),
[Khronos mapped-memory visibility requirements](https://docs.vulkan.org/spec/latest/chapters/memory.html).

## Preservation evidence

The root's full original inventory/payload backup is retained in
`captures/temporal-shader-preservation-20260923-105231/`.

| Item | Verified result |
| --- | --- |
| Original stock shader identities | 1,356 |
| Current stock SHA-256 | `a84017cf07263f14784cc7a03befdbd3993959bbd3390b33cf6372653f37eb79` — unchanged |
| Additive stock variants | 650 vertex, 706 pixel, 706 late pixel |
| Additive override variants | 4 vertex, 316 pixel, 316 late pixel |
| Added depth-only producer | 1 |
| Total additive archive | 2,699 modules; 99,509,196 bytes |
| Archive SHA-256 | `7cbb198a222148b359df34c8512cdac0ce5f8f3e46072e4c2675fe8ed1f1f60b` |

The final archive is `out/vulkan-temporal/temporal.bin`, with a complete identity
and compiler/source fingerprint sidecar at `temporal.bin.json`. Vendor-enabled
macOS app packaging uses `Contents/Resources/shaders/vulkan-temporal.bin`; other
platforms use `shaders/vulkan-temporal.bin` beside the executable. The
separate scene compute shader is embedded in `vulkan_scene_spv.h` and does not
replace or remove any stock shader.

## Executed verification

All GPU executions below ran with the required unrestricted GPU access. The
root coordinated the shared Ninja build; this lane did not run a competing main
build. Latest focused/app-asset build logs are
`/tmp/liberty-temporal-focused-final.log` and
`/tmp/liberty-temporal-assets-build.log`.

| Executed check | Result / retained log |
| --- | --- |
| Metal component suite | Exit 0; 661 cases, 4,033,717 checks; `/tmp/liberty-metal-temporal-full-verified.log` |
| Metal live suite | Exit 0; 79 cases, 3,466,706 checks; `/tmp/liberty-metal-temporal-live-verified.log` |
| Metal draw policy | 193 checks passed |
| Complete Vulkan archive build/validation | Exit 0; all 2,699 modules; `/tmp/liberty-vulkan-temporal/build-host-dxc-final.log` |
| Vulkan runtime archive parser | Actual complete archive passed 64 checks |
| Vulkan production scene GPU shader | Exit 0; 13 cases, 1,550 checks, zero synchronization-validation errors; `/tmp/liberty-vulkan-temporal/scene-gpu.log` |
| Production FSR SDK SR + FG | Exit 0; 16 real frames, 14 generated outputs, 1,474,884 checks, zero synchronization-validation errors; `/tmp/liberty-fsr-gpu/sr-fg-production.log` |

The Metal library was extracted from the exact generated
`out/build/macos-release/glue/rexglue-sdk/src/graphics/gta4_metal/generated/metal_temporal_library.h`
to `/tmp/liberty-metal-temporal-current.metallib`. Its SHA-256 is
`08ec19090bdf14feb554e12d45cb824c79eaac634adc9c6175fccc4a607e0628`.

```sh
glue/rexglue-sdk-main/out/mac-arm64/rex-metal-temporal-test \
  /tmp/liberty-metal-temporal-current.metallib
glue/rexglue-sdk-main/out/mac-arm64/rex-metal-temporal-live-test \
  /tmp/liberty-metal-temporal-current.metallib
glue/rexglue-sdk-main/out/mac-arm64/rex-metal-temporal-draw-policy-test

python3 tools/vulkan/temporal_shader_variants.py \
  --work out/vulkan-temporal/work --output out/vulkan-temporal/temporal.bin \
  --dxc tools/XenosRecomp/thirdparty/dxc-bin/bin/arm64/dxc-macos \
  --dxc-library-path /usr/local/lib --zstd-library /opt/homebrew/lib/libzstd.dylib \
  --spirv-val /opt/homebrew/bin/spirv-val --glslang /usr/local/bin/glslangValidator \
  --jobs 4

/usr/local/bin/glslc --target-env=vulkan1.2 \
  glue/rexglue-sdk-main/src/graphics/gta4_native/temporal/vulkan_scene.comp \
  -o /tmp/liberty-vulkan-temporal/vulkan_scene.spv
/opt/homebrew/bin/spirv-val --target-env vulkan1.2 \
  /tmp/liberty-vulkan-temporal/vulkan_scene.spv
/opt/homebrew/opt/llvm/bin/clang++ -std=c++23 -O2 \
  -isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk \
  -I/usr/local/include -Iglue/rexglue-sdk-main/src \
  tools/vulkan/scene_gpu_test.cpp /usr/local/lib/libvulkan.1.4.335.dylib \
  -Wl,-rpath,/usr/local/lib -o /tmp/liberty-vulkan-temporal/scene-gpu-test
env VK_ICD_FILENAMES=/usr/local/share/vulkan/icd.d/MoltenVK_icd.json \
  /tmp/liberty-vulkan-temporal/scene-gpu-test
```

The full Metal suite includes actual MetalFX interpolation: moving-object
centroids matched the expected generated midpoint and separately composited UI
remained stable. The Vulkan fixture executes the production compute module and
checks known geometry, a newly visible invalid surface at the last partial
workgroup pixel, NaN/infinite/range-invalid inputs, background cuts/static/rotation/
reversed depth, preservation of known vectors, and recovery after rejection.
That scene fixture does not execute vendor SDK dispatch, the full generated
vertex archive, or the native presenter's complete publication loop. The separate
FSR fixture executes the production AMD SDK's SR and FG dispatches with actual
non-reset history and output readback; it also remains a component test.

## Gameplay qualification still required

The older sampled capture that rejected all ordinary frames is historical
evidence, not a current-source acceptance result. The user's already running
game process was left untouched. This implementation lane has not claimed a new
gameplay launch or active generated presentation from that process.

The rebuilt application must be exercised in a foregrounded scene with current
build identity, actual generated/real presentation timestamps, motion/depth
diagnostics, moving/skinned objects, transparency, camera cuts, HUD transitions,
and resolution changes. Verify both successful generation and meaningful skips;
successful fallback alone does not qualify frame generation. DLSS vendor
dispatch additionally needs supported NVIDIA hardware/driver evidence. The Metal
and MoltenVK component passes above do not establish DLSS hardware support or
full FSR/DLSS gameplay quality on this Apple GPU.
