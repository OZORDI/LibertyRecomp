# Skate 3’s iOS renderer and LibertyRecomp’s Metal backend

Source review · 23 September 2026

Skate 3 demonstrates useful ways to control streaming costs and memory pressure, but its reported iPhone performance does not establish that its renderer is intrinsically faster or smaller than LibertyRecomp’s. It runs a different game, uses a different interception boundary, and ships with deliberately conservative graphics settings. Both projects already bypass substantial console graphics work.

For LibertyRecomp, the best immediate investment is to **measure total live allocations, smooth cache pressure without dropping draws, and prepare resources earlier**. Preserve native BC textures on devices that support them. Add a complete compressed-texture fallback for devices that do not. Retain the existing Metal presentation and render-pass optimizations; the earlier comparison incorrectly described several of them as missing.

## Evidence and scope

This is a source-level architectural review and implementation roadmap. Neither game was built or benchmarked for this document. Performance numbers attributed to Skate are its maintainers’ reports, including comments describing experiments; they are not independently reproduced results.

| Source | Snapshot reviewed | Role |
|---|---|---|
| [`andrewnakas/skate3-ios-setup`][setup] | `1c5addaa39f6622e07958f0434b6662a4905af16` | Fresh clone requested by the user; setup scripts, release descriptions, historical presets. |
| [`andrewnakas/SK8-Engine`, `android`][engine] | `780ae8595c44f5a189860a2981c3f9b41b96c35f` | Actual engine source recommended by the fresh setup README. |
| [`andrewnakas/rexglue-skate3`, `macos-fast`][sdk] | `482661620f379015a4b1074c7cd866c4e0beaa8f` | Exactly matches the engine’s pinned runtime submodule commit. |
| LibertyRecomp | Working tree over `55a4dab2c435234ea90c0fb5bd69db9de5e51b91` | Current `gta4_metal`, shared native contracts, and Metal presenter. Includes uncommitted/untracked implementation. |

The existing `Reference Projects/skate3recomp` checkout is from **`mchughalex/skate3recomp`**, at `f6e0ae87fdfecbadb5c1e36c55d66a744187a3cd`. It is not the iOS fork. Its absence of the newer RGB565 path cannot establish what the iOS release implements. The fresh engine and runtime were fetched as sparse source checkouts; generated game code and assets were unnecessary for this review.

The [source manifest](2026-09-23-skate3-native-renderer-sources.json) records local file hashes, repository revisions, and the calculations used below. Upstream links are pinned to the reviewed commits. Liberty source links refer to this working tree.

## 1. Architectural comparison

| Dimension | Skate 3 iOS fork | LibertyRecomp `gta4_metal` |
|---|---|---|
| Interception boundary | Scene draw lists, mesh contexts, entity presentation, palettes, and overlay captures. | GTA IV title-specific draw/state/resource commands emitted by native hooks. |
| Host representation | Published `FrameScene`, with material classification, transforms, captured constants, and guest resource references. | Stateful title renderer with resource generations, fixed state, shader metadata, render phases, and explicit resolve/readback commands. |
| Shader strategy | Handwritten material-family shaders reproducing selected original equations, plus native effects. | Offline translated title shaders and selective replacements, loaded from Metal archives. |
| Backend | Native RHI implemented over the runtime’s Vulkan command processor; MoltenVK on iOS. | Direct Metal command encoding and a separate Metal presenter. |
| Remaining console GPU work | Xenos path still participates; native takeover, suppression modes, and menu/RTT exceptions determine how much executes. | Standalone title-command graphics plugin; this path is not a generic PM4/Xenos emulator. |
| Resource ownership | Native texture/mesh stores, worker results, Vulkan descriptor caches, deferred retirement, plus the separate Xenos cache. | Immutable Metal allocations, guest-name maps, CPU buffer captures, conversion caches, preparation workers, upload arenas, and presentation/effect resources. |
| Frame scheduling | Guest scene publication, render-thread consumption, decode workers, and MoltenVK submission. | Submitting host threads serialize through `renderer_mutex_`; GPU execution is asynchronous, texture preparation is threaded, and presentation has its own scheduling. |

Sources: [Skate capture hooks][sk-hooks], [scene representation][sk-scene-h], [Vulkan RHI][sk-rhi], [Liberty graphics-system boundary][lr-system], [draw path][lr-draw], and [shader initialization][lr-renderer].

```mermaid
flowchart TB
  subgraph Skate[Skate 3 iOS]
    S1[Recompiled game and scene hooks] --> S2[BuildFrameScene and captured dynamic data]
    S2 --> S3[Published FrameScene]
    S3 --> S4[Native material renderer and resource stores]
    SW[Decode and prewarm workers] --> S4
    S4 --> S5[Native RHI / Vulkan command processor]
    SX[Remaining Xenos work / menu exceptions] --> S5
    S5 --> S6[MoltenVK / Metal / display]
  end
  subgraph Liberty[LibertyRecomp Metal]
    L1[Recompiled game and GTA IV native hooks] --> L2[Title-command ABI]
    L2 --> L3[Serialized Metal renderer]
    LW[Owned texture preparation jobs] --> L3
    L3 --> L4[Metal passes and immutable resources]
    L4 --> L5[FP16 output mailbox and synchronization]
    L5 --> L6[Metal presenter / display]
  end
```

### Skate’s scene reconstruction

`skate3_native_render.cpp` captures the sorted `SceneRenderView` lists at `sub_827FAF50` and other entity-specific entry points. `BuildFrameScene` selects and reconstructs the scene; publication moves it into a `shared_ptr<const FrameScene>` under a mutex. The GPU renderer then resolves meshes and textures and draws using native material shaders. This enables scene-level sorting, visibility decisions, and selective replacement of the original passes. [Capture][sk-hooks] · [builder/publication][sk-builder] · [GPU renderer][sk-gpu]

The published C++ scene is immutable, but it contains guest addresses and resource identities. That does **not** make every referenced guest payload immutable. Stable fetch reads, payload fingerprints, commit-time checks, and guest-read recovery exist because streaming can change those payloads independently. The eight-tap filtering in `InterpolateDynamicItems` also has a visual/latency tradeoff: it coordinates historical entity, camera, and cloth data; it is not a free performance optimization. [Scene types][sk-scene-h] · [temporal reconstruction][sk-builder] · [guest-read contract][sk-reads]

The pass sequence includes shadow rendering, material draws, optional reflection G-buffer work, AO, SSR, volumetric/HDR effects, and overlays. Options determine which execute. There is no basis here for calling it a universally single-pass or clustered Forward+ renderer. Its iOS defaults explicitly disable several effects. [Pass orchestration][sk-gpu] · [iOS defaults][sk-ios]

### Liberty’s title-command renderer

`Gta4MetalGraphicsSystem::SubmitTitleCommand` validates the title ABI, takes a renderer mutex, and calls `Renderer::Submit`. Commands preserve GTA IV’s graphics semantics while using host resources directly. This is a more granular boundary than Skate’s reconstructed scene, but calling it a low-level console command-stream emulator is inaccurate. [Guest command producer][lr-hooks] · [plugin entry][lr-system] · [title command definitions][lr-commands]

`draw.mm` assembles the target configuration, prepares texture and geometry resources, selects a pipeline, uploads or reuses constant data, and issues Metal draws. It retains GTA IV’s ordering and dependencies, including render phases and resolves, while providing shader overrides and modern effects. Preserving those semantics supports compatibility; it does not prove complete fidelity or stability. Explicit rejection paths for unsupported states remain in the code. [Draw implementation][lr-draw] · [pipeline construction][lr-pipelines]

## 2. What the performance evidence actually says

The fresh setup repository still contains results from different stages of development:

| Evidence | Reported observation | Interpretation |
|---|---|---|
| Setup README introduction | A15/iPhone 13 mini: median 16.7 ms, p95 16.8–17.8 ms; described as locked 60 FPS. | Maintainer claim for a particular configuration. Does not prove every frame meets the approximately 16.67 ms deadline. |
| Same README, tuning section | Roughly 49–51 FPS, with a cleaner 58.9 FPS window. | Historical text remains alongside the headline claim. |
| `ios_args/README.md` | Roughly 40–45 sustained FPS, p95 around 39 ms, footprint around 1.0–1.1 GB. | Older optimization baseline; its RGB565 discussion describes then-unimplemented work. |
| Current runtime’s iOS startup comments | Async submission improved a same-scene menu experiment from roughly 31 to roughly 59 FPS. | A useful A/B observation, explicitly qualified as a menu test requiring streaming retests. |
| Current runtime’s suppression comments | GPU time reportedly fell from 17.8–19.4 ms to 11.0–11.9 ms using suppression mode 1. | Strong evidence of duplicate GPU work in that experiment, with an acknowledged lightmap-composition risk. |

Sources: [current setup README][setup-readme], [historical preset notes][setup-presets], [compiled iOS policy and experiment comments][sk-ios].

The setup README also reports a 463 MB footprint in an entitlement-removal experiment. That is not directly comparable with a sustained gameplay figure around 1 GB: scene, warmup, measurement window, and resource population are not specified equivalently. There is no verified basis here for assigning Liberty a general **1.8–2.5 GB process footprint**, nor for claiming a universal iOS memory-kill threshold. [Setup report][setup-readme]

Liberty does have a separate, documented live observation: the older captured Metal build reached its **2 GiB texture-cache accounting limit**, after which asset admission failed and geometry disappeared. The subsequent LRU fix addressed that failure. Cache bytes are not process resident memory, and this incident is not a current performance comparison with Skate. [Local incident report](../metal-texture-cache-pressure.md)

## 3. Why Skate can keep memory and frame time low

### Capability-dependent texture storage

The current iOS fork really implements the proposed RGB565 path:

1. `ResolveBcSupport` queries whether the device can sample the required BC formats.
2. If CPU expansion is required, it separately queries RGB565 sampling support.
3. The upload path scans **every copied mip** of a DXT1 texture for actual punch-through alpha usage.
4. Eligible opaque textures expand into RGB565; alpha-bearing or truncated copies retain the safer RGBA8 path.

The alpha test checks both three-color mode and whether any texel selects its transparent entry. Merely comparing the block endpoints would unnecessarily reject opaque textures. The scan includes lower mips because shadow cutouts can sample them. [Capability selection and alpha handling][sk-textures]

For a 1024 × 1024 base mip, excluding allocation padding and other levels:

| Representation | Payload | Relative to native BC1 |
|---|---:|---:|
| BC1 | 0.5 MiB | 1× |
| RGB565 | 2 MiB | 4× |
| RGBA8 | 4 MiB | 8× |

RGB565 therefore halves **expanded RGBA8 payload**, while using four times the payload of native BC1. It does not halve memory on a Mac that already stores BC1. It is also not mathematically lossless: BC1 interpolated colors can require precision not representable in RGB565, so packing decoded values adds quantization. Validate gradients, dark textures, filtering, and alpha cutouts before enabling it broadly. [Decode and packing implementation][sk-textures]

The earlier blanket claim that Apple Silicon or all iOS devices lack BC support is incorrect. Apple documents BC support on Apple9 and newer, plus support on some Apple7/Apple8 iPadOS devices, and directs applications to query `supportsBCTextureCompression`. Device/format capability should govern selection. [Apple feature tables][apple-features]

### Device budgets and quality settings

The current iOS startup policy chooses budgets from `os_proc_available_memory()` before guest allocation. These values are defaults and can be overridden by player settings:

| Startup allowance reported to the app, in MiB | Texture store | Mesh store |
|---|---:|---:|
| At least 2000 | 288 MiB | 224 MiB |
| At least 1400, below 2000 | 256 MiB | 192 MiB |
| Below 1400 | 224 MiB | 160 MiB |
| API returns zero | 288 MiB | 224 MiB |

The source prints “MB,” but computes the allowance with a binary shift. These are cache targets, not a full process allocation budget. The fresh renderer’s minimum accepted store size is 64 MiB; the older checkout’s 256 MiB clamp is another reason not to mix revisions. [Startup budget selection][sk-budgets] · [store eviction][sk-eviction]

Other iOS defaults are just as relevant: resolution scales of 1, single-sample scene rendering, a 1024 static-shadow setting, PCSS off, SSAO/bloom/shafts off, and console-scale draw/LOD distances. The separate Xenos cache receives 256/320 soft/hard settings. These choices reduce attachment allocations, GPU work, and guest streaming demand. A comparison against a higher-resolution Liberty configuration with different effects would confound renderer design with quality settings. [Actual iOS defaults][sk-ios]

### Cache targets, idle protection, and retirement

The texture store uses fetch-word identities, with separate payload validation mechanisms. This prevents a reused texture-object address from being the sole identity, but fetch words are not a hash of all image content: mutable contents still require detection and invalidation. [Stable reads and store][sk-eviction] · [payload handling][sk-gpu]

`EvictTexStore` has hysteresis, a low-water target of seven-eighths of the cap, and a maximum of 64 evictions per pass. A normal 45-second idle policy shortens to 5 seconds under byte pressure. These are frame-age thresholds derived from an estimated frame rate, not individual wall-clock timestamps. Crucially, a recent working set can remain **over** its target; this is a soft pressure policy, not a strict memory ceiling. Meshes use a related policy. [Eviction implementation][sk-eviction]

Eviction only begins the lifetime transition. The Vulkan RHI must wait for GPU completion before reclaiming objects. Its current implementation adds:

- Per-layout descriptor free lists, reused only after the relevant submission has completed.
- A view-to-table reverse index to avoid rescanning every descriptor table when views disappear.
- Bounded reverse-index maintenance rather than costly eager removal from every other view’s list.
- Retirement telemetry and a catch-up policy when delayed destruction falls behind.

The source describes both failure modes: excessive destruction caused multi-second freezes, while over-restricting destruction let retired allocations accumulate and performance decay. The current catch-up setting can allow a 50 ms cleanup window. That is an explicit hitch-versus-backlog compromise, not proof that amortization removes all hitches. [Descriptor allocation/recycling][sk-descriptors] · [view invalidation][sk-views] · [retirement policy][sk-retirement]

### Removing duplicate work and scheduling useful work first

The iOS configuration suppresses Xenos work already replaced by native rendering. This is one of the strongest source-reported GPU improvements. It is also game-specific: mode 1 is documented as potentially breaking gameplay lightmap page composition. Menus and other exceptions still need console-path participation. A GPU pass that produces data another game pass consumes cannot be discarded merely because it originated on the console. [Suppression configuration][sk-ios] · [takeover logic][sk-gpu]

Prewarm workers prioritize dynamic cloth jobs, then visible draw misses, then speculative prewarm requests. `PrewarmCommit` applies a normal result cap of 32 during gameplay and 256 during loading, with priority handling for urgent results. This gives the renderer control over when conversion/upload work reaches the frame, while accepting that missing content may arrive later. [Worker and commit scheduling][sk-prewarm]

Skate also runs a standalone depth reduction for its occlusion grid when SSAO is disabled. This preserves culling without paying for the entire AO effect. Scene-level ownership makes such decisions easier, but conservative visibility and camera-motion handling are essential to avoid missing geometry. [Occlusion-grid path][sk-occlusion]

The shipping iOS defaults disable several continuous diagnostic collectors as well as their log output. The distinction matters: printing infrequently does not make per-frame accounting free. Profile bounded windows and compare normal runs with instrumentation disabled before assigning all overhead to rendering. [Diagnostic defaults][sk-ios]

## 4. What Liberty already implements

### Direct bindings and cached state

Liberty uses Tier 2 argument buffers populated with `gpuResourceID` values, uploads their contents through the frame arena, and caches repeated encoder bindings and resource-use declarations. Constant banks have last-value reuse, a content cache, and guest dirty tracking with an optional audit. The relevant optimization is reducing repeated preparation and binding work, not porting Vulkan descriptor-pool management into Metal. [Draw bindings][lr-draw] · [encoder cache][lr-bindings] · [constant uploads][lr-renderer]

The earlier claim that Skate pushes 52 floats directly into Vulkan hardware registers is wrong. Its RHI explicitly implements root constants through a CPU shadow block copied to a **dynamic uniform-buffer ring**. The abstraction’s name does not describe the Vulkan implementation. Fifty-two 32-bit values occupy 208 bytes; “zero CPU overhead” is unsupported for either renderer. [Vulkan mapping][sk-rhi]

### Resource caches and preparation workers

Liberty’s `AdmitTexture` already evicts least-recently-used reloadable textures. It preflights whether enough eligible space exists, credits a replaced allocation, and protects GPU-produced images, surfaces, virtual targets, and reflections. Immutable resources remain alive for queued GPU work after cache ownership is dropped. These rules directly protect against the previously observed missing-world failure. [Admission][lr-resources] · [ownership contract][lr-resource-h]

Texture preparation also already exists: two workers decode owned byte snapshots, with lookahead at texture binding and before draw resource preparation. `Take` waits if a needed job is unfinished, so asynchronous preparation can still leave demand-path stalls. Staging buffers are reused only after their owner command buffer is complete. [Preparation implementation][lr-prep] · [job ownership][lr-prep-h] · [draw lookahead][lr-draw]

The current budgets cover different domains:

| Domain | Current policy | Important limit |
|---|---|---|
| Cached textures and surfaces | Minimum of 2 GiB and half `recommendedMaxWorkingSetSize`, optionally reduced by constructor input. | Includes pinned resources; excludes allocations retained elsewhere after cache removal. |
| CPU geometry capture | 256 MiB default. | Separate from converted GPU buffers. |
| Cached vertex conversions | 512 MiB, with a metadata charge per entry. | Eviction cannot immediately reclaim allocations still referenced by GPU work. |
| Texture preparation jobs | 128 MiB reservation for source plus decoded data; at most 32 pending handle entries. | This is preparation accounting, not total texture residency. |
| Reusable texture staging | 64 MiB retained-pool budget. | `Staging` can allocate an uncached buffer beyond pool capacity; this is not a cap on all in-flight staging. |
| Title frame upload arenas | 64 MiB per slot, up to two slots. | Capacity is allocated on demand; configured capacity is not measured live usage. |
| Presenter/effects/history | Allocated by their owning subsystems. | Not comprehensively covered by the resource-store texture budget. |

Sources: [resource limits][lr-resources], [buffer and conversion state][lr-resource-state], [preparation/staging][lr-prep], [title arena construction][lr-renderer], [frame ring][lr-ring], and [FP16 mailbox allocation][lr-presenter].

Do not add process footprint, Metal allocations, and CPU/GPU counters indiscriminately on unified memory: measurement domains can overlap. Conversely, a cache counter that falls after eviction does not prove the physical allocation was immediately freed.

### Render-pass continuity

`ResolveTargets` already retains compatible inactive attachments when a draw temporarily disables writes/tests. `BeginRender` returns early when attachments, dimensions, samples, and temporal targets match. Depth/stencil state and other bindings can change inside that encoder. Full clears can be folded into load actions; resolves have dedicated reuse logic. [Pass matching][lr-draw] · [clear handling][lr-attachments] · [resolves][lr-resolve]

The remaining opportunity is dependency-aware removal of unnecessary boundaries, especially demand uploads and repeated resolves. It is incorrect to recommend merging *incompatible* encoders or using `StoreAndMultisampleResolve` as a generic coalescing switch. Apple’s guidance requires compatible attachment usage and correct load/store semantics; store-and-resolve specifically addresses multisample storage and resolution. [Apple encoder guidance][apple-encoders] · [load/store actions][apple-load-store]

### Asynchronous presentation

`Present` writes to an offscreen FP16 mailbox through `RefreshGuestOutput`; it does not acquire a `CAMetalDrawable` there. The presenter receives drawables through the display-link path when synchronized, or obtains them on a dedicated serial acquisition queue otherwise. An unavailable drawable produces `kNotPresented`. The mailbox uses explicit synchronization between rendering and display work. [Title publication][lr-present] · [Metal presenter][lr-presenter] · [drawable request lifecycle][lr-drawable]

The producer can still wait for a frame slot, mailbox admission, or a deliberate completion boundary. Optional frame-generation motion validation includes a `Flush(true)` path. These waits should be measured separately from drawable acquisition. Actual Metal command-buffer errors remain errors; Skate’s MoltenVK-specific device-loss retry cannot safely be copied as a blanket “ignore GPU failure” policy. [Frame ring][lr-ring-mm] · [optional synchronous validation][lr-present]

## 5. Prioritized improvements for LibertyRecomp

These are proposed changes, not modifications made by this review. No speedup percentage is justified until the relevant path is measured.

| Priority | Work | Expected value | Acceptance evidence |
|---|---|---|---|
| P0 | Account for cache-owned, in-flight, pooled, and subsystem allocations separately. | Makes memory pressure and lifetime backlogs diagnosable. | A repeated driving route reaches a stable retained working set; unexplained growth has identifiable ownership. |
| P1 | Add proactive texture-cache trimming with pressure hysteresis, retaining correct hard admission. | Reduces concentrated demand-path eviction and immediate reloading. | Better tail frame time with unchanged draw correctness, bounded memory, and no increased reload churn. |
| P1 | Increase useful preparation lead time and move independent uploads before attachment passes. | Reduces worker waits and upload-induced pass breaks. | Fewer waited/inline decodes and fewer upload breaks, without greater peak live memory. |
| P1 | Audit remaining resolves and attachment lifetimes using GPU captures. | Reduces copies and avoidable stores/loads. | Lower measured GPU cost with matching intermediate/final images across affected scenes. |
| P2; required for non-BC devices | Implement a complete capability-dependent texture format fallback. | Enables older iPhone-class hardware; RGB565 can reduce opaque BC1 expansion. | Correct format coverage, alpha/mip behavior, color semantics, and device validation. |
| P2 | Introduce a coherent device memory/quality policy. | Prevents unrelated cache/effect budgets from exhausting the same process allowance. | Stable long-session footprint and frame times on each supported device tier. |
| P3 | Selectively replace a proven expensive scene pass. | Can remove work beyond state-level optimizations. | A measured hotspot, fully recovered producer/consumer contract, and demonstrated visual equivalence or an explicit quality option. |

### P0: measure lifetime, not only cache membership

Extend the existing `gta4-metal` cache, preparation, pipeline, pass-break, and resolve diagnostics with byte peaks and completion-aware ownership. Track textures/surfaces still in flight after eviction, outstanding uncached staging, presenter mailbox/cache images, post-processing/temporal resources, and pipeline build waits. Record process physical footprint and compressed memory alongside those categories. Keep collection bounded and optional. [Existing counters][lr-present] · [bounded scope/resolve records][lr-renderer]

The existing [native memory profiling guide](../NATIVE_MEMORY_PROFILING.md) is useful methodology, but describes Vulkan heap/resource telemetry. This review found no corresponding `native_memory`/memory-profiler integration in `gta4_metal`; do not assume those CSVs already account for the Metal backend. Use Metal Resource Events, VM Tracker, and the current Metal counters while filling that gap.

### P1: smooth pressure without reintroducing missing geometry

Keep `AdmitTexture` as the final correctness gate. Add an earlier soft trim toward a low-water target, considering bytes and time as well as entry count. Prefer cold reloadable assets; reserve room for an incoming batch. A recently used asset should receive preference, but an unconditional 30–45 second prohibition is unsafe when the live working set exceeds available memory.

Track eviction followed by reupload, admission time, pinned bytes, and completion-delayed bytes. An emergency path must remain able to evict eligible assets or report a real admission failure. Simply capping eviction at 64 entries and stopping can reject the next draw, reproducing the original geometry disappearance. In-flight ownership must continue protecting encoded work. [Current admission contract][lr-resources]

Skate’s strongest transferable lesson is to control **both creation and reclamation rates**. A smaller logical cache can increase physical pressure if it causes repeated allocations faster than old resources retire. Avoid adding a new deferred-destruction queue without a bounded backlog and progress policy. [Skate’s observed retirement failures][sk-retirement]

### P1: prepare earlier while keeping coherent snapshots

Start from `PrefetchTexture`, the owned `TexturePreparation::Job`, and the existing shader texture-use mask. Measure how much time separates prefetch from `Take`. If it is too short, introduce bounded lookahead at a title resource/streaming boundary where payload readiness is known. Prioritize resources needed by imminent visible draws over speculative requests.

Predecode alone does not remove upload encoders: the prepared path still closes the current render encoder and records a blit when the texture is demanded. A follow-up can group independent uploads before their first consuming pass, while preserving dirty updates, resolves, and read-after-write ordering. Workers should continue consuming owned source snapshots; broad fault recovery is not a substitute for ownership. [Prefetch/upload paths][lr-textures] · [worker implementation][lr-prep]

Do not blindly adopt Skate’s ability to skip geometry while resources arrive. Liberty’s current demand path preserves the draw by waiting; any alternative needs a deliberate, acceptable visual policy.

### P1: optimize proven attachment and resolve dependencies

Use existing pass-break and resolve records to identify the reason for each expensive boundary. Classify target changes, texture uploads, actual sampling dependencies, readbacks, and optional effects separately. First address avoidable work around compatible attachments. Use discard or memoryless storage only after proving the attachment is not needed by a later sample, resolve, readback, or temporal stage. [Current pass logic][lr-draw] · [resolve path][lr-resolve]

A shadow atlas or reflection rewrite is a larger project than encoder coalescing. Recover update frequency, caster eligibility, alpha tests, face/subresource mapping, depth bias, and every consumer before replacing it. Existing native sky/post-processing paths show where specialization fits; they do not prove another pass can be removed safely.

### P2: complete the non-BC device path

`AllocateTexture` currently rejects BC allocations when the device lacks support. Format selection is also assumed by both asynchronous and inline upload code, so changing only the allocation format would be incorrect. [Format mapping and rejection][lr-resources] · [inline upload][lr-textures] · [prepared layout/conversion][lr-prep]

A complete implementation needs one host-format decision shared by allocation, conversion, staging layout, upload, and cache identity. Preserve BC1/BC2/BC3 on capable devices. Cover every compressed format actually emitted by the title on incapable devices; a DXT1-only patch leaves BC2/BC3 and the BC2-backed DXT3A route unresolved. Existing CTX1/DXN/DXT5A conversions remain part of the format matrix.

Enable RGB565 only for supported, validated opaque BC1 content across all uploaded mips/layers/faces. Alpha-bearing or uncertain content needs an alpha-preserving format. Test channel order, filtering, color-space interpretation, odd dimensions, packed mips, tiled/endian layouts, and changed content under reused guest handles. RGB565 is a memory/quality choice within the fallback, not a macOS texture-memory optimization.

### P2/P3: device policy and scene specialization

Budget the whole renderer, including pinned attachments, history, mailbox images, geometry copies, staging, and completed-job output. Use platform-relevant availability signals and maintain room for the game’s guest memory. Scale resolution, samples, shadows, draw distance, and optional effects through explicit quality settings. Copying Skate’s 288 MiB number into GTA IV without observing its working set is not a policy.

Retain the title-command route as the baseline. Selective higher-level rendering is reasonable where profiles demonstrate an expensive pass and its game-data contracts are understood. Replacing GTA IV’s entire renderer would require substantial material, lighting, animation, weather, reflection, and visibility work; the Skate results do not justify that rewrite on their own.

## 6. Validation plan

Compare Liberty against itself first, changing one mechanism at a time. Capture the build/source identity, device, OS, resolution, AA, effects, display cadence, and frame limit. Keep separate cold-load, warm stationary, and streaming runs.

| Scenario | What it exercises | Record |
|---|---|---|
| Repeated high-speed route and return trip | Texture working set, eviction, reuse, streaming snapshots. | Frame-time percentiles, reupload rate, admission failures, cache and live bytes. |
| Rapid camera turns, scene/interior transitions | Newly visible content and useful prefetch lead time. | Preparation wait duration, ready/waited/inline counts, upload bytes, pass breaks. |
| Night/rain, water, headlights, alpha-tested geometry | Materials and pass dependencies. | Intermediate/final images, GPU pass timings, rejected states, shadow/cutout correctness. |
| Menu, cutscene, phone/TV/HUD transitions | RTT and presentation dependencies. | Resolve reads/writes, publication cadence, UI correctness, allocation peaks. |
| Resize, minimize/restore, foreground/background where supported | Drawable lifecycle and mailbox/backpressure behavior. | Acquisition latency, frame-slot waits, dropped presentation opportunities, GPU errors. |
| Extended repeated traversal | Thermal behavior and retirement/caching stability. | Footprint/compression trend, in-flight bytes, resource counts, sustained tail latency. |

Report CPU recording time, preparation waits, GPU execution, and presentation pacing separately. A wait sampled on a CPU stack is not GPU execution time. A lower median with worse p95/p99 or disappearing geometry is not a successful optimization. None of the roadmap items should be described as a measured win until this evidence exists.

## 7. Corrections to the earlier comparison

| Earlier claim | Verified correction |
|---|---|
| Skate has a universally locked 60 FPS at a fixed footprint. | Reports describe particular versions/settings/windows; historical notes conflict, and no matched benchmark was run here. |
| RGB565 is missing from Skate, or merely implied by an enum. | It is implemented in the fresh iOS fork. The older local renderer checkout was from a different repository. |
| Apple Silicon/all iOS devices lack BC support. | Support varies; use device capability. Native BC remains the smallest option when supported. |
| DXT1→RGB565 is lossless and halves all texture memory. | It halves eligible RGBA8 expansion, adds quantization, and is larger than native BC1. |
| Skate’s cache budgets are hard physical-memory limits. | They are estimated soft store targets with idle guards and delayed retirement. |
| Skate has a simple single-pass clustered pipeline. | Source contains multiple material/effect passes; the iOS preset disables costly options. |
| Root constants map to `vkCmdPushConstants` with no CPU overhead. | The reviewed Vulkan RHI uses a shadow block and dynamic UBO ring. |
| Liberty emulates the Xenos command stream. | Its standalone Metal plugin consumes a title-specific native command ABI. |
| Liberty needs workers, LRU eviction, compatible-pass retention, and async drawables added. | All already exist in the current working tree. Their remaining costs should be measured. |
| Every `EndRender` necessarily forces the same tile-memory round trip. | Cost depends on attachment actions and dependencies; some boundaries are necessary, others avoidable. |
| Generic GPU errors can be handled by dropping a frame. | Missing drawables and actual command execution errors have different contracts. |
| Signal recovery guarantees safe asynchronous guest reads. | It is a narrowly scoped resilience mechanism; it does not establish coherent resource ownership or valid contents. |

The practical direction is to borrow Skate’s capability checks, whole-lifetime profiling, demand prioritization, and disciplined pressure policy, while preserving Liberty’s existing native Metal strengths and GTA IV’s data dependencies.

## Calculation note

All derived sizes/ratios in this review were calculated with Python and recorded in the source manifest. The base-mip example uses `ceil(width / 4) * ceil(height / 4) * 8` for BC1, `width * height * 2` for RGB565, and `width * height * 4` for RGBA8, divided by `1024**2` for MiB. These are payload sizes, not measurements of Metal allocation size or process footprint.

[setup]: https://github.com/andrewnakas/skate3-ios-setup/tree/1c5addaa39f6622e07958f0434b6662a4905af16
[engine]: https://github.com/andrewnakas/SK8-Engine/tree/780ae8595c44f5a189860a2981c3f9b41b96c35f
[sdk]: https://github.com/andrewnakas/rexglue-skate3/tree/482661620f379015a4b1074c7cd866c4e0beaa8f
[setup-readme]: https://github.com/andrewnakas/skate3-ios-setup/blob/1c5addaa39f6622e07958f0434b6662a4905af16/README.md
[setup-presets]: https://github.com/andrewnakas/skate3-ios-setup/blob/1c5addaa39f6622e07958f0434b6662a4905af16/ios_args/README.md
[sk-hooks]: https://github.com/andrewnakas/SK8-Engine/blob/780ae8595c44f5a189860a2981c3f9b41b96c35f/src/skate3_native_render.cpp#L725
[sk-scene-h]: https://github.com/andrewnakas/SK8-Engine/blob/780ae8595c44f5a189860a2981c3f9b41b96c35f/src/skate3_native_scene.h
[sk-builder]: https://github.com/andrewnakas/SK8-Engine/blob/780ae8595c44f5a189860a2981c3f9b41b96c35f/src/skate3_native_scene.cpp
[sk-gpu]: https://github.com/andrewnakas/SK8-Engine/blob/780ae8595c44f5a189860a2981c3f9b41b96c35f/src/skate3_native_scene_gpu.cpp#L8664
[sk-textures]: https://github.com/andrewnakas/SK8-Engine/blob/780ae8595c44f5a189860a2981c3f9b41b96c35f/src/skate3_native_scene_gpu.cpp#L206
[sk-eviction]: https://github.com/andrewnakas/SK8-Engine/blob/780ae8595c44f5a189860a2981c3f9b41b96c35f/src/skate3_native_scene_gpu.cpp#L343
[sk-prewarm]: https://github.com/andrewnakas/SK8-Engine/blob/780ae8595c44f5a189860a2981c3f9b41b96c35f/src/skate3_native_scene_gpu.cpp#L5530
[sk-occlusion]: https://github.com/andrewnakas/SK8-Engine/blob/780ae8595c44f5a189860a2981c3f9b41b96c35f/src/skate3_native_scene_gpu.cpp#L11723
[sk-reads]: https://github.com/andrewnakas/SK8-Engine/blob/780ae8595c44f5a189860a2981c3f9b41b96c35f/src/native/skate3_native_guest_read.h
[sk-rhi]: https://github.com/andrewnakas/rexglue-skate3/blob/482661620f379015a4b1074c7cd866c4e0beaa8f/src/graphics/vulkan/native_rhi_vulkan.cpp
[sk-descriptors]: https://github.com/andrewnakas/rexglue-skate3/blob/482661620f379015a4b1074c7cd866c4e0beaa8f/src/graphics/vulkan/native_rhi_vulkan.cpp#L2410
[sk-views]: https://github.com/andrewnakas/rexglue-skate3/blob/482661620f379015a4b1074c7cd866c4e0beaa8f/src/graphics/vulkan/native_rhi_vulkan.cpp#L1050
[sk-retirement]: https://github.com/andrewnakas/rexglue-skate3/blob/482661620f379015a4b1074c7cd866c4e0beaa8f/src/graphics/vulkan/native_rhi_vulkan.cpp#L2530
[sk-budgets]: https://github.com/andrewnakas/rexglue-skate3/blob/482661620f379015a4b1074c7cd866c4e0beaa8f/src/ui/windowed_app_main_sdl.cpp#L321
[sk-ios]: https://github.com/andrewnakas/rexglue-skate3/blob/482661620f379015a4b1074c7cd866c4e0beaa8f/src/ui/windowed_app_main_sdl.cpp#L343
[lr-system]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/graphics_system.mm
[lr-hooks]: ../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp
[lr-commands]: ../../glue/rexglue-sdk-main/include/rex/graphics/gta4_native/title_commands.h
[lr-draw]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/draw.mm
[lr-renderer]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/renderer.mm
[lr-pipelines]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/pipelines.mm
[lr-resources]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resources.mm
[lr-resource-h]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resources.h
[lr-resource-state]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resource_state.h
[lr-textures]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resource_textures.mm
[lr-prep]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/texture_preparation.mm
[lr-prep-h]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/texture_preparation.h
[lr-bindings]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/encoder_bindings.h
[lr-attachments]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/attachment_passes.mm
[lr-resolve]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resolve.mm
[lr-present]: ../../glue/rexglue-sdk-main/src/graphics/gta4_metal/present.mm
[lr-presenter]: ../../glue/rexglue-sdk-main/src/ui/metal/presenter.mm
[lr-drawable]: ../../glue/rexglue-sdk-main/src/ui/metal/drawable_request.h
[lr-ring]: ../../glue/rexglue-sdk-main/src/ui/metal/frame_ring.h
[lr-ring-mm]: ../../glue/rexglue-sdk-main/src/ui/metal/frame_ring.mm
[apple-features]: https://developer.apple.com/metal/feature-sets/
[apple-encoders]: https://developer.apple.com/library/archive/documentation/3DDrawing/Conceptual/MTLBestPracticesGuide/RenderCommandEncoders.html
[apple-load-store]: https://developer.apple.com/documentation/metal/setting-load-and-store-actions/
