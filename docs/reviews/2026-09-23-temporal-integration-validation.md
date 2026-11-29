# Temporal integration validation — 2026-09-23

## Frontend

The Display menu uses one **Upscaler**, one **Upscaling Quality**, and one **Frame Generation** setting. FSR 3.1 and DLSS share the existing upscaler selector. The quality row resolves to the selected provider's existing CVar and preset list. The frame-generation row resolves to MetalFX's Boolean or the Vulkan provider selection. Separate temporal-quality and Vulkan-frame-generation rows are removed.

Choices use capabilities queried from the instantiated renderer/device, not the pending renderer preference. MetalFX temporal reconstruction uses Apple's actual device-support query; frame generation has its own capability. Unsupported frame-generation hardware has no frame-generation row. DLSS and FSR temporal choices appear only when their built runtime and current device report support. Native TAA has a separate capability from MetalFX.

The frontend compiles with both vendor menu flags enabled. The regression fixture executes the production query, selection, visibility, mutation and persistence functions; only the runtime/device boundary is mocked. Both the actual-build and all-provider variants passed, retaining the existing renderer, anti-aliasing, touch and save/reload checks.

Command: `python3 glue/rexglue-sdk-main/tests/regression/touch_frontend_activation_runtime_test.py`.
Log: `/tmp/liberty-frontend-temporal-regression.log`.

## GPU and contract checks

- Metal components: 661 cases / 4,033,717 checks passed.
- Metal live integration: 79 cases / 3,466,706 checks passed.
- Production Vulkan scene/background/coverage compute: 13 cases / 1,550 checks, zero synchronization-validation errors.
- Actual production FidelityFX runtime: 16 real frames / 14 generated frames / 1,474,884 checks, zero synchronization-validation errors. Moving generated objects matched expected midpoint positions. This tests the real adapter and real SDK, not a mocked vendor implementation. Log: `/tmp/liberty-fsr-gpu/sr-fg-production.log`.
- Vulkan input contracts: 28 checks passed.
- Temporal archive parser: 64 checks passed against all 2,699 published records.
- DLSS descriptor, lifecycle and generated-frame delivery contracts passed. SDK-enabled source checks passed; Windows/Linux enabled linking and RTX execution remain unverified on this Mac.

The FSR GPU test caught conflicting image-layout transitions caused by registering the same HUD-free scene image again as optional HUD-less extraction input. Leaving the optional extraction resource empty follows the pinned SDK's single-source branch and eliminated the validation error.

See the [FSR implementation and primary sources](2026-09-23-fsr-vulkan-implementation.md), [Metal implementation and primary sources](2026-09-23-metal-temporal-implementation.md), and [DLSS implementation and primary sources](2026-09-23-dlss-vulkan-implementation.md) for exact pins and contracts. Component GPU results do not establish representative gameplay image quality or sustained displayed generated-frame pacing.

## Shader preservation

The original `LibertyRecompLib/shader/shader_cache.cpp` contains **1,356 shaders** and remains byte-identical to the pre-task backup. SHA256: `a84017cf07263f14784cc7a03befdbd3993959bbd3390b33cf6372653f37eb79`. The pre-task override manifest is also byte-identical. The original dirty changes were preserved.

The separate additive Vulkan temporal archive contains **2,699 modules**, all validated offline, with SHA256 `7cbb198a222148b359df34c8512cdac0ce5f8f3e46072e4c2675fe8ed1f1f60b`. All 2,045 pixel variants additionally passed validation after the runtime color-output transformation. No generated PPC code was changed for this work.

## Packaging

The FidelityFX runtime links to the same Vulkan loader used by the renderer, rather than directly to MoltenVK. macOS archives and the AMD license are staged in `Contents/Resources` before signing. The application build and final bounded runtime observations are recorded below when complete.
