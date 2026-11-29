# Depth-of-field review, 2026-09-22

Reviewed the pinned FusionShaders assembly, Xbox depth decoding and constant
offsets, the half-scene producer hook, Metal recording, Vulkan recording and
resource retirement, composite bypass adapters, and runtime diagnostics.

## Findings addressed

1. **Vulkan omitted the implicit half-scene from texture retirement protection.**
   `NativeCommand::postfx_half_scene` retained the CPU resource, but
   `VisitProtectedTextureGenerations` visited only resolves, depth handoffs,
   presentation and title-bound samplers. Releasing/replacing the guest texture
   while a composite remained queued could retire its GPU-only contents despite
   the pending DoF read. The shared generation visitor now includes the half-scene
   in queue reference counts and current-frame protection. A regression covers
   replacement, duplicate queued composites, partial retirement, sampler aliases
   and packed-depth dependencies.

2. **Shared-constant hashing and its coverage test omitted newer modern-effect
   fields.** Added LUT/cloud addresses, cloud dimensions, effect/reflection flags
   and viewport words to the padding-independent encoding and field-coverage
   test. Full key equality already prevented incorrect constant reuse; this fixes
   avoidable hash collisions and restores complete regression coverage. The DoF
   bypass flag remains part of both equality and hashing.

3. **Two wiring tests described the older implementation.** The manifest test now
   expands the forward-fog hash include. The execution-log test verifies logging
   after each actual Vulkan draw, matching the current diagnostic contract.

## Validation

- All four reference assembly SHA-256 hashes match the pinned provenance.
- Fresh GLSL compilation and SPIR-V validation match the embedded Vulkan shader.
- The generated Metal pass manifest matches the current GLSL source hash.
- All 20 supported composite adapters conditionally consume the upgraded scene.
- Seven GPU fixtures passed on Metal and Vulkan/MoltenVK on Apple M1 Pro against
  an independent instruction-by-instruction translation of the reference.
  Maximum reference error: `0.00001097` per float component, below `0.00002`.
  Maximum Metal/Vulkan difference: `0.0000019073486328125`.
- The Metal runner also verified source preservation and rejection of invalid
  constants/missing required half-scene input.
- `modern_shader_tests`: 37 cases, 48,260 assertions passed.
- `native_pacing_tests`: 55 cases, 18,469,494 assertions passed.
- `modern_shader_wiring_test.py`: seven checks passed.
- `macos-release` targets `LibertyRecomp`, `modern_shader_tests`,
  `native_pacing_tests` and `rex-metal-dof-test` built; final app signature,
  architecture and dependency audit passed. No configuration or PPC regeneration
  was requested for these fixes. The first packaging attempt encountered an
  `install_name_tool` runtime-path conflict while the shared bundle was changing;
  final verification was performed after the build processes finished.

Logs and reviewed source hashes are in `captures/dof-review-20260922/`. Numerical
fixtures and outputs are in `/tmp/liberty-dof-review/`. Reproduction commands and
the supported reference configuration are documented in `docs/modern-dof.md`.

These checks validate the planar FusionFix DoF algorithm and reviewed host
integration. They do not establish visual equivalence for optional PC radial or
force-blur settings, or demonstrate activation in a live gameplay scene. No game
instance was launched or restarted for this review. In-game execution can be
confirmed with the trace described in `runtime-logging.md`; zero authored blur
legitimately runs only the stipple pass.
