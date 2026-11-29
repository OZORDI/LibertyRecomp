# Direct NGX Vulkan integration

The native Vulkan adapters implement DLSS Super Resolution and single-frame DLSS
Frame Generation through NVIDIA NGX. They use the public
[DLSS v310.9.1 SDK](https://github.com/NVIDIA/DLSS/tree/v310.9.1), pinned to source
commit `374959484e79a640feaba44c93ac8cfb0a03f5b5`. The consumed headers, static
library, production SR/FG libraries, and license are checked against the hashes
in `rexglue_dlss_hashes.cmake`. Nothing in this integration modifies the stock
shader cache.

The SDK includes a direct Vulkan frame-generation API; Streamline is not required
for this path. The primary references are NVIDIA's
[FG programming guide](https://github.com/NVIDIA/DLSS/blob/v310.9.1/doc/DLSS-FG%20Programming%20Guide.pdf)
(internally labeled version 310.7.0),
[Vulkan FG helper](https://github.com/NVIDIA/DLSS/blob/v310.9.1/include/nvsdk_ngx_helpers_dlssg_vk.h),
and [NGX Vulkan API](https://github.com/NVIDIA/DLSS/blob/v310.9.1/include/nvsdk_ngx_vk.h).
The integration requests one interpolated frame between real frames; it does not
claim multi-frame generation.

`dlss_bootstrap` queries the selected physical device and enables each feature's
required instance/device extensions before creation. SR and FG remain separately
available. NGX initialization uses a stable project UUID and writable per-user
data directory. Device initialization is shared and reference counted; all NGX
calls are serialized. Each provider owns its own parameter map and feature.
Feature creation uses an independently submitted command buffer whose completion
is awaited before use. Reconfiguration and release retire GPU work first.

`DlssUpscaler` queries the SDK's optimal/minimum/maximum resolution for the chosen
quality. Its input contract requires linear scene color, matching device depth,
complete current-to-previous object and camera motion in render pixels without
jitter, and a distinct storage output. It supplies pixel jitter, pre-exposure,
frame duration, reset, and optional current-color bias. The feature consistently
uses auto-exposure. It validates formats, extents, image aspects, aliasing, and
metadata before dispatch. See NVIDIA's
[SR guide](https://github.com/NVIDIA/DLSS/blob/v310.9.1/doc/DLSS_Programming_Guide_Release.pdf)
and [SR Vulkan helper](https://github.com/NVIDIA/DLSS/blob/v310.9.1/include/nvsdk_ngx_helpers_vk.h).

`DlssFrameGenerator` consumes display-sized, postprocessed color without HUD,
matching depth/motion, verified camera position/basis, unjittered projection and
reprojection matrices with their inverses, and explicit projection jitter.
Resources enter and leave NGX in `GENERAL`; the renderer owns surrounding barriers
and binding-cache invalidation. The guide's required-input section and individual
`MvecScaleX/Y` definitions specify pixels, so pixel vectors use scale one. This
resolves a conflicting normalization comment in the generic options struct.
The Vulkan creation helper omits the documented internal render dimensions and
dynamic-resolution fields; the adapter sets them explicitly before `CreateFeature1`.
Reset/first frames seed history and never advertise an interpolated presentation.
NGX may also detect a scene cut itself and return a copy of the current frame.
Its guide documents that behavior and an optional GPU `OutputDisableInterpolation`
buffer. This integration does not read back that optional buffer; a submitted
nonreset pair alone is therefore not proof of newly interpolated pixels.

Both providers advance history only after `OnSubmitted(sequence)`. A discarded
evaluation invalidates the feature because CPU-side NGX state may already have
advanced. The caller resets the abandoned command buffer before `OnDiscarded`,
then reconfigures before trying again. Unavailable SDKs, unsupported devices,
incomplete motion, invalid metadata, and failed evaluations produce explicit
unavailable/error results rather than fabricated temporal output.
If accepted GPU work cannot be retired even through a device-idle wait, the
existing fatal host-GPU-error mechanism terminates without running resource or
device destructors against potentially pending work. Successful waits and
confirmed device loss continue through normal cleanup.

The Vulkan presenter accepts immutable generated/retained-real FP16 images via
`VulkanGuestOutputRefreshContext::SetGeneratedFrame`. The renderer must composite
the current game HUD onto both after interpolation and retain the shared lease
through producer completion. Both images are submitted with the mailbox image,
share its access timeline, and are retained through all display reads. The
presenter queues generated then real on FIFO surfaces, preserves the pending
real image when a newer scene arrives, and acknowledges the publication only
after the real image reaches queue-present. The common pacer supplies equal
spacing; a scheduled paint request ensures the real frame is delivered even when
the game pauses. Host UI drawers still execute at swapchain resolution. See
the FG guide's presentation section and the Vulkan
[timeline submission specification](https://docs.vulkan.org/refpages/latest/refpages/source/VkTimelineSemaphoreSubmitInfo.html).

`REXGLUE_ENABLE_DLSS` is opt-in for native Windows/Linux x86_64 and aarch64. The
CMake helper links NGX once into the runtime and stages the production SR/FG
libraries plus license beside the executable. It supports sibling application
targets through properties on a global imported SDK target. Apple and Android
builds report the provider unavailable.

Validation distinguishes source/API compatibility from hardware qualification.
The actual SDK-enabled SR, FG, and bootstrap sources passed syntax compilation
against the pinned NVIDIA headers. The Vulkan presenter/device/instance sources
also passed syntax checks. A standalone CMake fixture checked package hashes and
sibling-target runtime staging. Contract tests cover invalid temporal inputs,
uninitialized lifecycle, immutable pair ownership requirements, failed-paint
retry ordering, surface changes, and common-pacer spacing. macOS cannot link or
execute these Windows/Linux NVIDIA runtimes; an enabled target-platform link,
RTX run with validation, motion/HUD inspection, and measured presentation pacing
remain separate qualification requirements. Full title behavior additionally
depends on the native renderer's temporal shader outputs and dual HUD replay.

The final standalone contract run completed successfully with
`DLSS input, lifecycle, and generated-frame delivery contracts passed`. The same
test is registered as `dlss_temporal_contract_tests` in the main CMake build.
Final syntax checks also covered the provider-independent frame-generation helper
and the NGX initialization/teardown completion paths. These checks do not substitute
for an SDK-enabled Windows/Linux link or an RTX execution capture.

The provider-independent `VulkanFrameGeneration` helper owns FSR and NGX FG
dispatch and a bounded, lazy pool of immutable frame resources. FG provider
selection is independent of SR provider selection. Each lease contains raw
generated/real scenes for HUD replay plus distinct presentation destinations for
the native renderer's final color/EDR conversion. The renderer reports actual
layouts and calls `FinishForPresentation` after that conversion; `Publish`
requires both successful submission and completed recording of the presentation
barriers. A failed SDK encode still retains any partially recorded resources and
requires a submission/discard notification. The next valid evaluation resets
history or recreates the affected SDK feature as required.

Paired provenance is derived after the refresh callback from the submitted pair,
so selecting frame generation cannot falsely mark an ordinary real frame as
paired. The same observed flag controls producer admission when the frame-rate
limit is unlimited. Event-driven Vulkan presentation also schedules remaining publication
demand after the retained real frame: a newer scene's wakeup may have been used
to draw that real frame. This avoids stranding the newer scene when the renderer
is waiting for its presentation acknowledgment.

Settings capability queries use independent SDK instances. NGX checks actual
selected-device feature availability; FidelityFX creates and destroys a small
FP16 SDR frame-generation context. The native renderer caches that result for
the device lifetime. Querying support preserves the live provider's history.
A repeated composite also preserves any recorded output lease until submission
or discard instead of losing resources referenced by the command buffer.

The shared native Vulkan device now enables supported `shaderFloat16`,
`shaderInt16`, and storage-image reads/writes without declared formats. The
FidelityFX backend queries physical capabilities when selecting its shaders;
leaving those logical-device features disabled made its selected SPIR-V invalid.
Python inspection of the generated SR/FG modules confirmed these capabilities.
Vulkan explicitly requires enabling the
[FP16 arithmetic feature](https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceShaderFloat16Int8Features.html)
before using it. The pinned FidelityFX backend reports shader model 5.1, so its
components do not select the wave64 permutations that require model 6.6;
subgroup-size features are therefore not additional availability requirements.

Linux staging deliberately retains NVIDIA's versioned library filenames.
The FG guide's deployment section names `libnvidia-ngx-dlssg.so.<ver>`, and
[NVIDIA's native Linux deployment example](https://docs.nvidia.com/datacenter/tesla/driver-installation-guide/gaming.html#dlss-update-native)
places versioned SR payloads beside the executable without an unversioned
symlink. Inspection of the pinned static loader finds the driver library name
`libnvidia-ngx.so.1`; the packaged feature binaries carry the versioned names.
