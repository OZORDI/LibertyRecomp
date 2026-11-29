# Actual FSR Vulkan GPU qualification — 2026-09-23

The real adapter and pinned SDK execute SR and frame generation successfully on
Apple M1 Pro through MoltenVK. Both staged-library modes pass: analytic FG input
and **actual SR output feeding FG**, each with **16 real frames, 14 generated
outputs, 1,474,884 checks, and zero Vulkan synchronization-validation errors**.
This is a component GPU result, not a gameplay or presentation-pacing qualification.

The passing production run loads the actual
`glue/rexglue-sdk-main/out/mac-arm64/libamd_fidelityfx_vk.dylib` and
`/usr/local/lib/libvulkan.1.4.335.dylib`; both loaded paths appear in the test log.
The tested production SDK SHA-256 is
`47dc5e1e527116bc187a1f7a5541e55487ca5493738c548947c6d402abbe6ecc`.
The executable exited 0 and retained its complete output at
`/tmp/liberty-fsr-gpu/sr-fg-production.log`. This verifies the production SDK's
GPU component behavior, while complete packaged-app qualification remains below.
That production result applies to its recorded hash. Subsequent staged-library
runs are recorded below, including the concurrent package-writer limitation.

## Reproducible defects found and corrected

**Loader mismatch.** The original `libamd_fidelityfx_vk.dylib` depended directly
on `libMoltenVK.dylib`, whereas the native renderer creates Vulkan objects through
the Vulkan loader. The pinned SDK calls global physical-device Vulkan functions
as well as device functions resolved through the adapter. Passing loader-managed
handles into direct-ICD entry points is not a coherent integration. The main CMake
configuration now selects the same `/usr/local/lib/libvulkan.dylib` loader for the
SDK, and the final production run verifies that configuration. The earlier
isolated proof copied the existing SDK dylib, changed only that load
dependency to `@rpath/libvulkan.1.dylib`, and ad-hoc signed the copy. SDK code,
shader permutations, and exported API calls were not mocked or replaced.

**Logical-device features.** The SDK chooses some shader permutations from
physical-device support. Corresponding logical-device features must actually be
enabled. The parallel device review added `shaderFloat16`, `shaderInt16`, and
storage-image read/write-without-format support to production's supported-feature
negotiation, alongside the existing extended-storage-image-format capability.
The fixture enables that exact set. Subgroup extended types, subgroup size
control, and forced wave64 are not enabled in the passing run. The pinned Vulkan
SDK's shader-model selection does not choose its forced-wave64 variants.

**Duplicate frame-generation input registration.** The initial FG dispatch
registered the same scene-only image as both `presentColor` and `HUDLessColor`.
The SDK tracked their layouts separately and generated conflicting transitions,
which the validation layer rejected as `VUID-VkImageMemoryBarrier-oldLayout-01197`.
The adapter now leaves `HUDLessColor` empty. The supplied present color is already
HUD-free, and the renderer composites UI after generation. In the pinned public
header, this optional resource is specifically for extracting UI from a backbuffer.
AMD documents separate UI composition and optional HUD-less extraction as
different integration methods. [AMD FSR 3.1.4 integration and UI guidance](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/super-resolution-interpolation/).

## Executed fixture

`tools/vulkan/fsr_gpu_test.cpp` directly compiles and links
`temporal/fsr_vulkan.cpp` with both SDK implementation macros. It calls the real
quality/jitter queries, creates actual contexts, records SR and optical-flow/frame
interpolation dispatches, submits them to a real queue, commits adapter history
only after submission succeeds, waits on a fence, and reads back GPU outputs.
The `--frame-generation` run supplies an independent analytic scene-only present
color at output resolution to isolate exact FG midpoint behavior. The separately
executed `--chained-upscale` run feeds the actual SR output image into FG and
checks the image visibility/layout boundary between those real SDK dispatches.

The SDK source pin is `eee08db1688ac3d1275a70b728f4a8ba22914213`. The runtime reports
**SR 3.1.4** and **FG 1.1.3**. The fixture uses performance-mode 64×64 input and
128×128 output, FP16 scene color and motion, and R32 device depth. It queries the
actual SDK jitter sequence and supplies current-to-previous motion in render
pixels. Eight uniform frames are followed by eight moving-object frames, with an
explicit reset at each sequence's first frame. The remaining frames reuse
history. AMD specifies render-resolution motion and explicit reset on camera
discontinuities. [AMD temporal upscaler input contract](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/super-resolution-upscaler/).

Python-parsed results from `/tmp/liberty-fsr-gpu/sr-fg-production.log`:

| Check | Actual result |
| --- | --- |
| Real SR outputs checked | 16 |
| Generated outputs checked | 14; reset frames correctly seed history |
| Uniform SR maximum channel error | 0.00048828125 |
| Uniform generated color error | 0 |
| Largest SR moving-object centroid error | 0.2532134 output pixels |
| Generated moving-object centroid error | 0 for every checked midpoint |
| Vulkan synchronization-validation errors | 0 |

The rejected pre-fix run is retained at
`/tmp/liberty-fsr-gpu/sr-fg-isolated.log`; the standalone SR pass is at
`/tmp/liberty-fsr-gpu/sr-isolated.log`. The first passing isolated SR+FG result is
at `/tmp/liberty-fsr-gpu/sr-fg-fixed.log`. Those failures are not suppressed in the
fixture: validation errors fail the run before submitting the erroneous FG work.

Build command for the production-library fixture, executed from the repository
root (`/tmp/liberty-fsr-gpu/build-production.log`):

```sh
/opt/homebrew/opt/llvm/bin/clang++ -std=c++23 -O2 -DNDEBUG \
  -DREX_HAS_FIDELITYFX_VULKAN=1 -DREX_HAS_FIDELITYFX_FRAMEGENERATION=1 \
  -isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk \
  -I/usr/local/include -I/opt/homebrew/include \
  -Iglue/rexglue-sdk-main/src -Iglue/rexglue-sdk-main/include \
  -Iout/dependencies/fidelityfx-sdk-eee08db1688ac3d1275a70b728f4a8ba22914213/ffx-api/include \
  tools/vulkan/fsr_gpu_test.cpp \
  glue/rexglue-sdk-main/src/graphics/gta4_native/temporal/fsr_vulkan.cpp \
  glue/rexglue-sdk-main/out/mac-arm64/libamd_fidelityfx_vk.dylib \
  /usr/local/lib/libvulkan.1.4.335.dylib \
  -Wl,-rpath,/Users/Ozordi/Downloads/LibertyRecomp/glue/rexglue-sdk-main/out/mac-arm64 \
  -Wl,-rpath,/usr/local/lib \
  -o /tmp/liberty-fsr-gpu/fsr-gpu-production-test
env VK_ICD_FILENAMES=/usr/local/share/vulkan/icd.d/MoltenVK_icd.json \
  /tmp/liberty-fsr-gpu/fsr-gpu-production-test --frame-generation \
  > /tmp/liberty-fsr-gpu/sr-fg-production.log 2>&1
```

GPU execution requires the normal unrestricted GPU access used by the other
headless tests. The fixture does not modify game settings, title assets, the stock
shader cache, or the user's running game.

## Staged application libraries

The final two component runs both loaded the application's actual
`Contents/MacOS/libamd_fidelityfx_vk.dylib` and
`Contents/Resources/vulkan/lib/libvulkan.1.dylib`. Their absolute paths appear in
both logs. The ICD was explicitly selected from the same bundle's
`Contents/Resources/vulkan/share/vulkan/icd.d/MoltenVK_icd.json`.

| Staged run | Exit / frames / checks | Maximum generated uniform error | Maximum generated moving centroid error | Synchronization-validation errors |
| --- | --- | --- | --- | --- |
| Analytic present color | 0 / 16 real + 14 generated / 1,474,884 | 0 | 0 output pixels | 0 |
| Actual SR output into FG | 0 / 16 real + 14 generated / 1,474,884 | 0.00048828125 | 0.0100977 output pixels | 0 |

Complete logs are `/tmp/liberty-fsr-gpu/sr-fg-staged.log` and
`/tmp/liberty-fsr-gpu/sr-fg-staged-chained.log`; the standalone build log is
`/tmp/liberty-fsr-gpu/build-staged.log`. Both retain the same SR measurements as
the production result above. The stock shader cache remains byte-identical at
`a84017cf07263f14784cc7a03befdbd3993959bbd3390b33cf6372653f37eb79`.

The test executable was built outside the signed app at
`/tmp/liberty-fsr-gpu/staged-qualification-20260923/MacOS/fsr-gpu-test`, linking
the staged SDK and staged loader instead of the development-library arguments
in the compile command above. Sibling `Resources` and `Frameworks` symlinks
pointed into the actual app, and the fixture's `MacOS/libamd_fidelityfx_vk.dylib`
symlink pointed to the staged SDK. This reproduces their existing
`@executable_path` dependencies without changing signed files. The first layout
attempt omitted `Frameworks`, so bundled MoltenVK could not resolve its C++
runtime and instance creation failed; adding the missing external symlink fixed
that fixture issue. No app dependency or SDK workaround was applied.

```sh
env VK_ICD_FILENAMES='/Users/Ozordi/Downloads/LibertyRecomp/out/build/macos-release/LibertyRecomp/Liberty Recompiled.app/Contents/Resources/vulkan/share/vulkan/icd.d/MoltenVK_icd.json' \
  /tmp/liberty-fsr-gpu/staged-qualification-20260923/MacOS/fsr-gpu-test \
  --frame-generation > /tmp/liberty-fsr-gpu/sr-fg-staged.log 2>&1
env VK_ICD_FILENAMES='/Users/Ozordi/Downloads/LibertyRecomp/out/build/macos-release/LibertyRecomp/Liberty Recompiled.app/Contents/Resources/vulkan/share/vulkan/icd.d/MoltenVK_icd.json' \
  /tmp/liberty-fsr-gpu/staged-qualification-20260923/MacOS/fsr-gpu-test \
  --chained-upscale > /tmp/liberty-fsr-gpu/sr-fg-staged-chained.log 2>&1
```

**Artifact identity limitation.** Another active user thread changed/built files
during this interval. The staged SDK SHA-256 changed from
`7373d5d39ec27280c4be1a837cae30f78a24c7be32b5f4928b0eefdaca855488`
before the runs to
`f132d7fbfd6ebfa779677f3c52de83acc855b25444d8f130bdbe2e1ddc6caf17`
after them. Both runs succeeded, but they cannot be attributed to one immutable
final SDK artifact. The bundled loader remained
`84303c4d3e7d962a7f4212f7a00d592c0cac08a0a7bcebf4302d4d97300b216c`,
and bundled MoltenVK remained
`43d02c47baa00a4a00e33c3df49ea0e89dd936f8e9836873a2e6c78671b6fe0c`.
Further reruns stopped at the root agent's direction after the source snapshot
was committed as `1922957d`; this local report does not claim a uniquely frozen
signed package or a gameplay acceptance result.

## Remaining qualification

This synthetic scene does not exercise every title draw, deformation, material,
exposure transition, UI blend, or native renderer submission branch. It does not
measure real/generated display cadence or full-resolution performance. A current
packaged-app run remains necessary to verify complete producers, private audit
submission, vendor dispatch, HUD composition, and final presentation together.
Passing this AMD SDK test does not establish NVIDIA DLSS support on Apple hardware.
