# TAA and shared temporal-input review — 2026-09-23

Reviewed the current dirty worktree without changing implementation. Scope: title temporal metadata, Metal draw classification, per-object motion production, jitter, depth/history rejection, native TAA resolve, and the scene/HUD boundary. Followed `.agents/skills/libertyrecomp/SKILL.md` and the build/run skill for focused verification. All review arithmetic below was evaluated with Python.

**Verdict: native TAA is a real, substantially implemented temporal reconstruction path, but it is not complete across supported rendering resolutions. One confirmed defect prevents native TAA at 3840×2160. Focused GPU tests pass; this review does not certify full-game coverage of every title pass or camera transition.**

## Confirmed finding

### P1 — The fixed history budget prevents native TAA at 4K and retries allocation every frame

Primary location: `glue/rexglue-sdk-main/src/graphics/gta4_metal/temporal/live.mm:255`.

Supporting implementation:

- `temporal/effects.mm:157` creates three history slots.
- `temporal/effects.mm:229` allocates an `RGBA16Float` color image for each slot; `temporal/effects.mm:239` additionally allocates an `R32Float` depth image for native TAA.
- `temporal/effects.mm:46` rejects a texture when Metal's predicted allocation would exceed the supplied budget, and `temporal/effects.mm:56` separately checks its actual allocation.
- `temporal/live.mm:255` always supplies a 256 MiB budget, regardless of input resolution.

At native 3840×2160, Python evaluates the unaligned color-plus-depth history requirement as:

```python
required = 3 * 3840 * 2160 * (8 + 4)
budget = 256 * 1024 * 1024
print(required, budget, required / 1024**2)
# 298598400 268435456 284.765625
```

The history's minimum payload already exceeds the budget before device alignment. `ValidConfiguration` accepts this extent (`temporal/history.h:37`), and the live-image extent check accepts it (`temporal/live.mm:36`), so this is not an explicitly rejected rendering mode. With `gta4_native_anti_aliasing=taa` at native 4K, `Configure` cannot succeed; `Resolve` resets history and supplies only the current spatially filtered scene (`temporal/live.mm:262`). The user-selected TAA is therefore absent.

There is also repeated work: `Configure` constructs and allocates a temporary state, but only publishes it after every allocation succeeds (`temporal/effects.mm:179`, `:246`). `Live::End` clears the per-frame fallback flag (`temporal/live.mm:513`), so the next frame tries the same impossible allocation again. The failure reason is logged in temporal diagnostics, but it does not make the requested mode operational.

Remediation: calculate the actual required history allocation for the requested extent using Metal's size/alignment query, choose a device-appropriate budget or reduce retained storage safely, and reject unsupported settings before jittered rendering begins. Cache a configuration failure until its inputs change so an infeasible mode cannot allocate and discard partial history every frame. Verify native TAA at 4K and at the largest offered render extent, including a resize from a working lower resolution. Apple's [heap texture sizing API](https://developer.apple.com/documentation/metal/mtldevice/heaptexturesizeandalign(descriptor:)) is the API already used by this allocator. Temporal accumulation requires retained history; the spatial fallback is not equivalent to the reconstruction described in [NVIDIA's temporal supersampling presentation](https://developer.download.nvidia.com/gameworks/events/GDC2016/msalvi_temporal_supersampling.pdf).

Evidence classification: confirmed by the executed allocation/control-flow source and Python arithmetic. No 4K game capture or dedicated 4K allocation probe was run during this review.

## Implemented contracts verified in source

| Contract | Evidence and assessment |
|---|---|
| Actual scene jitter | `gta4-recomp/src/gta4_temporal_hooks.inc:68` admits jitter only when the current title scene declares a matching composite; `gta4_metal/draw.mm:330` and `:888` require an executed primary camera and actual emitted draws. `tools/metal/temporal_shader_variants.py:85` changes raster position while preserving unjittered positions for motion. |
| Camera and object motion | `draw.mm:648` records immutable previous vertex/shared constants using geometry and owner identity. The shader wrapper reevaluates the title vertex shader with prior constants (`temporal_shader_variants.py:92`) and emits current-to-previous pixel displacement (`:125`). This includes transforms/bone constants rather than relying on camera-only reprojection. |
| Conservative missing-motion handling | Missing geometry history, changed captured geometry, ambiguous identities, and vertex shaders requiring texture history cannot assert valid motion (`draw.mm:657`, `:670`, `:671`). Their fragment output is reactive (`temporal_shader_variants.py:128`); the mask begins fully reactive (`temporal/live.mm:138`). This is safe rejection, not proof that all objects obtain temporal reconstruction. |
| Depth and disocclusion | `temporal/live.mm:144` exports actual scene depth. `shaders/temporal.metal:31` retains depth; `:34` consumes the expected previous depth of the current surface. It validates all nonzero current reconstruction taps and all bilinear history taps (`:41`, `:62`). Camera/object movement is compared in the correct previous-frame depth domain. |
| History rejection and accumulation | `temporal/history.h:49` validates identity, time ordering, exposure, jitter, camera metadata and continuity. `shaders/temporal.metal:70` performs neighborhood YCoCg variance clipping, exposure compensation and reactive history weighting. `temporal/effects.mm:269` resets following an observed GPU failure; output slots have ownership and lease checks (`:279`). |
| Scene/HUD separation | Reconstruction precedes the recognized final title composite (`draw.mm:826`, `:871`). `temporal/live.mm:309` captures the processed scene before separated UI starts (`:368`). Unknown executed composites have explicit current-frame spatial recovery (`:317`) and reset temporal history instead of treating display color as scene HDR. |

The motion convention and use of reactive coverage for particles/alpha-blended content agree with AMD's documented [temporal motion-vector and reactive-mask contracts](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/super-resolution-temporal/#providing-motion-vectors). The native resolve's variance-clipping approach is consistent with [NVIDIA's presentation](https://developer.download.nvidia.com/gameworks/events/GDC2016/msalvi_temporal_supersampling.pdf); the source and GPU tests establish this implementation's behavior, rather than a name or API call alone.

## Validation performed

Built only existing focused targets in `out/build/macos-release`; no configure, game code generation, app rebuild, or implementation edit was needed. Build exit status: **0**. The build produced `rex-metal-temporal-test`, `rex-metal-temporal-draw-policy-test`, `rex-metal-temporal-live-test`, `rex-metal-temporal-motion-test`, `rex-metal-temporal-queue-test`, and `rex-metal-temporal-pacing-test` under `glue/rexglue-sdk-main/out/mac-arm64/`. Routine existing compiler warnings did not prevent linking.

Executed:

```text
rex-metal-temporal-draw-policy-test
  temporal draw policy: 187 checks passed

rex-metal-temporal-test /tmp/liberty-taa-review/temporal.metallib --aa-only
  metal_temporal_motion_coverage=passed cases=36 checks=306
  metalfx_exposure_half_float=passed hints=4 range_rejections=2
  temporal_aa_uniform_reset=passed [native TAA and MetalFX, normal/reversed depth]
  native_taa_motion_alpha_reactivity=passed
  native_taa_depth_space_and_reconstruction_footprints=passed
  temporal_convergence_resize_leases=passed
  metal_temporal_gpu=passed cases=652 checks=3246428 device=Apple M1 Pro
```

Both final runs exited **0**. The first GPU attempt could not obtain usable Metal access inside the sandbox; the approved unrestricted retry passed. The test metallib was extracted unchanged from the current generated `metal_temporal_library.h` into `/tmp/liberty-taa-review/temporal.metallib`.

The GPU suite checks uniform stability, exposure, normal/reversed depth, motion direction, alpha/reactivity, camera/object depth changes, disocclusion, bilinear reconstruction footprints across jitter phases, convergence, resize, slot exhaustion, and lease lifetime. Its geometry/history checks also cover changed buffer identity, draw reorder, ambiguous identity, frame gaps and stale epochs. These are meaningful component tests, but they do not exercise the complete running title at 4K.

## Remaining verification and limits

- Exercise real gameplay, cutscenes, interiors/exteriors, mirrors, particles, water, foliage and animated characters with per-pass motion/reactive/depth captures. A reactive fallback prevents stale correspondence, but can leave those regions without temporal accumulation. The current tests cannot establish complete title coverage.
- Camera cuts are partly detected by matrix discontinuity (`temporal/projection.h:40` and `temporal/live.mm:464`). Test title transitions that change shot without crossing that heuristic; no confirmed failure was established here.
- Test unfamiliar composite/postprocessing combinations and compare the original HUD against separated UI output. Shader-contract recognition and spatial recovery are implemented, but a source review cannot certify every retail/override combination.
- The peer MetalFX review ran the live suite: its TAA and MetalFX scene chains pass, but the full suite has a failing `kNoComposite` assertion after the fixture explicitly calls `RecoverComposite`. See the MetalFX review for exact evidence; that failure is not included in the passing AA-only result above.
- This native TAA implementation is in `gta4_metal`. It does not establish a temporal implementation for the Vulkan or D3D12 renderers. Those backends need their own verified input/dispatch integration.

No further TAA correctness defect was confirmed in the bounded scope. The 4K history-budget issue must be fixed before calling this a complete implementation across supported resolutions.
