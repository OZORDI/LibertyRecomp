# Modern shader failure and sky output diagnostics

Quit the current game, then run from the workspace:

```sh
python3 tools/trace_modern_shaders.py --watch
```

This starts the built Metal app with Modern shaders and diagnostics enabled.
It prints the PID and saves `runtime.log`, `console.log`, and the exact launch
arguments under a new `captures/modern-shader-trace-*` directory. It refuses to
start a second instance and does not attach LLDB. Toggle Modern shaders in the
frontend to capture stock and override behavior in the same session. Use
`--modern off` for a stock-first run or `--renderer vulkan` for Vulkan.
`--watch` prints relevant records live while preserving the complete log on disk.
The file sink flushes every second so buffered logging does not hide recent events.

The flags are `--gta4_trace_modern_shaders=true` for CPU execution records and
`--gta4_trace_modern_shader_gpu=true` for the additional **Metal-only** sky probe.
Both default off. CPU records cover both renderer backends. The normal DoF,
fog, bloom, tone mapping, sun shaft, cloud mask and other effect execution
records remain available in this stream.

## Reading a missing-sky capture

All records start with `gta4-modern-exec:`. Correlate `trace-frame`, `command`,
shader hashes and target handles; GPU records arrive asynchronously and may
appear after later CPU records.

| Event | Evidence |
| --- | --- |
| `settings`, `summary` | Which effects were requested and encoded, skipped, reused or fell back; zero sky draws is visible here. |
| `failure` | Failed stage, command, shader hashes, phase and reason. Metal distinguishes guest state, targets, pipeline, geometry, textures, constants, encoding and resolves. Vulkan identifies pipeline/target resolution, draw recording, lighting lineage and resolve failures. |
| `failure-state`, `failure-target`, `failure-texture`, `failure-resolve` | Correlated resource handles, generations, binding failures and content state. |
| `failure-summary`, `failure-count` | Exact counts for tracked signatures, plus an explicit untracked overflow count. Repeating resolves cannot consume another failure's first report. |
| `sky-state`, `sky-output-state` | Actual stock/override variant, target, raster/depth/stencil/blend state, environment validity and color inputs. |
| `sky-constant`, `sky-texture` | Metal's uploaded sky transform, color/cloud/exposure constants and texture inputs. Each constant reports whether all components are finite. |
| `sky-skipped` | Empty Metal viewport/scissor or zero sample mask; no draw was encoded. |
| `sky-gpu` | Metal visibility query and the same 32×18 target sample grid before/after the actual draw. |
| `image-gpu` | A color checkpoint before/after fog, split post-processing, temporal reconstruction and compositing, plus title frontbuffer, temporal final scene and mailbox. |
| `image-route` | Whether presentation used reconstructed scene output, spatial fallback, original title output, or a generated pair. The mailbox is before presenter color conversion. |
| `dof-half-lineage` | Half-scene handle/generation, initialization versus GPU production, content/subresource writers, and last successful resolve source/recording. Readiness alone is not evidence of current rendered content. |
| `sun-eligibility` | Exact rejection branch, missing environment-field mask, source sequence, camera altitude, authored intensity, near/far values, clip W and projection scale. |
| `image-probe-unavailable`, `image-gpu-error` | An unreadable/missing checkpoint or failed GPU submission; absence of pixels is not treated as successful black output. |
| `sky-probe-unavailable`, `sky-gpu-error`, `gpu-submission-failed` | Probe setup failure or asynchronous Metal GPU submission error. |

`sky-gpu visible-samples=0` means no samples passed the visibility query's
raster/depth/stencil tests. Check geometry, winding, culling, viewport, clipping
and depth state. Positive visibility with black output points farther down the
pipeline, including shader inputs/outputs, color writes and blending.
`invalid-after` reports NaN/Inf samples; `invalid-before` identifies invalid
contents already present before this draw. `changed=0` alone does **not** prove
that no shader ran: it may have written the existing value.

The grid samples the entire attachment, not exclusively the sky-covered pixels;
black samples can include untouched background. Visibility is attachment-wide
and cannot establish which individual samples the shader shaded. These records
localize the next investigation; they do not alone prove the root cause.

Diagnostics report the first occurrence of each failure signature and powers of
two thereafter. Every 300 guest frames or settings change, tracked counts are
summarized and the window resets. There are at most 256 tracked signatures per
window. At most eight distinct sky contracts are probed per window. GPU probes
split render encoders and add small readbacks, so they are opt-in; they do not
wait for completion or modify title shader outputs. The completion callback
owns its buffers and metadata independently of the renderer lifetime.

Image checkpoints have independent limits of two captures per stage on the first
frame of each diagnostic window. Compare matching `trace-frame`, shader, target,
generation, texture identity and extent, rather than log arrival order. `upper-black`
and `upper-invalid` cover the upper six grid rows (192 samples), not a sky mask.
The four RGBA landmarks are grid cells (8,1), (16,1), (24,1), and (16,9), with
top-left texture coordinates. Checkpoints run at their actual encoding position:
a later overwrite of the same attachment cannot change the captured values.

The DoF chain adds `dof-half-input`, `dof-depth-input`, `dof-mask-input`,
`dof-stipple`, `dof-bokeh`, `dof-tent`, and `dof-combine`. The four intermediate
checkpoints execute immediately after their respective render encoders finish.
Correlate them with the same-frame `dof` projection/focus/blur constants and
`sun-shafts` pass count. Inactive sun shafts return the DoF texture unchanged;
the log explicitly distinguishes that case from four encoded sun passes.
Sun eligibility distinguishes missing inputs from zero authored intensity, a sun
behind the camera, degenerate projection, nonfinite values, and zero horizon fade.
These diagnostics preserve the existing eligibility and rendering behavior.

## Validation

`rex-metal-modern-sky-probe-test` exercises real Metal rendering and probes with
1× and 4× samples: visible color, black output, culled geometry, invalid output,
and recovery from preexisting invalid pixels. All ten fixtures pass. The
image checkpoints in those fixtures also verify asynchronous ownership and that
a later attachment overwrite cannot change the recorded black/nonfinite samples.
The shared failure counter tests verify that thousands of resolve failures do not hide a
new sky failure and that overflow remains bounded and visible. The release app,
including both native renderer plugins, builds successfully.

The earlier vertex Y-orientation correction has its own GPU regression test.
The diagnostics do not change the rendering algorithm or claim the live visual
bug is fixed.

The deeper `rex-metal-dof-test` observes every executed intermediate, including
the one-pass zero-DoF route. A deliberately black half-scene fixture with the
captured sky-depth constants must remain colored after stipple, become black at
bokeh gather, and remain black through tent and combine. Seven existing numerical
fixtures also run with these probes, preserving the original scene texture.

## Live finding, 2026-09-23

`captures/modern-sky-live-20260923-145648/deep-failure-frame.log` captures frame
3601 with all DoF checkpoints. The half-scene texture D91329A0, generation 968,
is initialized but has zero content, subresource and resolve writer serials.
Every half-scene grid sample is black (576/576). The full scene and stipple
checkpoints contain zero black samples; bokeh and tent each contain 576 black
samples. Combine introduces 52 black samples, matching the count of zero-depth
samples, and they persist through presentation. This localizes the failure to
the missing half-scene production/resolve before DoF gathers that input.

The same frame's sun eligibility record reports missing field mask 0x10000,
`kCameraAltitude`. Earlier live frames executed all four sun-shaft passes.
That missing input is a separate integration issue, not an A/B feature disable.
No probe setup or GPU completion errors occurred in this deeper run.
