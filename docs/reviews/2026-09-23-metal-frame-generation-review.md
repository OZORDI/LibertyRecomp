# MetalFX frame-generation review — 2026-09-23

The project contains a working MetalFX frame interpolator and substantial integration code, and actual GPU interpolation passed the focused tests. This review does **not** establish a complete, consistently active frame-generation feature in representative GTA IV gameplay. The current integration deliberately refuses any frame whose scene motion or HUD separation is incomplete; a retained gameplay capture with frame generation enabled shows this admission policy suppressing generation throughout its sampled records.

No production P1/P2 frame-generation defect was confirmed in this bounded review. The distinction matters: safe fallback is implemented, but successful synthetic interpolation and safe rejection of ordinary scene content do not establish feature completeness.

Scope: `glue/rexglue-sdk-main/src/graphics/gta4_metal`, the Metal presenter and common frame pacer, title temporal metadata, configuration/frontend routing, and their focused tests. Source was inspected in the existing dirty worktree; implementation files were not changed. The LibertyRecomp and build/run skills were read. Calculated counts below came from Python.

## Confirmed findings and limits

### Gameplay availability remains the central completeness gap

The admission chain is explicit:

- `draw.mm:328-329` produces geometric motion only for recognized, depth-writing, unblended world draws. Other recognized world/effect color draws become reactive.
- `draw.mm:895-904` rejects motion completeness for relevant draws without usable history, standard depth, and applied jitter, and records reactive draws.
- `temporal/live.mm:435-446` resets interpolation and returns ordinary output if a draw is incomplete, any reactive draw occurred, or per-pixel coverage fails.
- `shaders/temporal_motion_coverage.metal:21-34` rejects the entire frame for any reactive pixel, nonfinite motion, or invalid current/previous depth. Initial uncovered pixels remain reactive (`temporal/live.mm:138-139`).

This is conservative, intentional behavior, not an asserted API defect. It means that moving/animated geometry with missing identities/history, blended scene effects, and uncovered pixels can prevent generation completely. Apple describes reusing the temporal upscaler's motion/depth inputs for interpolation, so improving and validating those producers is the concrete next step. [Apple WWDC25: Go further with Metal 4 games](https://developer.apple.com/videos/play/wwdc2025/211/)

Retained evidence: `captures/metal-idle30-20260923-055440/idle-run/runtime.log:36` records `frame-generation=true`, `method=metalfx_taa`, and `upscale=false`. A Python scan found 140 sampled temporal-frame records and no `generated=true`; 139 report incomplete scene motion and one reports a nonstandard depth viewport. Examples are at lines 318 and 2160. This establishes the behavior of that captured run, not the fraction of every frame in the run, nor an exact-source runtime acceptance result for this review. Older `captures/metalfx-integration-20260921-232335/game-delivery.log` records generated submissions, but does not establish current admission coverage or actual display cadence.

To close this gap, retain the protective fallback while obtaining representative gameplay captures showing how often interpolation actually runs, the reasons for rejection, and the relevant motion/depth images. The feature should not be described as fully verified until motion-producing coverage, actual generated-frame delivery, and visual quality are demonstrated together.

### The live GPU regression currently stops at a stale fixture expectation

`rex-metal-temporal-live-test` passes its initial TAA, MetalFX AA, and MetalFX upscaling chains, then fails at `tools/tests/metal_temporal_live_gpu_test.mm:304` with:

```text
fallback method=0 output=64 sequence=12 cause=5 HUD started before this frame's composite
```

In that specific `kNoComposite` case, the fixture already calls `RecoverComposite` at line 283. Production `temporal/live.mm:360-362` deliberately marks the recovered, executed composite ready and assigns `final_scene`; `StartUi` may therefore legitimately activate. The unconditional fixture assertion still expects an unfinished composite. This is a test-expectation issue, not evidence of a rendering defect. Correct that case's expectation and rerun the remaining fallback/lifetime cases before treating the live suite as passing. The parallel MetalFX review independently reproduced and owns this finding.

## Source-backed contract verification

| Contract | Source inspection and result |
|-|-|
| Supported OS/device | Local Apple `MTLFXFrameInterpolator.h` declares macOS/iOS 26 availability; the desktop project requires macOS 26 in `cmake/CheckMacOSToolchain.cmake:3-6`. `temporal/effects.mm:138-143,444-446` queries `supportsDevice` and rejects unsupported interpolation. The Metal desktop renderer is the exposed integration, rather than a demonstrated implementation on every platform. [Apple descriptor](https://developer.apple.com/documentation/metalfx/mtlfxframeinterpolatordescriptor) |
| Actual effect execution | `temporal/effects.mm:417-427` creates `MTLFXFrameInterpolator`; `603-623` supplies current/previous scene color, current depth/motion, output, camera parameters, timing, reset state, and calls `encodeToCommandBuffer:`. This is a real implementation, not a placeholder. [Apple interpolator](https://developer.apple.com/documentation/metalfx/mtlfxframeinterpolator) |
| Previous scene identity | `effects.mm:575-578,603-604` snapshots scene-only color and supplies the previous accepted frame's snapshot. `history.h:66-79` resets for camera cuts, view/epoch changes, sequence gaps, long time gaps, and camera changes. The reset path recreates a previously used effect because a prior runtime regression required it. [Apple previous-color contract](https://developer.apple.com/documentation/metalfx/mtlfxframeinterpolatorbase/prevcolortexture) |
| Motion direction and units | `tools/metal/temporal_shader_variants.py:122-128,211-216` writes current-to-previous displacement in input pixels. `effects.mm:612-613` converts that displacement to output-color pixels. That matches Apple's previous-location convention. The GPU moving-object test independently produced the expected midpoint. [Apple motion scale](https://developer.apple.com/documentation/metalfx/mtlfxframeinterpolatorbase/motionvectorscalex) |
| Camera and timing | `live.mm:457-473` adopts the executed scene camera, and `effects.mm:614-622` forwards camera, jitter, elapsed seconds, and depth convention. `history.h:72` derives elapsed time from successive title-scene host timestamps (`gta4_temporal_hooks.inc:41-44`). Camera/delta correctness in paused, slowed, or irregular simulation remains a gameplay validation item. [Apple delta time](https://developer.apple.com/documentation/metalfx/mtlfxframeinterpolatorbase/deltatime), [Apple camera properties](https://developer.apple.com/documentation/metalfx/mtlfxframeinterpolatorbase) |
| Postprocessing/HUD placement | `live.mm:309-315,450-455` uses the completed, scene-only final composite as interpolator color. `present.mm:80-82` applies the separately accumulated HUD after interpolation to generated and real outputs. Unsupported HUD separation falls back to the original guest composite. This follows Apple's post-tone-map interpolation and separate UI guidance. [Apple integration/UI guidance](https://developer.apple.com/videos/play/wwdc2025/211/) |
| Resource usage and lifetime | `effects.mm:28-34,485-497,530-549` validates formats, dimensions, tracking, usage flags, command-buffer state, and leased slots. `649-657` retains the effect and outputs through encoded work. The presenter retains pair leases until display commands complete (`src/ui/metal/presenter.mm:530-532`). [Apple texture usage contract](https://developer.apple.com/documentation/metalfx/mtlfxframeinterpolatorbase/motiontexture) |
| Cross-queue ordering | Frame-generation configuration creates a display queue and synchronization events (`presenter.mm:186-191`). The producer signals readiness after mailbox writes; display waits for that event. Mailbox reuse waits for display completion (`guest_output_context.h:31-36`; `presenter.mm:524-528,799-802`). A GPU test confirmed ordering and independent scene progress. [Apple event synchronization](https://developer.apple.com/documentation/metal/synchronizing-events-within-a-single-device) |
| Pair order/admission | The presenter submits generated output first, retains the real frame for the next opportunity, admits the next render at midpoint submission, and acknowledges the publication only after submitting the real image (`presenter.mm:514-532,812-822`). The common publication gate respects paired output even without a configured frame cap (`src/ui/presenter.cpp:663-667,869-874`). |
| Presentation pacing | `live.mm:78-89` supplies a smoothed half-render interval, and `FramePacer` applies it to the same display opportunity timeline as the normal cap. `presenter.mm:792-801` uses untimed `presentDrawable:` with `CAMetalDisplayLink`, consistent with Apple's prohibition on time-targeted presentation in that callback. Synthetic pacing passes; actual generated/real display spacing still needs an end-to-end capture. [Apple display-link callback](https://developer.apple.com/documentation/quartzcore/cametaldisplaylinkdelegate/metaldisplaylink(_:needsupdate:)) |
| Configuration/fallback | Launch normalizes incompatible renderer/AA/VSync choices (`gta4_app.cpp:641-662`). The frontend marks frame generation as requiring restart and selects temporal AA/VSync on enable (`gta4_frontend_hooks.cpp:404,1497-1505`). `present.mm:65` skips generation in immediate mode; ordinary current-frame output continues when interpolation is rejected. |

Passing component contracts do not prove the final scene pixels, motion/depth correspondence, scheduling, and display all agree in every title render path.

## Verification performed

The TAA reviewer exclusively built the focused targets in the existing `out/build/macos-release` tree. This reviewer launched the following resulting executables from `glue/rexglue-sdk-main/out/mac-arm64`. GPU checks required the approved unsandboxed retry because the sandboxed queue check could not create usable GPU work. No game launch, GUI presentation test, or source regeneration was performed for this review.

| Executable/arguments | Result |
|-|-|
| `rex-metal-temporal-pacing-test` | Exit 0; 16,039 checks. Synthetic rational pacing, minimum intervals, pair admission, and occlusion release. |
| `rex-metal-temporal-queue-test` | Exit 0 outside sandbox; 524 checks. Actual GPU events, producer/read ordering, and independent queue progress. |
| `rex-metal-temporal-test /tmp/liberty-taa-review/temporal.metallib` | Exit 0 on Apple M1 Pro; 661 cases and 4,033,710 checks. Includes actual MetalFX interpolation, uniform preservation, resets, moving-object midpoint, UI stability, plus shared AA/coverage/lifetime checks. The moving-object centroid matched the expected midpoint for both reported measured steps. |
| `rex-metal-temporal-live-test /tmp/liberty-taa-review/temporal.metallib` | Exit 1 at the fixture issue described above, after initial live chains passed. The complete suite did not pass. |

The component test is not a substitute for the production presenter: `PairDelivery` is exercised separately, and the existing SDL delivery fixture does not submit generated pairs. Remaining acceptance evidence should cover sustained gameplay with generated output, actual `addPresentedHandler` timestamps for generated/real ordering and spacing, moving/deforming objects, transparency and particles, current HUD output, cuts/loading/pause/resume, resize/occlusion, and supported display rates. Record both generation skips and visible outputs so a successful fallback cannot be mistaken for an active frame-generation feature.
