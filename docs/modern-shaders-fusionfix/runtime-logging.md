# Modern shader execution diagnostics

Both renderers emit `gta4-modern-exec:` records. Enable the focused trace with
`--gta4_trace_modern_shaders=true` and enable ordinary logging. The broader
`native-trace` diagnostic category also enables this trace.

From the repository root, launch a new session after closing the running game:

```sh
'./out/build/macos-release/LibertyRecomp/Liberty Recompiled.app/Contents/MacOS/Liberty Recompiled' \
  --gpu_plugin=gta4-metal \
  --diagnostics \
  --diagnostics_categories=logging \
  --gta4_trace_modern_shaders=true \
  --log_file=/tmp/liberty-modern-shaders.log
```

Use `--gpu_plugin=gta4-native` for Vulkan. The command keeps the saved Modern
shaders setting; switch it on in the graphics menu. To force it for a diagnostic
launch, also supply `--gta4_modern_shaders=true`.

```sh
rg 'gta4-modern-exec:' /tmp/liberty-modern-shaders.log
rg 'event=dof |event=dof-input|event=composite' /tmp/liberty-modern-shaders.log
```

## Reading DoF evidence

- `event=dof result=encoded published-passes=4` means the complete FusionFix
  stipple, 16-sample bokeh, four-tap tent filter, and depth combination were
  recorded successfully. `composite-bypass=true` indicates that the guest
  composite will consume the filtered scene and skip its original DoF work.
- `result=skipped reason=zero-blur-constants published-passes=1` means the title
  requested zero DoF strength. Only stipple filtering ran. This is expected in
  scenes without authored blur; selecting a DoF-capable shader alone does not
  imply visible blur.
- `result=fallback` gives the recording failure or missing input. The title's
  original DoF remains responsible for the image. Failed chains publish zero
  passes even if some private intermediate commands were already recorded.
- `result=reused` means Vulkan already filtered that same scene in this frame.
- `event=composite upgraded-dof-input=true title-dof-bypassed=true` is separate
  evidence that an encoded guest composite uses the host-filtered scene.

DoF input records contain scene, half-scene, depth and stipple-mask handles,
generations, dimensions and readiness. The DoF event includes all projection,
distance and blur constants in their shader order. No shader values are changed
by diagnostics.

## Other effects

Draw records identify the shader hashes, override selection, render phase,
sample count and destination dimensions. They cover fog, bloom, tone mapping,
sky, motion blur, TLAD grain, water and light volumes. Fog records include missing
environment-field bits and density, height, power, altitude, far clip and sky
exposure. Forward fog can still be exempted by per-pixel/material guards.

Sun records distinguish four-pass execution from an inactive sun, missing cloud
mask, invalid environment/projection and recording failure. They contain the
projected sun, authored intensity, horizon fade, cloud dimensions and depth
convention. Cloud records describe the sky shader's transmittance-buffer write.

Two examples of each result are printed per reporting window, plus up to eight
state transitions per effect. Every 300 guest frames a summary reports counts
for every effect, including effects with no observations. Settings changes reset
the window and report the new state. Partial command-buffer flushes do not start
a new guest frame. This prevents per-draw log floods without hiding persistent
fallbacks.

`encoded` means the CPU successfully recorded GPU work. It does not imply a GPU
completion/readback or prove a visible contribution at every pixel. Cloud and
geometry occlusion, title DoF strength and fog/material guards can legitimately
produce little or no visual change. The trace adds no GPU readbacks or waits.
