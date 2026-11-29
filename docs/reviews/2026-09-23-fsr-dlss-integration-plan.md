# FSR and DLSS upscaling integration plan

Research and source inspection: 2026-09-23. This is an implementation plan, not a claim that the integrations are complete. It describes the current dirty working tree. Companion reviews cover native TAA, MetalFX upscaling, and MetalFX frame generation in this directory.

The parallel reviews establish the starting acceptance work:

- [TAA review](2026-09-23-taa-review.md): the fixed history budget prevents native 4K TAA and retries the failed allocation each frame. Correct this before generalizing the history allocator.
- [MetalFX upscaling review](2026-09-23-metalfx-upscaling-review.md): material sampling lacks scale-dependent mip-bias policy, and a stale recovered-composite assertion prevents the full live GPU suite from completing. Treat mip bias as a quality integration gap requiring image comparisons, not a measured visual regression.
- [Metal frame-generation review](2026-09-23-metal-frame-generation-review.md): actual GPU interpolation and queue/pacing tests pass, but representative gameplay generation remains unproven. A retained run shows generation suppressed by incomplete motion in its sampled records. Shared temporal inputs need gameplay evidence before being considered a complete foundation for new upscalers.

## Recommended implementation

Add **FSR 3.1 upscaling and DLSS Super Resolution to the native Vulkan renderer**, sharing a validated temporal input contract with native Metal. Keep the existing MetalFX implementation as the Apple temporal backend. Finish the shared inputs before exposing either new upscaler in the menu.

The implementation scope includes **FSR and DLSS upscaling and frame generation**, following the requested expansion after this review. Both interpolation providers use the native Vulkan scene inputs and a retained generated/real presentation pair. Preserve the existing Metal frame-generation path through explicit scene, temporal-history, and presentation boundaries. A new native D3D12 renderer remains outside this work.

| Renderer/platform | Planned path | Decision and evidence |
| --- | --- | --- |
| `gta4-native`, Windows/Vulkan | FSR 3.1 first; DLSS SR on compatible NVIDIA devices | This plugin actually records Vulkan commands. AMD documents Vulkan for FSR 3.1; NVIDIA exposes native NGX Vulkan APIs. [AMD FSR 3](https://gpuopen.com/fidelityfx-super-resolution-3/), [NGX Vulkan API](https://github.com/NVIDIA/DLSS/blob/main/include/nvsdk_ngx_vk.h). |
| `gta4-native`, Linux/Vulkan | Same adapters, separately qualified builds and runtime packages | NVIDIA supplies a Linux NGX library. FidelityFX's portable build and shaders need verification against our pinned fork; Vulkan support alone does not prove this repository's Linux build works. [NVIDIA Linux library](https://github.com/NVIDIA/DLSS/blob/main/lib/Linux_x86_64/libnvsdk_ngx.a). |
| `gta4-metal`, macOS | Existing MetalFX temporal scaling; retain FSR1 spatial option | Reuse backend-independent temporal policy, while keeping GPU resources and vendor dispatches native to each API. |
| Windows/D3D12, if a native title renderer is added later | Reassess AMD FSR SDK 2.x and an NGX/Streamline D3D12 adapter | AMD's current SDK 2.3 lists Windows/DirectX 12, with FSR Upscaling 4.1.1 and analytical fallbacks. Do not promise those ML features on the current Vulkan renderer. [AMD FSR SDK requirements](https://gpuopen.com/amd-fsr-sdk/). |
| Other targets and Xenos GPU emulation | Keep current supported presentation paths | Advertise temporal scaling only after that renderer supplies the complete contract and its target passes validation. |

Use the official FidelityFX SDK **v1.1.4 / FSR 3.1.4 Vulkan implementation as the initial reproducible baseline**, or an audited equivalent of the already pinned RexGlue fork. This is a deliberate Vulkan baseline, not a statement that it is AMD's newest release. SDK versions, provider versions, supported APIs, and actual runtime selection must be recorded separately. [Pinned AMD Vulkan API](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v1.1.4/ffx-api/include/ffx_api/vk/ffx_api_vk.h).

Use **direct NGX Vulkan for the initial DLSS SR adapter**. It fits the explicit command-buffer ownership and has a Linux SDK route. Streamline remains a viable future Windows choice, especially for additional NVIDIA features, but its current published build/package instructions and Vulkan interposer path are Windows-oriented. This is an architectural choice for this project, not a claim that NVIDIA requires direct NGX. [Streamline README](https://github.com/NVIDIA-RTX/Streamline/blob/main/README.md), [Streamline Vulkan integration](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideManualHooking.md).

The implementation pins NVIDIA **v310.9.1**, commit `374959484e79a640feaba44c93ac8cfb0a03f5b5`, with verified headers, libraries, production SR/FG runtime files, and license hashes. This release includes a direct NGX Vulkan frame-generation API and Linux FG runtime, so the selected frame-generation path does not require a Streamline interposer. Its [direct Vulkan FG helpers](https://github.com/NVIDIA/DLSS/blob/v310.9.1/include/nvsdk_ngx_helpers_dlssg_vk.h) and [FG programming guide](https://github.com/NVIDIA/DLSS/blob/v310.9.1/doc/DLSS-FG%20Programming%20Guide.pdf) are the implementation references. SDK-enabled compilation and contract tests are distinct from Windows/Linux linking and RTX runtime qualification.

## What already exists, and what is missing

| Area | Source evidence | Consequence |
| --- | --- | --- |
| Active native renderer | `glue/rexglue-sdk-main/src/graphics/CMakeLists.txt:151` gates `rexgpu-gta4-native` on Vulkan; the native Metal plugin is a peer target. | Do the first integration in the title renderer's Vulkan command stream. |
| Temporal title metadata | `include/rex/graphics/gta4_native/temporal_commands.h`; `gta4-recomp/src/gta4_temporal_hooks.inc:26` requests metadata for TAA/MetalFX and checks the temporal capability. | Generalize requests and capabilities for FSR/DLSS; retain actual execution attribution and the existing command ABI. |
| Vulkan capability gap | `src/graphics/gta4_native/graphics_system.cpp:3529` returns image-size capability, with no temporal-input capability; no `kTemporalUpdate` handler is present in that implementation. | Port command validation, owned transport, and consumption before advertising support. |
| Metal temporal inputs | `src/graphics/gta4_metal/temporal/live.h`, `effects.h`, `history.h`, `geometry_history.h`; `tools/metal/temporal_shader_variants.py`. | Reuse verified CPU policy and scene contracts. Port GPU shader outputs, immutable constants, coverage, and resource lifetime to Vulkan. Copying only camera motion is insufficient. |
| Shader generation | `tools/metal/temporal_shader_variants.py:85` evaluates the original vertex program again with prior constants, and emits motion/reactive data from fragment variants. | Vulkan SPIR-V needs equivalent offline variants for stock and override shaders. Existing AIR variants are not Vulkan shader binaries. |
| Existing FSR presenter path | `src/ui/vulkan/vulkan_presenter.cpp:504` wraps the color image as depth and motion; `:539` supplies zero jitter and `:549` resets every dispatch. | This retained compatibility code is not a complete temporal integration. Current `present_effect` allowed values exclude FSR2/3 (`src/ui/presenter.cpp:46`), and the GTA IV startup path chooses FSR1/bilinear. Do not unlock the old route as the new feature. |
| Optional FidelityFX build | `cmake/rexglue_fidelityfx.cmake:50` pins `rexglue/FidelityFX-SDK` at `eee08db1688ac3d1275a70b728f4a8ba22914213`; `src/ui/CMakeLists.txt:134` links available runtime targets to `rexui`. | Audit and pin one SDK ownership path. Move or expose the needed dependency to the renderer adapter. Verify shader artifacts for non-Windows builds; the current script disables automatic compilation there. |
| Older application wrappers | `LibertyRecomp/gpu/upscaler.cpp:283` and `:460` expect D3D12 handles and members absent from `UpscaleParams` in `upscaler.h`; call-site searches found initialization/begin-frame calls but no external `UpscaleFrame` dispatch. | Treat these as historical reference, not a ready integration for the native plugins. Avoid maintaining another independent global upscaler state. |
| Old dependency checkout | `tools/DLSS` and `tools/FidelityFX-SDK` are empty submodule directories here. | Fetching/building SDKs and packaging runtime artifacts are still implementation tasks. This review did not initialize them. |
| Current settings | `gta4-recomp/src/gta4_app.cpp:177` permits `native`, `fsr1`, `metalfx`; startup at `:640` restricts temporal AA to Metal. | Add explicit backend capability negotiation and new quality settings. FSR1's `ultra_quality` and RCAS controls must not silently become temporal vendor controls. |

Paths abbreviated to `src/`, `include/`, `cmake/`, and `gta4-recomp/` in this table are relative to `glue/rexglue-sdk-main/`. Line references describe the reviewed snapshot and may shift with subsequent work.

## Shared renderer contract

Extract API-independent temporal types and policies into `include/rex/graphics/gta4_native/temporal/`. Keep Metal and Vulkan resource objects private to their adapters. Existing guest hooks currently include headers from `gta4_metal/temporal`; remove that dependency as part of the extraction.

The Vulkan transport needs more than a new switch case: add command size/device validation and owned frame metadata, then bind per-instance metadata to its draw on the submitting thread before queue handoff. Metal currently handles that association under the renderer lock (`gta4_metal/graphics_system.mm:109`); Vulkan's asynchronous worker must preserve the same identity even when title threads interleave submissions. Do not read a mutable global instance record during replay.

Proposed flow:

```mermaid
flowchart LR
    A[Executed title scene and camera] --> B[Jittered scene color, depth, object motion, masks]
    B --> C[One temporal reconstruction pass]
    C --> D[Title composite and post processing]
    D --> E[Display-resolution HUD]
    E --> F[Output transfer and existing presenter]
    G[Frame identity, exposure, reset state] --> C
```

Preserve the title's authored composite behavior, including DoF, bloom, blur, exposure, and film grain. Audit every sampled scene/depth/auxiliary extent when replacing its scene input with reconstructed output. The reviewed Metal composite contracts are the starting evidence, not proof that Vulkan has the same implementation. Native TAA and temporal upscaling occupy one reconstruction slot; FSR itself replaces the separate TAA stage. [AMD placement and TAA guidance](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/super-resolution-upscaler/).

| Contract field | Proposed canonical representation | Integration requirement |
| --- | --- | --- |
| Identity | Device/view, real scene sequence, epoch, actual render timestamp | Advance on new game scenes, never on repeated presents or generated frames. |
| Dimensions | Actual render rectangle, allocation extent, output rectangle, maximum configuration extents | Select before scene render-target creation. SDK output is display resolution; quality must reduce real scene work. |
| Color | Scene-only linear FP16 before title tone mapping, with an explicit color-domain tag | Derive SDK flags from this input domain, independently of whether the monitor uses HDR. |
| Depth | Dedicated sampled device-depth image plus reversed/infinite flags and camera metadata | Capture the authoritative main scene depth; never reinterpret color as depth. Validate sample resolve behavior and Vulkan depth aspects. |
| Motion | Unjittered current-to-previous displacement in render pixels, with explicit validity/coverage | Preserve previous object and bone constants; account for deformation and dynamic vertex data, not just camera transforms. Invalid motion must not be silently called valid. |
| Jitter | Actual displacement used to rasterize the current scene, in render pixels | One owner chooses it before geometry; each SDK adapter applies only the documented convention conversion. Keep HUD and unrelated offscreen views outside the main-scene jitter domain. |
| Reactivity/composition | Separate masks with defined semantics | Reuse source classification, then map or generate vendor-specific masks; water, particles, animated textures, transparency and emissive changes need validation. |
| Exposure | Explicit pre-exposure convention plus scalar or GPU exposure resource | Translate the title adaptation contract deliberately. Copying a MetalFX exposure value without comparing vendor semantics is not sufficient. |
| Camera | Actual execution projection/inverse view, near/far, explicit FOV units | Existing metadata stores FOV in degrees; FSR dispatch expects radians. Generate conversion reference values with Python. |
| Lifetime | Immutable frame input handles and GPU completion ownership | Color, depth, motion, constants, output, and SDK context outlive their last GPU use. |
| Result | Requested backend, effective backend, encoded/failed state, reset reason | A fallback must be observable and must not advance temporal history as a successful vendor dispatch. |

Start temporal modes with a single-sample main scene, consistent with the current temporal AA policy. Keep reflection AA independent. Treat adding mixed MSAA/temporal modes as additional work requiring coherent depth/motion selection at edges. Validate Vulkan attachment limits before choosing an MRT layout; the Metal motion/UI attachment indices are not a portable allocation policy.

Before implementing conversion code, produce Python reference fixtures for all coordinate transforms, motion direction, jitter signs, projection/depth conversions, resource sizes/alignment, and timing units. The fixtures should include moving objects with a fixed camera and a moving camera with fixed objects. Do not derive constants or buffer layouts mentally.

The adapters intentionally retain vendor-specific scaling. Direct NGX consumes motion scaled to pixels, while Streamline's common constants use a different normalization contract. A future Streamline adapter must not reuse direct-NGX scale values blindly. [NGX Vulkan evaluation fields](https://github.com/NVIDIA/DLSS/blob/main/include/nvsdk_ngx_helpers_vk.h), [Streamline DLSS constants](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS.md).

## FSR adapter

Create a renderer-owned `FsrUpscalerVulkan` with explicit probe, configure, dispatch, reset, and deferred destruction operations. It records into the native graphics command buffer after ending any active render pass. Start on the existing graphics queue; measure before introducing asynchronous compute.

- Create a FidelityFX Vulkan backend with the actual physical device, logical device, and function resolver. Pass true resource descriptions, states, formats and subresources.
- Query quality-mode dimensions and jitter phase/offset through the pinned SDK API. Keep the existing title minimum scene extent as a product constraint and report an effective fallback when it cannot be met.
- Configure maximum render and output sizes for the supported configuration. Do not allocate the maximum using the smallest quality mode.
- Supply actual scene color, depth, motion, reactive/composition masks, exposure, frame timing, projection metadata and reset state. Use provider debug messages and record the provider version.
- Keep history across continuous frames. Reset for camera cuts, view/epoch changes, resource/format changes, renderer switches, skipped invalid scenes, and canceled/failed command submission.
- Choose material mip bias for the real scale and texture class, preserve authored bias, and exclude HUD/render-target lookups where inappropriate. AMD documents scale-dependent bias as a quality recommendation; validate detail against shimmer rather than treating its example as universally correct.
- Apply sharpening once, under an explicit FSR control. Do not subsequently run the FSR1 presenter upscale or a second temporal AA pass.

The required descriptors, flags, timing units, dimension queries and jitter queries are defined in AMD's [pinned upscaler API](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v1.1.4/ffx-api/include/ffx_api/ffx_upscale.h); state/resource wrapping is defined in its [Vulkan backend API](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v1.1.4/ffx-api/include/ffx_api/vk/ffx_api_vk.h). The [FSR source guide](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v1.1.4/docs/techniques/super-resolution-upscaler.md) explains reset, exposure, jitter, and mip-bias behavior.

## DLSS adapter

Create `DlssUpscalerVulkan` behind an optional build feature and runtime capability result. Reuse the same title scene inputs and boundary as FSR. Use one serialized NGX owner per Vulkan device and per-view feature history.

1. Before Vulkan instance/device creation, query the pinned NGX SDK's required feature extensions and support. Extend `src/ui/vulkan/vulkan_instance.cpp` and `vulkan_device.cpp` to merge supported requirements. Unsupported DLSS must leave normal renderer initialization usable.
2. Initialize against the actual Vulkan handles and a writable application data directory. Use this project's stable project identifier through the documented project-ID route; do not invent an NVIDIA-issued app ID.
3. Query actual DLSS capability and optimal render settings on the selected adapter. DLL presence or vendor identity alone is not a support test.
4. Create and evaluate the SuperSampling feature with real image views/subresources, scene inputs, pixel jitter, depth convention, HDR-input flag, exposure, motion scale and reset state. Serialize NGX access and restore/invalidate native encoder state after external SDK recording.
5. On resize or quality change, retire old features after GPU completion. On errors, select an explicit available fallback and reset its history; record the reason.

The SDK documents initialization, project identity, threading and extension negotiation in [NGX Vulkan](https://github.com/NVIDIA/DLSS/blob/main/include/nvsdk_ngx_vk.h). Its [Vulkan helpers](https://github.com/NVIDIA/DLSS/blob/main/include/nvsdk_ngx_helpers_vk.h) provide image-view wrappers and SuperSampling create/evaluate calls. NVIDIA's [DLSS integration guide](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS.md) also establishes the required color/depth/motion/output inputs, capability query and optimal-settings workflow.

Pin a release SDK and production runtime package together during implementation. `main` links above are research references, not build pins. Record checksums, CPU architecture, driver/runtime compatibility and the vendor redistribution terms for the actual package. The SDK sources alone do not establish that the release artifact is installed or runnable. Qualify Windows and native Linux independently.

## Implementation sequence and acceptance gates

| Step | Concrete work | Gate before proceeding |
| --- | --- | --- |
| A. Resolve review blockers | Address confirmed TAA/MetalFX/frame-generation findings before extracting affected policies. Keep focused reproductions. | Reproductions pass; supported resolutions do not silently fall back. |
| B. Shared temporal metadata | Extract CPU policies, extend request/capability negotiation, transport and validate temporal commands in Vulkan. | Camera cuts, repeated scenes, UI/reflection exclusion, view changes and canceled submissions have deterministic tests. |
| C. Vulkan temporal resources and shaders | Add render-sized depth/motion/masks, prior constant ownership, stock/override SPIR-V variants, attachment layouts and shader cache keys. | GPU captures prove object/bone motion and scene coverage; validation reports no attachment, format, barrier or lifetime errors. |
| D. Scene/composite split | Reconstruct before the identified title composite, adapt downstream extents, retain display-sized HUD and authored post processing. | GTA IV, TLAD and TBoGT composite variants are correct in SDR/HDR, with no UI accumulation or resolution mismatch. |
| E. FSR dispatch | Audit SDK fork/build, add renderer-owned adapter, dimension/jitter queries, masks/exposure and reset handling. | Real gameplay has non-reset accumulation, verified reduced scene resolution, expected output size, measured overhead and explicit fallback status. |
| F. DLSS dispatch | Add early NGX probing, device extensions, packaging, Vulkan feature lifecycle and evaluation. | RTX capture proves execution and temporal input correctness; non-RTX/missing-runtime cases remain functional. |
| G. Settings and release validation | Expose only qualified modes, add version/effective-backend diagnostics, archive performance and image evidence. | Platform/quality matrix below passes; runtime artifact and clean-build checks are reproducible. |

Do not add a menu label after merely linking a library. Completion requires an actual SDK dispatch using correct title data, continuous history in gameplay, correct downstream composition, and observable behavior on unsupported configurations.

## Settings, diagnostics and fallback

Extend the canonical `gta4_native_upscaler` selector with explicit FSR temporal and DLSS values. Add temporal quality choices distinct from FSR1's legacy selector; query the selected backend for valid modes and dimensions. Preserve saved user preference separately from the effective backend and fallback reason. Temporal upscalers own AA, so combinations with an independent TAA pass or SSAA must be resolved before creating scene targets.

Initially make changes require restart, matching the current upscale lifecycle. Add hot reconfiguration only with tested feature retirement, image recreation and history reset. Keep FSR/DLSS settings independent of MetalFX frame-generation settings.

Per-frame diagnostics should report effective provider, SDK/provider version, render/output extents, actual jitter, motion coverage, reset reason, input color/exposure convention, successful dispatch, and CPU/GPU timing. Bound routine logs and expose counters for fallback and reset frequency. Profile scene-render time and vendor dispatch separately from presentation waits.

For a failed mid-frame dispatch, output the current scene through a defined spatial fallback and mark history invalid. Repeated initialization failures should not repeatedly allocate the same resources every frame. Allocate histories and per-frame resources from a preflight budget based on actual formats, extents and in-flight ownership; use Python reference calculations and API-reported allocation sizes.

## Verification matrix

- **Inputs and motion:** fixed scene with jitter only; fixed camera with moving car/pedestrian; skeletal animation; camera pan; camera cut; LOD/streaming appearance; dynamic geometry; changing shadow/reflection content; thin fences and distant signs.
- **Transparency and light:** rain, smoke, muzzle flashes, fire, water, glass, particles, neon/emissive surfaces, night driving, interior/exterior exposure changes. Inspect masks and history rejection alongside final images.
- **Composition:** HUD/text/radar/phone/menu overlays, cinematics, loading transitions, subtitles, DoF/motion-blur toggles, film grain, bloom, and every supported episode's composite family.
- **Resources:** supported output/quality extents including 4K and ultrawide, resize/restart, minimized window, fullscreen change, GPU pressure, frame-slot saturation, canceled submission, and SDK initialization/dispatch failure.
- **Platforms:** AMD/Intel/NVIDIA Vulkan for FSR; supported RTX on Windows and native Linux for DLSS; unsupported GPU and absent runtime packages. Run Vulkan validation and capture the vendor dispatch on representative hardware.
- **Performance:** compare identical scenes against native rendering and FSR1; record scene resolution, render cost, upscaler cost, memory and real rendered FPS. A quality mode must reduce actual scene work, not downsample the final image before upscaling it.

CPU/unit tests can establish contracts and lifecycle. They cannot certify vendor GPU execution or image quality. This planning pass performed source/call-graph and primary-source research; it did not run FSR or DLSS on supported hardware. The parallel Metal reviews record their own focused build/test evidence and remaining gameplay validation needs.
