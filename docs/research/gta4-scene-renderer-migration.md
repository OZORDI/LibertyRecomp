# GTA IV scene renderer migration: verified research

Research date: 23 September 2026.

This document investigates moving LibertyRecomp's Metal renderer toward scene-level capture and rendering. Its evidence comes from the generated PPC implementation, current host hooks and renderer code, retail excavation metadata and raw binary data, and the `liberty-decomp` MCP server. Pseudocode is excluded. Source-derived behavior, proposed design, and unresolved questions are identified separately. No renderer implementation changes or performance benchmarks are part of this research.

**Architectural conclusion:** a renderer that owns scene submission and pass scheduling has more opportunity to eliminate rendering work than a backend that preserves the title's draw sequence. GTA IV exposes usable boundaries for that migration. The proposed direction is to retain our Metal execution backend and translated shaders, introduce an owned scene representation, then replace selected guest rendering paths after proving their inputs and side effects. A copied draw stream alone does not deliver the benefit: the later stages must actually remove repeated guest traversal, state construction, redundant passes, or GPU work.

The reported GTA IV performance on an M1 Pro and Skate 3 performance on an iPhone are different workloads, not a controlled measurement of architectural overhead. This research establishes a migration path; it does not establish an attainable frame rate or explain the entirety of the current performance difference. The prior [Skate 3 source comparison](../reviews/2026-09-23-skate3-native-renderer-comparison.md) covers the fresh upstream checkout and corrects the earlier memory/performance claims.

Three `gpt-6-astra` agents, each configured with maximum reasoning effort, contributed the scene, material/pass, and resource-lifetime investigations below. The coordinating review joins those findings to the existing Metal/Vulkan capture infrastructure and defines the unified migration contract.

| Source snapshot | Revision / qualification |
| --- | --- |
| LibertyRecomp | HEAD `55a4dab2c435234ea90c0fb5bd69db9de5e51b91`; findings also include existing uncommitted working-tree code, so HEAD alone does not reproduce the reviewed renderer |
| Fresh `andrewnakas/skate3-ios-setup` | `1c5addaa39f6622e07958f0434b6662a4905af16` |
| Fresh `SK8-Engine`, `android` branch | `780ae8595c44f5a189860a2981c3f9b41b96c35f` |
| Engine-pinned RexGlue SDK, `macos-fast` branch | `482661620f379015a4b1074c7cd866c4e0beaa8f` |
| GTA IV excavation metadata | Labels itself retail TU5, version `v0.0.8.5`; address/layout claims still require corroboration against the generated implementation or raw binary ([build metadata](../../gta_iv/xex_excavation_retail/build_info.txt#L1)) |

Read the [unified contract and migration sequence](#unified-scene-contract-and-migration-sequence) for the proposed design. Its supporting investigations cover [scene capture](#scene-orchestration-and-capture-boundaries), [materials and pass dependencies](#materials-techniques-and-pass-dependencies), [resource lifetimes](#geometry-animation-streaming-and-resource-lifetimes), and [existing capture infrastructure](#existing-capture-infrastructure-and-migration-constraints). The [validation gates](#unresolved-questions-and-validation-gates) state what still requires implementation or runtime evidence.

## Research scope and evidence rules

The three research tracks cover scene submission and execution, material/pass dependencies, and resource/animation lifetimes. Findings are cross-checked between tracks before being used in the unified design.

The generated runtime source is `glue/rexglue-sdk-main/gta4-recomp/generated`. This is confirmed by the current build wiring: `LibertyRecompLib/CMakeLists.txt` includes that directory's `sources.cmake`, and the application target includes the native, transition, and streaming hooks used in this review. The older `LibertyRecompLib/ppc` path in project instructions is not the current compiled source selection. [Library source selection](../../LibertyRecompLib/CMakeLists.txt#L25), [application hook sources](../../glue/rexglue-sdk-main/gta4-recomp/CMakeLists.txt#L96).

Metadata under `gta_iv/xex_excavation_retail` guides discovery; labels and vtable addresses require corroboration with generated instructions or raw data. MCP hook metadata can be stale. An address or class label alone is insufficient proof of behavior.

All arithmetic used to recover offsets, sizes, strides, masks, or addresses is performed with Python. This is a review of the current working tree, including uncommitted renderer work. Online sources, if needed, clarify platform behavior and do not replace runtime-source evidence.

## Scene orchestration and capture boundaries

<!-- BEGIN AGENT:scene_capture -->

### Findings and confidence

**Verified:** GTA IV already exposes a useful boundary above its D3D/title-command stream: scene visibility arrays feed entity submission, which creates deferred draw-command objects; a separate consumer executes those objects and resolves the drawable, transform, geometry, and material. A scene renderer should collect provenance at the first boundary and immutable rendering data at the second. Replacing a phase builder with a no-op would bypass visibility, fade, reference-management, and callback work that the later renderer still needs.

This contribution used `liberty-decomp` metadata queries (`get_function_info`, `get_callers`, `get_callees`, `get_vtable_info`, and `search_functions`) and checked the resulting addresses against generated PPC and current host hooks. No pseudocode was consulted. Raw big-endian reads of `default.bin`, using Python address arithmetic, corroborate these actual vtable pointers: `CNewDrawListDC=0x82001038`, `CDrawEntityDC=0x82001070`, `CRenderPhaseDrawScene=0x82013144`, and `CRenderPhaseDeferredLighting_SceneToGBuffer=0x82044D4C`. Some MCP class-search results number virtual slots differently from the actual table; the byte offsets below are authoritative. For example, the DrawScene preparation, context-update, and command-building methods occupy vtable byte offsets `+12`, `+16`, and `+32`, respectively.

These pointers are independently established by the generated constructors: [NewDrawList, .4:14022](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L14022), [DrawEntity, .4:14231](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L14231), [DrawScene, .18:46096](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.18.cpp#L46096), and [GBuffer, .46:26513](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L26513). The corresponding slots can be reproduced from [the raw retail binary](../../gta_iv/xex_excavation_retail/default.bin) with the Python below, run from the repository root. Its PE header records image base `0x82000000`, and the relevant `.rdata` section has both RVA and raw-file offset `0x400`. The direct subtraction is valid for these `.rdata` addresses; it is not a general mapping for every section or build.

```python
from pathlib import Path
import struct

image = Path("gta_iv/xex_excavation_retail/default.bin").read_bytes()
pe = struct.unpack_from("<I", image, 60)[0]
image_base = struct.unpack_from("<I", image, pe + 24 + 28)[0]
tables = {
    "CNewDrawListDC": (0x82001038, (0, 4, 8)),
    "CDrawEntityDC": (0x82001070, (0, 4, 8)),
    "CRenderPhaseDrawScene": (0x82013144, (12, 16, 28, 32, 36)),
    "CRenderPhaseDeferredLighting_SceneToGBuffer":
        (0x82044D4C, (12, 16, 28, 32, 36)),
}
for name, (va, slots) in tables.items():
    offset = va - image_base
    print(name, hex(va),
          [(slot, hex(struct.unpack_from(">I", image, offset + slot)[0]))
           for slot in slots])
```

### The verified frame and submission chain

The main-loop function `sub_82140088` repeatedly calls `sub_82142F90`, later calls `sub_821B5A08`, emits phase work through `sub_8222E338`, appends final commands through `sub_821B3B80`, and hands the completed producer buffer over in `sub_821B5890`. The loop is visible directly in [generated .0, line 163](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.0.cpp#L163). This is a verified game-loop path; it is not proof that every loading, movie, frontend, or device-present path traverses this loop exactly once.

The relevant chain is:

```text
sub_82140088 — game-loop iteration
  sub_82142F90
    sub_821DA640 — reset scene/visibility frame state
    sub_8222DFE0 — visit registered render phases, then coordinate visibility work
      sub_8244E1F8(phase)
        current-phase global = phase
        phase virtual +12 — prepare that phase's scene/visibility
          e.g. sub_8267D0C8 (GBuffer), sub_8235E030 (DrawScene)
      sub_821E0500 — coordinate per-phase work
        sub_821DFE40 — consume visibility work and finalize/sort scene arrays
  sub_821B5A08 — retire prior work/references for the selected buffer
  sub_8222E338 — visit phase virtual +28
    sub_8267D340 / sub_8244E688 — bracket a deferred draw list
      CNewDrawListDC(retail_phase)
      CSetCurrentViewportDC(copy of phase+176), when enabled
      phase virtual +32 — e.g. sub_8267D528 / sub_8235E6F8
        sub_821FC870(scene_id, selection_mask, mode)
          sub_821DC030(scene_id, bucket, category, pass_mask, filter)
            sub_821DAC40 or sub_821DB3C0
              entity virtual +136 — construct entity-specific DCs
      CEndDrawListDC
  sub_821B3B80 — append final-frame DC list
  sub_821B5890 — wait/handoff and rotate producer/consumer buffers

sub_821B5B20 — consuming worker loop
  sub_821BA928 — dequeue task, expose current task in guest TLS
    sub_821BB2D0(arena, start_offset, terminal_serial, task_ordinal)
      each DC virtual +4 — execute
        e.g. sub_821BB6D8 (CDrawEntityDC)
          drawable virtual +32 or +44
            drawable/model/geometry/material execution
              effective native draw or cached native-list replay
```

The preparation link is visible at [sub_82142F90, .0:7982](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.0.cpp#L7982), [sub_8222DFE0, .7:73690](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.7.cpp#L73690), and [sub_8244E1F8, .27:3415](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.27.cpp#L3415). Phase command construction is visible at [sub_8222E338, .7:74171](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.7.cpp#L74171), [sub_8267D340, .46:27207](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L27207), and [sub_8244E688, .27:4120](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.27.cpp#L4120).

**Important distinction:** `sub_8267D528` is the GBuffer phase's command builder. Its existing native wrapper provides useful scheduling provenance, but its return does not mean its draws have executed. The same applies to `sub_8235E6F8`. Their inner calls allocate DCs and finalize DC headers; execution occurs later through `sub_821BB2D0`.

### Visibility arrays and their actual ordering

**Verified layout:** the scene table starts at `0x82FFDFB0`. A scene record is `84` bytes. `sub_824F11C0` resets `24` records, advances by `84`, clears the auxiliary entity-array count at **table base `+2020`**, and resets the scene allocation cursor at **table base `+2024`**. These two fields follow the array of scene records; they are not offsets within an individual scene record. `sub_824F0C20` receives the table base in `r3`, then returns and increments that cursor. There is no bounds check in that tiny allocator, so a host reader should validate the scene ID rather than assuming every observed integer is usable. See [reset, .32:40543](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L40543) and [allocator, .32:39714](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L39714).

For `scene = 0x82FFDFB0 + scene_id * 84`, the established fields are:

| Field | Verified interpretation |
|---|---|
| `scene+12`, byte | Set to `1` by per-scene list reset; cleared after sorting/finalization. Treat as the observed list-state flag until all readers are traced. |
| `scene+16+bucket*8`, u32 | Entry-array pointer, for bucket indices `0..7`. |
| `scene+20+bucket*8`, u16 | Entry count. |
| `scene+22+bucket*8`, u16 | Array capacity. |
| `entry+0`, u32 | Entity/object pointer. |
| `entry+4`, float | Distance/sort value consumed by the title's sort and fade calculations. |
| `scene+80`, float | Value used with entry distance and an entity virtual-returned range in the distance-fade calculation. Its complete semantic name is not established here. |

The eight descriptors are cleared explicitly in [sub_824F0F00, .32:40143](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L40143). Their `{pointer,count,capacity}` shape and `8`-byte entries are corroborated by the growing-array helper [sub_821B8240, .4:6681](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L6681). `sub_821B9790` appends an object and a computed distance into the descriptor at `scene+64`, demonstrating the second entry word's distance interpretation independently of the sorter: [generated .4:10001](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L10001).

The finalizer `sub_824F1920`, called by `sub_824F19D8`, applies these orders:

| Bucket | Order applied by this finalizer |
|---|---|
| `2` | Increasing entry distance. |
| `7` | Increasing distance when its controlling global is enabled. |
| `0`, `1` | Increasing distance when their controlling global is enabled. |
| `5`, `4`, `6` | Decreasing entry distance. |
| `3` | No sort call in this finalizer. Do not infer that no other producer establishes its order. |

The exact comparator functions load float `entry+4`: `sub_824F0BE0` implements `<` and `sub_824F0C00` implements `>`. Both exist in generated code despite MCP metadata reporting them absent. See [comparators, .32:39667](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L39667), [sort selection, .32:41670](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L41670), and [finalizer invocation, .5:26789](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.5.cpp#L26789).

**Verified, with deliberately limited naming:** `sub_821DC030` takes `r3=scene_id`, `r4=bucket`, `r5=render category`, `r6=pass mask`, `r7=filter`. The category, pass mask, and filter labels describe observed use, not recovered original C++ names. It chooses `sub_821DAC40` when `r6==8`; otherwise it uses `sub_821DB3C0`. Both walk the scene arrays and make additional per-entity decisions. They read entity flags, compute or clamp fades, and eventually call entity virtual `+136` with `r3=entity`, `r4=category`, `r5=0`, `r6=fade`, `r7=-1` on the established paths. See [dispatcher, .5:17467](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.5.cpp#L17467), [special path, .5:14574](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.5.cpp#L14574), and [general path, .5:15672](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.5.cpp#L15672).

Consequently, an array snapshot is a candidate set, not a complete accepted-draw set. A host renderer that draws every array entry would skip the title's later selection and fade logic. Calling these numeric buckets “opaque,” “alpha,” or “decal” solely from distance order would also be premature. Preserve their numeric identities until geometry/material evidence establishes each case.

**Verified preparation and culling links:** `sub_8267D0C8` allocates a scene ID into `phase+2344`, initializes per-phase visibility bookkeeping through `sub_822A2908`, and calls `sub_821FC468`; `sub_8235E030` can either create its own scene or reuse another phase's scene ID through its `+2356` link. `sub_821FC468` calls `sub_821DFFE8`, which uses the current phase, resets its scene arrays, records camera/distance state, and selects `sub_821DD278` or `sub_821DF4D8`. Those functions perform substantial camera/volume arithmetic and call into traversal helpers. `sub_821DFE40` later consumes phase work, updates entities through `sub_821D6C30`, and sorts the resulting arrays. See [GBuffer preparation, .46:26817](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L26817), [DrawScene preparation, .18:46421](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.18.cpp#L46421), [visibility preparation, .5:26850](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.5.cpp#L26850), [traversal variants, .5:20053](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.5.cpp#L20053), and [completion path, .5:26603](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.5.cpp#L26603).

**Unknown:** this research has not fully reconstructed every interior/portal/occlusion/streaming interaction beneath those traversal helpers. It does establish that these are data-producing game functions. Preserve them for the first migration. The live host also alters draw-distance input before calling original `sub_821DFFE8`, and can change LOD selection when a higher-detail drawable is resident; the capture must reflect these active overrides, not an assumed untouched retail build. See [current quality hooks, lines 4897 and 4935](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L4897).

### Cameras: keep the producing phase and the executed copy

The GBuffer context-update method `sub_8267CFF8(r3=phase,r4=context)` copies `context+16` into both `phase+176` and `phase+1184`. The latter is used by visibility preparation; the former is copied into deferred viewport commands. The current DrawScene/GBuffer association hooks observe the shared context **after** their original updates and retain the association only for the matching device/submitted-frame sequence. See [generated update, .46:26694](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L26694) and [presentation hooks, line 124](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_presentation_hooks.cpp#L124).

`sub_821BC948(r3=DC,r4=viewport)` constructs `CSetCurrentViewportDC`, initializes an embedded viewport at `DC+16`, copies the source with `sub_821499C8`, and writes its null/default flag at `DC+1024`. Its reported DC size is `1040` bytes. At execution, `sub_821BCA58` passes that embedded viewport, or zero, to `sub_828BD648`. The latter publishes the active viewport at `0x831C2200`. See [copy construction, .4:17034](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L17034), [execution, .4:17193](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L17193), and [active viewport setter, .65:23064](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L23064).

The current host reads the following fields from that active viewport:

| Offset | Existing host interpretation |
|---|---|
| `0x70` | Camera position. |
| `0x100` | View-projection matrix. |
| `0x140` | Inverse view matrix. |
| `0x180` | View matrix. |
| `0x1C0` | Projection matrix. |

These fields are already captured in [native environmental capture, line 3478](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L3478). [Temporal capture, line 158](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_temporal_hooks.inc#L158) explicitly compares projection and inverse view, because queue copies have different addresses despite describing the same camera. Model/world-dependent regions must not be used as camera identity.

**Proposed capture rule:** record an executed `ViewOccurrence` containing the copied camera matrices plus the frame generation, executed retail phase, list/task identity, viewport/target identity, and producer phase/context association when available. Treat the copied viewport address as provenance, not durable camera identity. Preserve auxiliary views as separate occurrences. A perspective matrix alone cannot identify the main camera: water, environment, mirror, phone, and frontend views can also be perspective views.

Retail phase IDs already recovered in [gpu_pass_origin.h](../../glue/rexglue-sdk-main/include/rex/graphics/gta4_native/gpu_pass_origin.h#L45) include GBuffer `31`, DrawScene `15`, water reflection `17`, environment reflection `19`, interior reflection `20`, warp shadow `21`, mirror reflection `36`, script 2D `13`, radar `2`, frontend/phone model `23`, and HTML `24`. ID `23` is shared; it does not independently distinguish frontend from phone. The current same-frame composite registry provides an additional primary-scene association, but it rejects bypassed or ambiguous composites and is not a universal view classifier. See [title_boundary.h](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/temporal/title_boundary.h#L24).

### Deferred DC storage, synchronization, and ownership

The command arena is at `0x82B38B58`. It has two page pointers, an execution selector at `+16`, producer selector at `+20`, execution cursor at `+24`, producer cursor at `+28`, and current task ordinal at `+32`. `sub_821BB3D8` allocates within a page of capacity `0xFA000` and sets an overflow marker when the page wraps. `sub_821BF990` rotates selectors and resets cursors. Current transition hooks already observe allocator wrap and consumer entry/exit: [allocator PPC, .4:13891](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L13891), [rotation PPC, .4:24513](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L24513), and [transition hooks, line 95](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_transition_hooks.cpp#L95).

DC headers contain a vtable pointer at `+0` and a packed word at `+4`. Generated `sub_82146790` fills the aligned size field by asking virtual `+8` for the command size. Generated `sub_821BB2D0` advances by `(header >> 3) & 0x7FF0` bytes, calls virtual `+4`, and compares `(header >> 18) & 0x3FFF` with its terminal token. Therefore `r5` at this consumer is a **terminal command serial, not an end memory offset**. The serial is reset after list closure, so it cannot serve as a globally unique object or execution ID. See [header finalization, .0:15560](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.0.cpp#L15560), [consumer, .4:13748](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L13748), and [list end, .4:14110](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L14110).

The queue at `0x82B36E90` maintains two task arrays at offsets `+4` and `+3600`, each a `128`-record ring with `28`-byte records and ring bookkeeping. The producer selector is at `+7200`. The task fields established by producer/consumer code are:

| Task offset | Meaning |
|---|---|
| `+0` | Arena start offset. |
| `+4` | Terminal DC serial, filled on list closure. |
| `+8` | Retail phase ID. |
| `+12` | Lifecycle state: producer writes `1`; list closure writes `2`; consumer writes `3` before execution and `4` afterwards. |
| `+16` | Task ordinal. |
| `+20`, `+24` | Additional copied producer-phase data; full meaning not established here. |

`sub_821BA858` publishes the building task through guest TLS `+20`; `sub_821BA750` closes it. `sub_821BA928` publishes the executing task through guest TLS `+16`, calls `sub_821BB2D0`, then clears TLS. See [task producer, .4:12255](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L12255), [task closure, .4:12101](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L12101), and [task execution, .4:12374](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L12374). This is the source of the existing execution-derived retail phase decoder; its TLS match also supports a resumed list whose first command is no longer `CNewDrawListDC`.

**Verified synchronization:** `sub_821B5890` calls the wait primitive on manager field `+4024`, toggles the task-queue selector, rotates the DC arena, toggles manager frame selector `+4032`, and signals field `+4020`. Worker `sub_821B5B20` waits on `+4020`, drains `sub_821BA928`, and signals `+4024`. The exact waits depend on a mode byte at manager `+4040`; there is also a callback-work branch. See [producer handoff, .4:374](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L374) and [worker loop, .4:773](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L773). These synchronization dependencies protect game-owned storage. Preserve them or implement an equivalent dependency before removing scheduling work; they are not dispensable merely because the original implementation used Xbox threading primitives.

**Verified retention, limited scope:** the entity DC constructor calls `sub_821BAE18`, which increments the model-info reference via `sub_8235F1F0` and appends its model ID to the selected queue's retention array. `sub_821BAF28` later walks that array and calls `sub_8235F200`. The resource-lifetime section examines the counter and release limitations. This supports capturing while the command executes; it does not authorize retaining arbitrary guest pointers in an asynchronous `FrameScene`. See [queue retain, .4:13082](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L13082) and [queue retirement, .4:13390](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L13390).

### Entity identity is lost unless explicitly carried forward

For the verified `CEntity` path, virtual `+136` targets `sub_823B63A0`. It receives the entity and category/fade arguments, examines drawable/model state, and constructs either a fragment-type DC or a `CDrawEntityDC`. On the ordinary path it snapshots a matrix and calls `sub_821BB638`. See [entity submitter, .21:64330](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.21.cpp#L64330).

The ordinary DC stores:

| Offset | Stored source |
|---|---|
| `+16` | Four-component encoded rotation produced from the source matrix by `sub_82860258`. Quaternion interpretation is strongly supported by normalization and inverse conversion in execution; matrix conventions still require validation. |
| `+32` | Source matrix's translation vector. |
| `+48`, u16 | Model ID supplied in constructor `r4`. |
| `+50`, byte | Constructor `r5`, supplied from the entity submission fade. |
| `+51`, byte | Constructor `r6`, supplied from the low byte of entity `+88` on this path. |
| `+52`, byte | Constructor `r7`, the result of `sub_8217DA80`. |
| `+53`, byte | Constructor `r9`, the submission category. |
| `+54`, byte | Constructor `r10`, the submission mode/flags argument. |

See [DC constructor, .4:14231](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L14231). These are exact stored fields; the unnamed byte fields should remain raw until all their consumers are classified.

At execution, `sub_821BB6D8` resolves model info through `0x82B3A1A0[model_id]`, obtains the drawable from its link, normalizes the encoded rotation, rebuilds a matrix at **guest stack `+96`**, installs the translation vector, sets draw parameters, and invokes drawable virtual `+32` or `+44`. See [DC execution, .4:14324](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L14324) and [stack matrix handoff, .4:14560](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L14560).

**Consequence:** the matrix pointer observed later in `sub_828D41A8` can be a reused stack address. The DC itself does not contain the original entity pointer. A drawable pointer also does not distinguish two entities sharing the same asset. Existing temporal scopes provide useful execution context, but their raw pointers must not silently become durable scene-instance keys.

**Proposed solution:** maintain generation-scoped producer provenance from entity submission to allocated DC, keyed by the queue/page generation plus command location and serial; consume that provenance during execution and copy an explicit owner/instance ID into the host packet. Reuse the game's pool-generation mechanism where verified. Until that mechanism is complete, distinguish an execution occurrence from a durable temporal instance, and disable per-instance history for ambiguous identities. Peds, props, fragments, skinned entities, particles, and procedural/UI DCs require their own producer coverage; the ordinary entity constructor is not universal.

### Concrete capture points and first milestone

| Boundary | What it can safely establish | What it cannot establish by itself |
|---|---|---|
| Return from `sub_824F19D8(scene_record)` | Final sorted visibility arrays for that scene record. | Final fades, accepted draw set, selected submodels, resolved palettes, or resource ownership beyond the capture. |
| `sub_821DC030` / `sub_821DB3C0` / `sub_821DAC40` | Scene ID, bucket/category/pass/filter, entity traversal order. | Full geometry/material state; some candidate entities are rejected later in the body. |
| Entity submission / DC constructors | Entity owner, model ID, category, fade, transform payload, DC provenance and retained model reference. | A complete universal capture path for every entity/DC type. |
| `sub_821BB2D0` and `sub_821BCA58` | Executed retail phase/task, command order, actual copied camera. | Material overrides and stack/transient geometry consumed deeper down. |
| `sub_828D41A8` / `sub_828D4268` and model/geometry execution | Selected drawable/LOD, rigid or skinned ownership, resolved transform/palette opportunity. | Effective replay-time texture/constants overrides unless captured at the final effective draw as well. |
| Effective native draw submission inside replay state scopes | Reference packet containing the actual consumed draw state and any replay overrides. | Durable entity identity unless the higher-level provenance accompanies it. |
| `sub_82A467D8` native present hook | Device-submitted-frame counter transition and present request. | Proof that every producer/worker packet for a semantic world frame has completed. |

The last limitation is material. The present hook increments device `+16544` and submits `PresentCommand`; temporal capture commonly uses the next sequence. However, multiple producer phases, the callback branch in the worker loop, auxiliary views, repeated scheduling, and alternative present origins mean that publication cannot simply mean “the GBuffer builder returned” or “a Present was observed.” The established queue handoff/drain provides a stronger candidate seal, but the exact association between queue generation, device sequence, and all frame producers still needs runtime proof. See [present hook, line 7355](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L7355) and [temporal scene sequencing](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_temporal_hooks.inc#L89).

**Proposed first milestone:** add observation-only scene capture while preserving the current renderer and all guest functions. Collect one complete main-view rigid geometry path with ordered phase/task/DC provenance, copied executed camera and transform, resolved material/geometry state, and owned resource payloads or proven resource versions. Finalize a host snapshot only after the associated queue generation is sealed and all relevant consumer scopes have closed. Cross-check its accepted draws against the effective native submissions, including cached-list replays, before drawing from it. Keep unsupported content on the current path without claiming complete scene coverage. No suppression or deduplication should precede this census.

Then render that captured path into a separate diagnostic target and compare image/order/resource coverage. Expand to skinned and fragmented entities only after per-instance identity and palette capture are proven. Only after required data dependencies have moved into the host representation should command emission be suppressed at proven hardware-facing leaves. Preserve visibility selection, animation/deformation, shader/material evaluation used as data, texture/render-target producers, model references, and producer/consumer synchronization until equivalent behavior exists.

### What the Skate reference contributes

The fresh Skate implementation demonstrates the architecture, but its object offsets and assumptions are title-specific. It captures sorted-list records before the dispatcher, captures dynamic state after the draw when constants have actually been resolved, gathers records at the guest frame boundary, and publishes an immutable `FrameScene` record container. Container immutability does not establish ownership of every referenced resource: the resource-lifetime contribution identifies guest vertex/index and texture dependencies that Skate still reads later. Skate also contains late palette/transform fixups, auxiliary-view rejection, transient data handling, and distinct UI publication. See [Skate list capture](../../Reference%20Projects/SK8-Engine-ios-fresh/src/skate3_native_render.cpp#L241), [post-draw dynamic capture](../../Reference%20Projects/SK8-Engine-ios-fresh/src/skate3_native_render.cpp#L699), [frame gathering](../../Reference%20Projects/SK8-Engine-ios-fresh/src/skate3_native_render.cpp#L582), [view selection](../../Reference%20Projects/SK8-Engine-ios-fresh/src/skate3_native_scene.cpp#L9168), and [immutable container publication](../../Reference%20Projects/SK8-Engine-ios-fresh/src/skate3_native_scene.cpp#L11216).

For GTA IV, the equivalent is an explicit combination of scene/owner provenance and executed state capture. Copying Skate's “first screen-shaped perspective view,” its sort-list offsets, or its pointer-based deduplication would not resolve GTA IV's deferred viewport copies, phase sharing, entity-identity loss, or worker completion. These are concrete prerequisites, not reasons to replace the game scene traversal.

### Remaining proof obligations from this track

- Enumerate every producer DC family and every ordinary, cached, procedural, skinned, fragment, particle, and UI execution path; quantify uncaptured native submissions.
- Establish numeric bucket/category/pass semantics from material/geometry consumers rather than sort-order guesses.
- Prove queue-generation/frame association and a publication barrier across the worker's normal and callback branches, alternate render modes, loading screens, movies/TV, and auxiliary views.
- Recover durable instance generations and ensure constructor provenance survives arena wrap, list resumption, DC reuse, entity pooling, and shared assets.
- Determine which culling results depend on GPU occlusion feedback and how those inputs are supplied in the current native backend; preserve conservative visibility until this is established.
- Validate camera matrix conventions, reflection handedness, orthographic/shadow treatment, and camera-cut rules against executed packets.
- Prove snapshot ownership for all referenced bytes; model-info retention alone does not establish every texture, palette, procedural buffer, or render-target lifetime.

<!-- END AGENT:scene_capture -->

## Materials, techniques, and pass dependencies

<!-- BEGIN AGENT:material_passes -->
### Conclusion and evidence boundary

**Recommendation:** start with a narrowly admitted set of executed, main-camera GBuffer geometry, retain the existing translated shaders and attachment formats, and replace only its draw emission. Keep the title's phase construction, material selection, camera calculations, logical resolves, and other producers running. This gives a scene representation that can be expanded without requiring a simultaneous rewrite of GTA IV's shading model.

The evidence below comes from the compiled generated PPC and the current host implementations. `liberty-decomp` metadata was used to locate functions and corroborate call relationships; no pseudocode was read. A metadata call graph is incomplete for virtual execution: for example, `get_function_info(sub_8235E6F8)` reported no callers while the generated body clearly constructs commands and dispatches the scene. A missing metadata edge or `hooked:false` therefore does not establish an unused function or absent host hook. Address reconstruction, record strides, and inventory counts were checked with Python. **Verified** means the cited code establishes the behavior; **proposal** identifies a migration decision; **unknown** identifies work this static audit has not established.

### The resolved material is a technique and pass, not just a texture set

**Verified:** `sub_828C6568` receives the effect/material object in `r3`, a material-column index in `r4`, a state-cleanup control in `r5`, and an explicit technique handle in `r6`. Its selection includes a forced global selector, a default chosen through `sub_828C20B0(1)`, and the explicit handle. When the explicit handle is zero, it reads a byte from the table pointed to by `effect+64`, indexed by the selector and column. It then selects a technique from the metadata behind `effect+24`, publishes that technique globally, and returns its pass count. The selector globals reconstruct to `0x82B0D1F8`, `0x82B0D1FC`, and `0x82B0D200`; the active-technique global is `0x831C3DE0`. [Selection and fallbacks, generated `.65`, `sub_828C6568`](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L44659).

| Verified structure or operation | Evidence | Consequence for capture |
| --- | --- | --- |
| The selector table uses three columns per selector; the selected byte is a one-based technique handle. Technique records have a 16-byte stride; their pass count is a `u16` at `+12`. | [Generated selection arithmetic](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L44717) | Record the resolved technique as well as the requested selector and column. An explicit or global override can change rendering for the same material object. |
| `sub_828C64C8` reads the technique's pass table at `+8`, selects a 32-byte pass by mode, publishes it at `0x831C3DDC`, and applies it through `sub_828C8F38`. | [Generated pass selection](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L44567) | The actual pass/mode belongs in the packet. A technique name alone is insufficient. |
| `sub_828C6620` selects column zero, loops over all returned passes, applies each pass, draws through `sub_828C42F0`, performs conditional cleanup, and clears active-pass/technique globals. The adjacent `sub_828C66E8` uses column one. | [Material draw loop](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L44767), [column-one path](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L44884) | Collapsing a material to one native draw loses multipass behavior. Capture one executed pass occurrence, with its relation to the containing material/model. |
| A pass contains a state-pair list at `+24` and a `u16` pair count at `+28`; each pair is two words and is applied by `sub_828E02E8`. The vertex and pixel stage descriptions start at pass offsets `0` and `12`. | [Pass application, `sub_828C8F38`](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L50826) | Fixed state must be the effective state at drawing, after this replay and subsequent changes. |
| Each stage selects a 12-byte shader record from the effect's stage table. Its parameter map has two-byte entries containing parameter and destination-register indices. The map count is at stage `+8`; the map pointer is at `+4`. | [Vertex stage application](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L50602), [pixel stage application](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L50720) | Parameter indices are effect-specific. Do not assign universal meanings to a constant register or texture stage from one observed shader. |
| Stage application consults values behind `effect+20`, override/count bytes behind `effect+36`, and 48-byte parameter definitions. It chooses distinct upload helpers according to those bytes. `sub_828DFF00`/`sub_828DFF28` obtain actual shader handles from shader-record `+8` and invoke the title's shader-binding entry points when the cached handle changes. | [Parameter upload branches](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L50638), [actual shader bindings](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L38090) | Copy the applied shader pair and constant state at draw time. Keeping an effect pointer for later decoding would observe mutable values and omit state established outside the material. |

The existing hooks already provide useful insertion points. `sub_828C6568` observes requested selection; `sub_828C64C8` records the exact effective technique/mode/pass for lighting before `sub_828C8F38` can replay draws; `sub_828C6620` preserves the original multipass loop. This exact-pass capture is currently conditional on a lighting context, so a general scene packet needs an equivalent path for admitted world materials. [Current material hooks](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L4451).

**Unknown:** this establishes how materials select programs and state, not a universal interpretation of every parameter or GBuffer channel. An `albedo / normal / roughness / metalness` record has not been proved sufficient for GTA IV. Texture-stage semantics must be established per shader family before moving to a semantic material representation.

### Proposed material record and the moment at which it becomes complete

**Proposal:** keep an exact compatibility material record beside the higher-level instance/mesh information. Deduplicate immutable portions only after their content and lifetime identity have been established.

| Record component | Required content and reason |
| --- | --- |
| Material selection | Effect identity and generation; metadata identity; requested selector/column/explicit handle; resolved technique, mode, pass, and pass occurrence. Preserve the distinction between the requested selector and effective result. |
| Programs | Vertex and pixel shader hashes/stages, specialization inputs, depth/coverage/output metadata, and the applicable early/late-test variant. These are already meaningful to the Metal shader cache. |
| Applied parameters | Owned vertex/pixel constants, boolean constants, relevant fetch/sampler words, and any host constants required by the translated shader ABI. Copy values rather than guest pointers. |
| Pipeline state | Effective blend, color-write, depth/stencil, cull, alpha/coverage, clip, viewport, scissor, topology, and vertex declaration state. Unusual or unproved state keeps the draw on the existing path. |
| Texture bindings | Versioned resource/view identities, fetch descriptors and sampler behavior, subresource selection, and producing-pass dependencies for GPU-generated textures. A guest texture handle by itself is not a stable identity or proof of readiness. |
| Outputs and order | Actual attachments and logical aliases, output-write mask, depth/stencil dependency, execution-list identity and ordinal, actual view, and ordered-segment identity. Preserve draw ordering until reordering safety is proved. |
| Geometry relationship | Instance/drawable/mesh and pose identity supplied by the earlier model hooks, joined to the material only when the actual draw executes. This is the point where a scene item gains information that a flat title-command queue lacks. |

**Verified host support:** the current Metal draw path reads the device state, decodes fixed state, checks the registered declaration, derives the requested attachments using the pixel shader's output mask, and captures those targets. It obtains the union of vertex/pixel used-texture masks, decodes each used texture fetch, prepares a versioned resource/view and sampler, and rejects sampling an active attachment. It uploads the vertex and pixel constant regions separately. These are concrete contracts to reuse, not shader semantics to guess. [Targets and state](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/draw.mm#L228), [texture/view preparation](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/draw.mm#L470), [constant upload](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/draw.mm#L701).

The current title-side `CapturedDrawSnapshot` and `CaptureDrawState` already copy mutable draw state for replay. A new record should use the same completeness principle while avoiding persistent references to a mutable guest device. [Snapshot structure](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L423), [snapshot population](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L505). The [capture infrastructure analysis](#existing-capture-infrastructure-and-migration-constraints) covers replay ownership and the execution-time patches; those patches must happen before a scene item is sealed.

### Pass identity comes from the executed list

**Verified:** `RenderPhase` is a host rendering-control enum; it is not the retail phase ID. The existing execution decoder reads `CNewDrawListDC+12` and corroborates it against the executing task record published through guest TLS. It validates start/terminal-serial/ordinal and task state, and supports resumed lists whose first command is no longer a new-list header. [Origin contract and decoder](../../glue/rexglue-sdk-main/include/rex/graphics/gta4_native/gpu_pass_origin.h#L13), [task validation](../../glue/rexglue-sdk-main/include/rex/graphics/gta4_native/gpu_pass_origin.h#L99).

Useful current classifications include retail `31` for scene-to-GBuffer, `1` for lights-to-screen, `15` for draw-scene, `16` for water-surface, `17` for water reflection, `19` for environment reflection, `20` for interior reflection, `21` for warp-shadow, `36` for mirror reflection, `13` for script-2D, and `23` shared by frontend and phone-model work. The shared value cannot distinguish those last two uses without further provenance. [Existing verified phase-name table](../../glue/rexglue-sdk-main/include/rex/graphics/gta4_native/gpu_pass_origin.h#L44).

The GBuffer and lights wrappers currently scope markers around `sub_8267D528` and `sub_8267D750`, but their generated bodies construct deferred commands. Thus a marker at phase-building time is not sufficient attribution for later draws. Carry the executed-list origin and resolved view in owned scene records, including cached-list replay. [Phase wrappers](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L6315), [GBuffer builder](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L27498), [lighting builder](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L27828).

### Verified GBuffer preparation, drawing, and publication

`sub_8267D528` rejects an invalid scene handle at phase offset `2344`, schedules setup callbacks, obtains the view at phase offset `176`, schedules a clear, dispatches the selected scene through `sub_821FC870`, and schedules closing callbacks. At the scene call it passes the phase's scene handle, the field at `+2356` bitwise-ORed with mask `0x9`, and mode `4`. The queued setup includes `sub_824F50F0`; closing includes `sub_8267D1C0` and `sub_824F6AF0`. This is a local command sequence established by the builder, not a claim that all frame phases execute in a single fixed global order. [Invalid-scene check and preparation](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L27516), [scene dispatch and closing commands](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L27683).

`sub_824F50F0` performs the target/tiling preparation. `sub_824F6AF0` performs a sequence of resolves through `sub_82A3CC68`, including output wrappers and aliases, an intermediate operation through `sub_824F56F8`, state restoration, and the subsequent `sub_822CF200` call. The original rectangle loop is visible in PPC; the current native hooks alter the hardware-facing implementation. A migration must preserve the logical publications even if it chooses a different physical Metal pass or texture layout. [GBuffer setup executor](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L49956), [resolve/publication executor](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L53897), [resolve calls and aliases](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L54011).

The current host implementation makes an important depth distinction explicit: the title renders current depth into the multisampled `gbuffer-z-aa` wrapper at global `0x83016B40`; output slot three at `0x83016B30` is its resolved sampled-depth wrapper. The packed-depth aliases at `0x83016B50` and `0x83016B54` use another layout, with the texture at wrapper `+24`, rather than the render-target wrapper's `+72`. Replacing the depth attachment with the sampled-depth object or treating all aliases as equivalent would violate the existing interface. [Wrapper globals and layouts](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L235).

**Implication:** suppressing the entire GBuffer phase would remove both raster work and the commands that establish/publish its outputs. Replacing its geometry while leaving setup, clears, attachment identities, alias publication, and consumers intact is a much smaller change. The first migration should preserve the existing GBuffer encoding rather than introduce new channels simultaneously.

### Deferred lighting includes conditional copies, stencil, contributions, and special effects

**Verified builder sequence:** `sub_8267D750` schedules view/matrix setup, conditionally schedules a shadow-related callback when phase flags contain `0x2000`, schedules `sub_824F7328`, binds deferred inputs through repeated `sub_824F4C90` calls, and has an additional branch controlled by global `0x82AA8512`. It then schedules mode-dependent setup through `sub_824F5AD0`, calls the global-light builder `sub_822B08B0`, schedules closing work, and follows another mode-dependent path through `sub_822B1BE0`. It is not a single fullscreen lighting draw. [Initial setup and conditional callback](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L28056), [input bindings](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L28235), [special branch and subsequent modes](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L28517), [global-light scheduling](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.46.cpp#L28957).

`sub_824F4C90` chooses deferred texture parameter handles by its index and passes the supplied texture to `sub_828CD750`. `sub_824F6208` chooses the deferred-effect technique and pass; selectors zero and one can override the incoming mode through `sub_8235CF40`, and the null selector-handle path can fall back through the common material selector. [Deferred texture binding](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L49303), [selector branches](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L52562), [common material/pass application](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L52893).

The current host's recovered selector labels show the breadth of this effect: directional/global lighting, local light and shadow volumes, filler volumes, shafts, coronas, bright lights, smoke boards, ambient volumes, textured lights, depth copy, reflection mip blur, and water effects. The labels are cross-checks for the actual selector path, not an independent reason to classify a draw. [Selector-name mapping](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L766), [generated effect/handle initialization](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.32.cpp#L55997).

The actual point/spot executor, `sub_822B0F08`, demonstrates dependencies a replacement must retain:

- It filters record types, performs an optional cookie lookup, and separately performs visibility rejection. A missing cookie continues with a fallback; it does not reject the light. [Record and cookie branches](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.12.cpp#L36272), [visibility test](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.12.cpp#L36464).
- A shadow lookup returning `-1` selects a path without that shadow; a valid result triggers additional shadow setup. [Shadow availability branch](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.12.cpp#L36483).
- Depending on a global flag, it can skip the stencil pass. Otherwise it selects selector `3`, chooses the appropriate volume mode, draws the volume, and closes the technique. It then uploads light parameters and draws the actual contribution. [Optional stencil and contribution sequence](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.12.cpp#L36804).

Consequently, pairing every local contribution with a mandatory preceding stencil would be wrong, as would treating disabled color writes as proof of redundant work. The existing `LightingContext` records source record, view, execution occurrence, requested selector/mode, effective technique/pass, and whether stencil was selected. Its occurrence tracker joins only matching executions and explicitly supports stencil-free contributions. These semantics are directly reusable. [Lighting contract](../../glue/rexglue-sdk-main/include/rex/graphics/gta4_native/lighting_semantics.h#L48), [stencil/contribution joining](../../glue/rexglue-sdk-main/include/rex/graphics/gta4_native/lighting_semantics.h#L126).

**Unknown:** the special branch controlled by `0x82AA8512` and every selector's image-space meaning have not been fully reconstructed here. Preserve those commands in the first migration. No claim is made that all GTA lights can already be expressed as a generic position/radius/color array.

### Shadow, reflection, and water producers are separate dependencies

| Producer | Verified behavior | Migration consequence / remaining uncertainty |
| --- | --- | --- |
| Warp-shadow, `sub_82524810` | Checks the phase scene handle and shadow-context state; schedules target/view/clear work; loops over caster dispatches through `sub_821FC538`, with callbacks around them. Later branches select additional modes. [Entry and context tests](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L30176), [caster loop](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L30508). | Keep caster lists and shadow resource publication. A fixed cascade count is **not established** by this audit. The host's count of two describes copied shadow contexts, not a proved count of cascades. [Context-count definition](../../glue/rexglue-sdk-main/include/rex/graphics/gta4_native/shadow_distance_util.h#L10). |
| Water reflection, `sub_825210F0` | Conditional globals and scene validity control execution; the phase constructs its own view/clear/state work, sets a technique override, and calls `sub_821FC870` with mask `2317`, mode `2`. [Builder](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L21675), [override and scene dispatch](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L22060). | The reflected view is a distinct consumer of scene geometry. Do not admit these draws to the main-camera GBuffer pilot based solely on mesh or shader identity. |
| Mirror reflection, `sub_82521628` | Tests additional flags, uses its phase view, chooses mode `1` or `2`, and calls scene dispatch with mask `775`; temporary state is restored. [Builder](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L22466), [mode selection and dispatch](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L22844). | Preserve view identity and mode, not only a generic “reflection” label. |
| Environment reflection, `sub_825225E8` | Performs separate setup, sets a capture flag, changes camera parameters, dispatches with mask `4893`, mode `8`, then restores state. Interior reflection has a separate phase body at `sub_82522A38`. [Environment entry](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L24880), [environment scene dispatch](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L25314), [interior entry](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L25518). | The full interior branch and all reflection consumers remain **unknown** here. Current host registration distinguishes reflection families and color/depth roles. [Reflection registration](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L6118). |
| Water-surface phase, `sub_82521990` | Maintains a reset/countdown field at phase `+2352`, chooses between wrappers at `+2192` and `+2208`, binds the other target for sampling in the ordinary path, and toggles phase byte `+2356` unless freeze conditions apply. The reset path schedules `sub_822923A8` and clears. [Persistent state and target choice](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L22990), [read/write target selection](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L23164), [toggle](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.34.cpp#L23304). | This is a persistent ping-pong producer with CPU-side state, not merely an optional visible water mesh. Suppressing its builder can break subsequent frames even if current-frame water is offscreen. |

The current water override gives a concrete downstream shader contract: its samplers include `DepthBuffer`, `NormBuffer`, `ReflectTexture`, `SurfaceTexture`, and `gShadowZSamplerDir`; the shader actually samples those resources. This is direct evidence that water shading combines generated scene/depth/normal, reflection, surface, and shadow inputs. The override is a shader implementation with localized shoreline changes, so it should not be treated as proof of every retail water variant's behavior. [Sampler declarations](../../LibertyRecompLib/shader_overrides/water/water_ps1_smooth_shorelines.hlsl#L851), [depth sampling](../../LibertyRecompLib/shader_overrides/water/water_ps1_smooth_shorelines.hlsl#L1247), [normal sampling](../../LibertyRecompLib/shader_overrides/water/water_ps1_smooth_shorelines.hlsl#L1306), [reflection sampling](../../LibertyRecompLib/shader_overrides/water/water_ps1_smooth_shorelines.hlsl#L1406).

### Transparency, decals, and draw-scene work retain their existing order initially

**Verified:** `sub_8235E6F8` is another scene-phase builder. It tests scene validity, a phase byte at `+2352`, and flags at `+2272`; it schedules different command sequences and scene dispatches under those conditions. It is not established as a single “transparent pass” by its address or metadata. [Generated draw-scene builder](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.18.cpp#L47448).

The scene-capture investigation establishes different ascending/descending sort behavior across numeric buckets, but not a complete mapping from every bucket/mask to opaque, decal, alpha-test, or blended semantics. In particular, a distance sort is not proof that every material in that bucket has the same blend or depth behavior. **Proposal:** keep numeric bucket/category/pass/filter provenance, actual shader and fixed state, and the title's execution order. Keep decals, transparency, unknown alpha coverage, and state-sensitive overlays outside the initial allowlist. Admit them only after their overlap, depth/stencil, and multipass behavior has been validated. The current Metal renderer itself distinguishes coverage/depth shader metadata and effective output state rather than relying only on object categories. [Shader metadata](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/shaders.mm#L152), [draw output-state decoding](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/draw.mm#L228).

### Postfx, phone, TV, and HUD have their own producer/consumer chains

**Postfx, verified:** `sub_822D1710` changes internal state and invokes `sub_822CFC00`. The latter binds deferred outputs and postfx-owned textures, runs repeated destination/mode combinations through `sub_822CF300`, and swaps history-related wrapper fields at `+64`/`+68` according to `+72`. The exact physical interpretation of every intermediate is not established here, but their distinct production and later consumption are visible. [Composite entry](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.13.cpp#L48848), [input bindings](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.13.cpp#L44913), [history-related state](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.13.cpp#L46264).

The helper `sub_822CF300` selects a destination and viewport from its texture wrapper, selects a technique using material column `2`, applies the chosen mode, and emits fullscreen geometry. Consequently, replacing the whole composite with one final blit would discard a sequence of techniques and intermediates. The host explicitly retains the stock composite implementation and brackets it with temporal events; its AA adjustment is a narrow parameter-upload override, not wholesale removal of tone mapping, depth of field, bloom, or motion blur. [Fullscreen helper](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.13.cpp#L43521), [current preserved composite wrapper](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L6259), [localized AA upload adjustment](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L6229).

**Phone, verified host observation:** the existing hooks follow the phone builder `sub_82174AD8`, command finalization `sub_82146790`, phone clear executor `sub_821BCA78`, phone-model executor `sub_82140660`, script-2D builder `sub_8235E468`, and population `sub_8235DDD8`. They preserve every original function. Separate command-origin tracking is already necessary because the phone's work executes later, and retail phase `23` is shared with frontend rendering. [Phone hooks](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_phone_trace_hooks.inc#L9), [phone execution and script-2D](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_phone_trace_hooks.inc#L39).

**TV, verified host observation:** current tracing identifies the `script_rt` wrapper/surface/texture and captures decoder frame-table state and plane handles during effect binding. The trace explicitly labels this `effect-binding-not-draw`. It establishes resources and binding events to preserve; it does **not** by itself establish the complete visible TV draw path or prove when every sampled plane is consumed. [TV target and decoder binding](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_tv_trace.inc#L18), [binding-evidence limitation](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_tv_trace.inc#L69).

**HUD/radar:** the host has a separate radar-section wrapper around `sub_821BD0A0`, and the execution-origin table distinguishes radar, script-2D, HTML, and frontend/phone work. This supports preserving separate view/output handling. A complete ordering of all HUD/script/TV/phone work relative to final composite is **not established** by this section. [Radar wrapper](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L6300), [retail phase classifications](../../glue/rexglue-sdk-main/include/rex/graphics/gta4_native/gpu_pass_origin.h#L46).

### Dependency summary and what may be replaced

This is a dependency inventory, not a fully recovered total frame schedule. Conditional phases, multiple views, resumed command lists, and persistent textures must remain explicit.

| Dependency | Evidence status | What a replacement must preserve |
| --- | --- | --- |
| GBuffer geometry → current attachments → resolves/aliases → deferred texture binding | Verified through the GBuffer and lights executors above. | Correct contents, formats, depth/stencil state, logical resource publication, and ordering before the first consumer. |
| Shadow caster work → shadow resources → shadowed light/water variants | Caster dispatch and shadow-selection branches are verified; water sampling is verified in the current override. Full cascade topology remains unknown. | Shadow-camera provenance, material variants, updates, and texture availability. |
| Reflection views and water ping-pong → water shading inputs | Distinct producer phases and current shader inputs are verified; every reflection variant's consumer chain is not. | Persistent versions and view/face/subresource identity; no main-view deduplication of distinct captures. |
| Postfx intermediate draws and history → later composite passes | Verified parameter binding, repeated target/mode helpers, and history-related field updates. | CPU history/state updates and defined GPU intermediates, even if the implementation later changes. |
| Decoder/phone/script resources → UI or world consumers | Target/binding provenance is verified; complete consumer order is not. | Keep these paths on the existing renderer until captured draw evidence identifies each dependency. |
| GPU-produced texture → CPU lock/readback | Verified by the current Metal resource/readback implementation; detailed in the resource-lifetime contribution. | Flush/visibility, initialized-subresource checks, and guest-memory publication; a scene queue cannot defer this producer past the readback. |

The hardware-facing encoding, GPU command submission mechanics, and raster implementation can be replaced. The title's calculations, filtering, command construction, material selection, resource creation/publication, persistent water/postfx state, and CPU consumers are data-producing logic. Being located inside a render function does not turn that logic into a hardware wait that can be stubbed. The resource-lifetime contribution documents the current alias and readback contracts that make this distinction observable.

### Translated-shader reuse versus a handwritten material port

**Verified:** Metal already loads compiled libraries from the shader archive and resolves functions by shader hash, stage, specialization, early/late variant, and UI variant. It exposes used-texture masks, output/depth/coverage metadata, and vertex attributes. These shaders are usable by a new scene encoder if it preserves their inputs and state contract. A scene renderer does not inherently require replacing the shading programs. [Archive-library loading](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/shaders.mm#L74), [metadata](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/shaders.mm#L152), [function selection](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/shaders.mm#L176).

A Python inventory of the current source tree found **1,356 unique hexadecimal shader-cache entry keys** in `shader_cache.cpp` and **1,270 files** under `shader/rage_shaders`, consisting of **1,267 `.bin` files and three `.fxc` files**. These are source inventory counts, not proof of Metal archive completeness, executed coverage, or the number of semantic material families. Runtime-captured names appear in the cache alongside named effects. [Current cache entries](../../LibertyRecompLib/shader/shader_cache.cpp#L2).

The fresh Skate reference demonstrates how much title-specific work a handwritten material path entails. Its `DrawItem` carries environment-family classification, distinct dynamic-object shading, spec/detail inputs, water/transparency/cloth/character behavior, pending draw-state completion, caster-bank arbitration, copied bones, and retained-resource restrictions. Its GPU implementation then chooses specialized rendering branches. These are Skate semantics, not a GTA IV material schema. [Material-family fields](<../../Reference Projects/SK8-Engine-ios-fresh/src/skate3_native_scene.h#L321>), [pending state, pose arbitration, and ownership](<../../Reference Projects/SK8-Engine-ios-fresh/src/skate3_native_scene.h#L356>), [transparent ordering](<../../Reference Projects/SK8-Engine-ios-fresh/src/skate3_native_scene_gpu.cpp#L11261>). Its `RenderScene` entry explicitly accepts D3D12 or Vulkan, so it is not an existing native-Metal renderer that can be dropped into this backend. [Backend check](<../../Reference Projects/SK8-Engine-ios-fresh/src/skate3_native_scene_gpu.cpp#L8664>).

**Proposal:** separate the architectural migration from shader-parity work. First create stable scene instances and owned pass/material records, use existing translated shaders, and preserve producer/consumer boundaries. Later replace proved shader families individually when there is a concrete performance or feature reason. A full handwritten replacement additionally requires recovering channel packing, material variants, layered/detail normals, skin/cloth deformation, alpha/coverage behavior, light/cookie/shadow variants, water/reflection composition, and postfx history. That scope is substantially larger and is not completed by collecting a mesh and diffuse texture.

### First replacement target, exact boundaries, and validation

**Proposed pilot:** a small allowlist of main-view GBuffer draws with verified shader pairs, supported rigid geometry, ordinary opaque fixed state, and fully captured textures/constants. Require executed retail phase `31`, corroborated main-view/attachment identity, and actual fixed-state eligibility. Neither the phase alone nor an assumed “opaque bucket” is sufficient. Leave skin/cloth, decals, alpha-tested or blended draws, stencil-sensitive work, reflections, shadows, water, postfx, and UI on the current path initially.

The capture and submission sequence should be:

1. Enrich instance/mesh identity in the executed model hooks while preserving original title work. Observe material selection and effective pass at the existing material hooks.
2. At the actual draw, after material/pass and execution-time replay state are applied, validate the allowlist and take owned snapshots of the complete material, geometry, pose/world, resource views, outputs, and executed-list provenance. An incomplete item remains on the current renderer.
3. Accumulate only a contiguous ordered segment whose resources and output dependencies are understood. Keep its exact order initially. Seal/emit that segment **before** an unsupported draw, clear/state operation that changes its interpretation, resolve, target consumer, readback, or other ordering boundary. A captured subset cannot be delayed until the end of the frame while uncaptured consumers proceed.
4. Preserve the GBuffer setup and closing executors and their logical output interface. For a segment that reaches the ordinary GBuffer close, its geometry must be emitted before `sub_824F6AF0` performs the resolve/publication sequence; any earlier consumer requires an earlier boundary. The close executor is an upper bound, not permission to ignore intervening commands.
5. Validate a replacement segment completely before suppressing its original draw emissions. Once a replacement segment has committed, a later fallback must not also replay that segment's original draws. Admission/fallback needs an explicit per-segment ownership result.

This changes which system owns the admitted geometry draws while preserving the rest of the title's render calculations and dependencies. It becomes a scene migration when the packets carry stable mesh/instance/material/view relationships and the new encoder owns admitted segments; merely deferring the same opaque title-command bytes would remain command replay.

Required validation before expanding suppression:

- **Capture coverage:** for each candidate draw, compare shader pair, resolved technique/pass, declarations/ranges, constants, texture versions, fixed state, attachments, view, execution origin, and ordering with the current emitted command. Include cached-list replay and resumed lists.
- **Output equivalence:** compare GBuffer colors, current depth/stencil, resolved sampled-depth, and aliases before downstream lighting. A matching final image alone can hide an unconsumed or overwritten incorrect intermediate.
- **Dependency scenarios:** exercise interior/exterior transitions, shadowed and unshadowed local lights, lights with missing cookies, reflection-visible geometry, water reset/freeze/steady-state behavior, phone/frontend/script-2D, TV, and resource readback/streaming. Keep unproved families on the current path while collecting evidence.
- **Order and fallback:** force mixed admitted/unsupported segments and admission failures. Check that every original or replacement draw executes exactly once and that resolves/readbacks never run before their producers.
- **Performance attribution:** measure scene capture, state/resource preparation, Metal encoding, GPU pass time, and memory traffic separately. Compare real title/GPU frame cadence separately from generated or displayed frames. The current renderer can submit asynchronously; do not assume blanket CPU/GPU synchronization explains the performance issue without measurements.

No implementation or runtime validation was performed for this research. The remaining proof work is a complete executed-frame dependency trace, shader-family/channel semantics for any proposed handwritten replacements, exact alpha/decal bucket classification, full shadow-cascade topology, and complete phone/TV/HUD consumer ordering. None of those unknowns requires blocking the tightly scoped compatibility-shader pilot described above, provided the allowlist and ordered fallback rules remain strict.
<!-- END AGENT:material_passes -->

## Geometry, animation, streaming, and resource lifetimes

<!-- BEGIN AGENT:resource_lifetimes -->
### Resource investigation: conclusion and evidence boundary

**Verified:** the title exposes a useful draw-time ownership window, but the current code does not establish a general lifetime lease for an entire asynchronous scene. Its draw queue retains model references; its geometry draw can select alternate buffers; its skinning path constructs a remapped palette on the guest stack; and several resource destruction paths free allocations without calling the D3D release function currently observed by the renderer. **Proposed:** build immutable, shareable resource versions while the relevant guest execution is still active, then let decoding and Metal encoding consume only those versions. Moving the present pointer traversal to a later frame-building or render thread would introduce additional lifetime assumptions.

This investigation used the `liberty-decomp` MCP metadata/call-graph/vtable tools for discovery and the generated PPC plus active hooks for behavioral proof. No pseudocode was read. Class names such as `grcGeometry` and `grcVertexBufferD3D` are useful labels; the field accesses below are derived from this generated build. One concrete metadata discrepancy illustrates the distinction: the geometry destructor writes vtable **0x820978A4**, and big-endian words read from `default.bin` at that address identify slot `+8` as `0x828E7000` and slot `+12` as `0x828E57B0`. The MCP top-level class record instead reported `0x82097764`; that address must not be used as the runtime table. The address calculation and raw-binary offsets were checked with Python. [Destructor instructions](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L51420), [raw image](../../gta_iv/xex_excavation_retail/default.bin).

### Verified drawable, model, geometry, and material traversal

The following table records the actual register/data relationships. Semantic labels describe the observed use; they do not claim a complete recovered C++ layout.

| Boundary | Verified input or field relationship | Capture implication and source |
| --- | --- | --- |
| `sub_828D41A8` | `r3` owns the model lists; `r4` is the material-table owner propagated downstream; `r5` is the world-matrix source; `r6` is the material bucket; `r7` selects the model list/LOD; `r8` is the optional visibility-mask object. It loads the list pointer at `r3 + 4*(r7+12)`, calls `sub_828BD250` with the matrix in `r4`, then traverses list pointer `+0` with `u16 +4` count. | Capture the selected list, matrix value, and effective visibility/bucket decision during this occurrence. A drawable pointer alone omits the selected state. [PPC entry and traversal](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L10007). |
| `sub_828D4268` | `r3` owns the lists; `r4` is the material-table owner; `r5` is an optional world matrix; `r6` is a prepared pose block; `r7` is bucket; `r8` is list/LOD selector; `r9` is visibility-mask object. The matrix is copied into its stack frame. If absent, pose-header translation contributes to the constructed matrix. | Treat `r6` as a verified prepared-pose input, not as a proven complete skeleton object. The producer and complete allocation lifetime of this pose block remain unresolved. [Entry](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L10117), [matrix branches](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L10158). |
| Per-model path in `sub_828D4268` | Model byte `+25` selects the skinned route through `sub_828C4578`; otherwise byte `+23` selects a bone used by `sub_828CAF58` to produce a rigid bone-attached matrix. The latter may be composed with the supplied world matrix before `sub_828C4338`. | Skinning, rigid attachment to a bone, and ordinary rigid placement need distinct capture records. Copy the final matrix used by the selected route. [Route selection](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L10265), [final matrix setter](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L10445). |
| `sub_828C4338` / `sub_828C4578` | Model `u16 +26` drives the draw loop. Model `+16` points to `u16` material indices; the material-table owner `+8` points to the corresponding pointer table. The effective material may be overridden, and its bucket selection is also part of the execution. | Snapshot the evaluated material binding for each selected geometry/pass. Caching only the model's original material index omits override behavior. [Rigid selection and bucket test](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L39705), [skinned entry](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L39874). |
| `sub_828C42F0` / `sub_828C4310` | Model `+4` is the geometry-pointer array. Geometry index selects its pointer; the rigid route invokes virtual `+8`, while the posed route supplies the prepared pose in `r4` and invokes virtual `+12`. | A model snapshot needs its actual geometry selection, not just a drawable/model identifier. [Rigid and posed dispatch](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L39510). |
| `sub_828E7000` | Geometry `+72` being nonzero selects the buffer index from global `0x831C6214`; otherwise the selector is zero. Selected VB is at `geometry + 4*(selector+3)`, selected IB at `geometry + 4*(selector+7)`. Geometry `+44` supplies the count argument; `u16 +54` supplies the primitive argument. | Freeze the actual selected VB/IB versions at execution. The geometry address and one fixed VB slot are insufficient. [Buffer selection](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L54772). |
| Auxiliary vertex stream | When geometry `+68` is nonzero, `sub_828E7000` binds an additional stream and uses declaration `+64`; otherwise it uses declaration `+4`. `sub_828E70C0` changes this association and can destroy the alternate declaration. | Capture all active streams and the declaration version. Do not assume every geometry is one interleaved stream. [Draw branch](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L54802), [association mutation](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L54882). |
| `sub_828BFC00` | VB wrapper `+28` supplies the D3D buffer, `+12` its stride; IB wrapper `+12` supplies the D3D index resource, with wrapper `+4` limiting the count. The declaration wrapper is dereferenced before D3D binding. | Preserve the final declaration, buffer ranges, topology, and index/count semantics already decoded by the backend. Reusing these translations avoids reconstructing them from guessed resource layouts. [Binding and draw](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L29033). |

**Verified distinction:** the alternate-buffer selector and the skinning selector are separate decisions. An animated instance can use persistent mesh bytes with changing pose constants; a geometry can also select changing buffer storage independently. Accessors `sub_828E5B48` and `sub_828E5C20` additionally select between globals `0x831C6214` and `0x831C6210`. **Unknown:** the complete set of producers and rotation cadence for these selectors, and every CPU deformation writer. No claim that a geometry is immutable should follow solely from its class, its address, or its being drawn through the rigid function. [VB accessor](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L51777), [IB accessor](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L51898).

### Pose and transform lifetime: copy the value used by the draw

**Verified per-geometry palette:** `sub_828E57B0(r3=geometry, r4=prepared_pose)` reads a `u16` count from geometry `+62` and a pointer to `u16` bone-remap entries from geometry `+56`. For each entry it copies **48 bytes** from `prepared_pose + 32 + 48*remap[i]` to temporary guest-stack storage. It then calls `sub_828BFE48` with `r3=64`, `r4=stack_palette`, and `r5=3*bone_count`, before invoking the rigid geometry virtual. `sub_828BFE48` forwards the constant upload to `sub_82A42168`. This proves both the remapping and the upload boundary; it does not justify retaining the palette pointer after the call returns. [Palette construction and upload](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L51234), [constant wrapper](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L29376).

**Proposed capture:** copy the resolved palette at that point, associated with the exact geometry/pass occurrence, or capture the corresponding constant-upload bytes while a verified geometry scope is active. For an initial implementation this has fewer assumptions than walking a skeleton later. If a later implementation snapshots the prepared pose instead, it must also own the remap, row convention, and the exact pose generation used by that occurrence. A single pose pointer, or even one palette per entity, does not encode the geometry remapping. The rigid bone-attached route must preserve the output of `sub_828CAF58`, which expands the record at pose `+32+48*index` and applies pose-header translation at `+16/+20/+24`. [Bone-attached matrix construction](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L55568).

**Verified transient transform:** the scene investigation traced `CDrawEntityDC` execution through `sub_821BB6D8`, which reconstructs its world matrix at guest stack `+96` before calling drawable virtual methods. Its matrix pointer can therefore be reused by unrelated draw commands. The current temporal hooks store pointer-valued instance/drawable/pose identities, and the draw hook records those identities; they do not pin or copy the upstream objects. A new scene identity must distinguish a stable entity generation, when provable, from the draw occurrence and from the matrix's storage address. [Stack matrix construction](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L14500), [temporal identities](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_temporal_hooks.inc#L6), [drawable hook scopes](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L4503).

**Unknown:** this investigation has not proved the complete animation producer schedule, the ownership root of every prepared pose, or synchronization between animation updates and a new host-side traversal. The verified draw-time copy avoids depending on those unanswered questions for the pilot. It also preserves the title's game logic: animation evaluation remains executed until its outputs and side effects are separately understood.

### Queue references help define a capture window; they are not an asynchronous lease

**Verified:** `sub_821BAE18` resolves a model ID through the table at `0x82B3A1A0`, calls `sub_8235F1F0`, and records the ID in a selected queue list. `sub_8235F1F0` increments `u32 modelInfo+68`; `sub_8235F200` decrements the same field. Queue cleanup `sub_821BAF28` walks its saved model IDs and calls the decrement. Both count functions are plain load/store operations, with neither an atomic operation nor destruction inside the function. [Queue retain](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L13082), [reference operations](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.18.cpp#L49084), [queue cleanup](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L13390).

The reference has a verified streaming consequence: `sub_822778E8` requires `modelInfo+68 == 0` before calling `sub_821D0118`; that function maps the module-relative ID and tail-calls the streaming unload operation `sub_82513A10`. This proves protection against at least that unload path. It does **not** prove that every unload path consults this count, that it protects every dependency or prepared pose, or that a renderer worker can safely extend it. [Zero-reference gate](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.10.cpp#L33317), [unload adapter](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.4.cpp#L63558).

**Proposed prerequisite:** for each resource family admitted to the scene pilot, establish the lifetime transaction under which headers, dependency tables, and payloads can be copied coherently. Existing queue retention is evidence for a useful execution window; it is not permission to invoke non-atomic guest reference operations from arbitrary workers. A producer-side copy must finish before the title releases that protection. If retention is intentionally extended later, its thread, ownership root, dependency coverage, and release point must all be proved.

### Destruction, dirty data, and the coverage gap

The following are verified lifetime events. They show why D3D-handle observation alone cannot establish source ownership.

| Object/path | Verified behavior | Consequence |
| --- | --- | --- |
| Model `sub_828C4A80` | Traverses geometry array `+4` using `u16 +8`, destroys each geometry, and frees associated allocations. This destructor count differs from draw-loop `u16 +26`. [Source](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L40607). | Do not infer ownership-array bounds from the draw-loop count. |
| Geometry `sub_828E58E8` | Destroys alternate declaration `+64`, the VB/IB wrapper arrays beginning at `+12`/`+28`, remap allocation `+56`, and base declaration `+4`. [Source](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L51420). | A geometry address must be paired with an owner generation; the geometry's subobjects also have replaceable lifetimes. |
| VB `sub_828ED118` | Unlocks when wrapper byte `+6` says it is locked. It calls `D3DResource_Release` for wrapper `+28` only when the resource flag mask `0x100000` is set; it then clears that pointer. Base destructor `sub_828CFBB0` frees wrapper `+16` through `sub_821B3560` and wrapper `+24` through `sub_82651798`. [Derived destructor](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L69309), [base destructor](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L66998). | Some source allocation lifetimes are outside the observed D3D release path. The flag's complete ownership semantics are not inferred from its value. |
| IB `sub_82902018` | Similarly calls D3D release on wrapper `+12` only under flag `0x100000`. Base `sub_828F42C0` frees wrapper `+8` through `sub_82651798`. [Derived destructor](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.67.cpp#L47634), [base destructor](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.67.cpp#L14729). | Index payload ownership also needs owner/range generation coverage. |
| Texture `sub_828DB6D8` → `sub_828BEB08` | The wrapper passes its resource at `+24` to `sub_828BEB08`. Under flag `0x100000`, this calls D3D release. Otherwise it waits through `sub_82A49438`, frees backing derived from resource header `+32`/`+48` through `sub_82651798`, then frees the header through `sub_821B3560`. [Texture destructor](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L27536), [resource teardown](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.65.cpp#L26486). | Direct texture teardown can bypass `ReleaseResourceCommand`; a clean cache entry is not proof that its source owner still exists. |
| Active D3D release hook | Calls the original `D3DResource_Release`, then emits `ReleaseResourceCommand` if its returned count is zero. [Hook](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L5410). | Useful coverage for this API path; it cannot observe the alternate frees above by itself. |

`sub_82651798` and `sub_821B3560` route frees through the TLS allocator's virtual method. The active `sub_821B3560` override reviewed here performs audio-lifetime diagnostics and forwards to the original; it does not publish renderer allocation generations. Consequently, renderer invalidation would need a proved resource-owner or allocation-range event, rather than assuming the existing generic free hook already provides one. [Allocator thunk](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.44.cpp#L56235), [generic free](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.3.cpp#L49037), [active audio tracing hook](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_audio_lifetime_trace.cpp#L963).

**Verified dirty-write support worth preserving:** the native resource-lock sidecar tracks nested locks and dirty ranges; the unlock hook publishes a `ResourceUnlockCommand` at the outermost unlock and distinguishes guest writes from no-dirty-update access. The generated VB wrapper paths also explicitly lock, store the returned pointer, mark byte `+6`, and later unlock. This is an appropriate version-change signal where used. **Unknown:** complete coverage of direct CPU writes, alternate-buffer producers, allocation relocation, and every resource wrapper. A partial lock hook plus a cache hit must not be treated as proof of immutability. [Lock tracking](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L3666), [lock/unlock hooks](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L5431), [VB lock path](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.66.cpp#L68857).

### Streaming generations: existing diagnostics do not pin memory

**Verified:** the streaming sidecar records a per-entry generation and table identity, and resets its tracking on table replacement. In the `sub_82511890` hook, generation increments only on a transition from state zero to a nonzero state. This tracking is conditional on modern streaming or tracing being enabled, and the hook calls the original before updating its records. No connection from this record to the Metal resource-version cache or a rendering lease was found. [Record and table binding](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_streaming_hooks.cpp#L108), [transition hook](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_streaming_hooks.cpp#L448).

The ordering matters: `sub_82513A10` dispatches the resource category's module callback through module `+16`, handles dependencies through another callback, adjusts accounting/list state, and calls `sub_82511890(entry,0)` near the end. Thus a renderer notified only after the state transition can learn about release after category-specific teardown has run. That notification is useful for diagnostics and stale-cache rejection; it cannot retroactively protect a concurrent copy. [Unload and callback](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.33.cpp#L55631), [final state change](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.33.cpp#L55957).

**Proposed prerequisite:** separate resource allocation generation from streaming-entry generation and content generation. Prove the mapping from an admitted model/texture to its backing ranges, observe owner replacement before reuse can be mistaken for the old object, and perform copying under a transaction that excludes reclamation and relevant mutation. The current source does not yet prove such a transaction for the entire scene. Sampling a pointer twice, checking that a page is readable, or receiving a post-teardown event does not establish it.

### Reusable Metal ownership and its limits

The current backend already contains substantial machinery that a scene renderer should retain:

| Existing protection | Verified behavior | Limit for a new asynchronous scene |
| --- | --- | --- |
| Guest-access validation | `GuestMemory::Read` validates address ranges/page permissions using heap access epochs, then returns a live guest span. [Source](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resource_buffers.mm#L12). | This is an access check, not a lifetime lease or a coherent snapshot across independent ranges. |
| Buffer capture and immutable conversion | `CaptureBuffer` owns a byte vector and issues a new host generation when replacement is needed. Encoded commands retain immutable Metal buffers after cache eviction. [Capture](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resource_buffers.mm#L54), [retained conversion](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resource_buffers.mm#L109). | It captures from live guest memory when requested. A clean matching buffer can return after a rolling validation slice, not a full content comparison. Its host generation is not a proven guest allocation generation. |
| Texture preparation | `TexturePreparation::Prefetch` validates layouts and reserves staging budget, then copies the source bytes for all selected mip inputs on the serialized command owner before workers consume the job. [Source](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/texture_preparation.mm#L46). | Excellent worker-input ownership boundary, but the producer still needs a coherent source lifetime during those copies. It does not by itself own the upstream material/dictionary. |
| Dirty/release and cache eviction | Invalidation cancels pending preparation, marks dirty state, and handles virtual companions. Release removes named resources. Encoded command buffers retain evicted generations. [Source](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resources.mm#L293). | Cache accounting follows named ownership; staged jobs and in-flight generations also require bounded accounting in the scene pipeline. |
| GPU-produced images and aliases | Resource metadata tracks generations, content serials, subresource writes, and resolve identity. Resolve lookup matches placement and selects the produced version. [Resource metadata](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resources.h#L35), [resolve lookup](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resources.mm#L230). | Preserve producer/pass/subresource versions. A render output must not be reconstructed later from its stale guest placeholder or rebound solely by address. |
| Temporal history | Geometry history owns prior vertex/constant bytes, combines resource generations with provenance, and detects conflicting duplicate identities. [Source](../../glue/rexglue-sdk-main/src/graphics/gta4_native/temporal/geometry_history.h#L15). | Useful history storage and ambiguity handling; it does not make a scratch matrix pointer into a stable instance identity or pin a pose source. |

**Verified CPU-consumer constraint:** texture-lock hooks execute a native readback command before the guest lock proceeds. Metal readback materializes pending clears, verifies the requested subresource has defined contents, rejects logical targets that cannot fit their guest backing, performs a GPU copy, waits via `Flush(true)`, and writes the result in guest layout/endianness. A new scene queue must preserve this producer-to-CPU ordering within a frame. It cannot defer an earlier output past a guest CPU read just because the final scene is not yet published. [Texture-lock hooks](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L5380), [readback validation](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/readback.mm#L13), [wait and guest write](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/readback.mm#L120).

### What the fresh Skate source demonstrates, and what it does not

**Verified useful pattern:** Skate's palette code snapshots transient per-instance packed matrices into owned vectors, keeps owner/provenance information, and rotates current/previous banks around frame construction. Its `DrawItem` owns copied bone rows and a world matrix; retained draws explicitly require exact cached decodes and prohibit new guest-memory reads. These are relevant design precedents for transient pose capture and retaining immutable resource versions. Skate's offsets and matrix conventions must not be applied to GTA IV. [Palette contract](<../../Reference Projects/SK8-Engine-ios-fresh/src/native/skate3_native_palette.h#L5>), [pack snapshot](<../../Reference Projects/SK8-Engine-ios-fresh/src/native/skate3_native_palette.cpp#L225>), [bank rotation](<../../Reference Projects/SK8-Engine-ios-fresh/src/native/skate3_native_palette.cpp#L921>), [owned bones and retained-draw rule](<../../Reference Projects/SK8-Engine-ios-fresh/src/skate3_native_scene.h#L388>).

**Verified limit:** the fresh Skate `FrameScene` is not evidence that all scene dependencies have already become immutable host data. `DrawItem` retains guest VB/IB and texture addresses. `DecodeMesh` defaults to copying VB/IB from guest memory on the render thread, with comments explicitly acknowledging intervening streaming decommit; only supplied payload arguments avoid those reads. Dynamic jobs do provide owned payloads on one path. `ReadStableTexWords` uses repeated matching fetch-word reads, which is a validation heuristic rather than a synchronization protocol with the producer. [Guest references](<../../Reference Projects/SK8-Engine-ios-fresh/src/skate3_native_scene.h#L135>), [default late mesh read](<../../Reference Projects/SK8-Engine-ios-fresh/src/skate3_native_scene_gpu.cpp#L888>), [dynamic owned input](<../../Reference Projects/SK8-Engine-ios-fresh/src/skate3_native_scene_gpu.cpp#L5590>), [texture-word validation](<../../Reference Projects/SK8-Engine-ios-fresh/src/skate3_native_scene_gpu.cpp#L336>).

The guarded guest-copy layer can recover from certain memory faults, and the retained-draw path avoids dereferencing expired sources. Neither establishes coherence of a live source graph for GTA IV. **Proposed standard for this migration:** once a scene packet is published, decode/encode workers require no guest dereference for its geometry, pose, material, or asset-texture inputs. A guarded-copy failure must not become the normal source-ownership mechanism. [Guest-read guard contract](<../../Reference Projects/SK8-Engine-ios-fresh/src/native/skate3_native_guest_read.h#L31>), [retained cache enforcement](<../../Reference Projects/SK8-Engine-ios-fresh/src/skate3_native_scene_gpu.cpp#L9545>).

### Minimum resource contract and implementation prerequisites

The following is a **proposed contract**, derived from the failure boundaries above. It complements the pass and scene contracts elsewhere in this document; it does not describe a completed implementation.

| Owned record | Minimum information and ownership |
| --- | --- |
| Frame/view occurrence | Frame and command-arena generation, view/pass occurrence, copied camera/global constants, and a source event position that orders mutable writes, releases, resolves, and CPU readbacks. |
| Instance occurrence | Stable entity/owner generation where proven; separate draw occurrence and history identity; copied final world transform; visibility/LOD decisions and provenance. Scratch addresses may be diagnostic data, not sole identity. |
| Geometry version | Strong reference to immutable selected VB/IB bytes or an equivalent already-owned GPU version; complete active stream/declaration metadata; topology, index interpretation and ranges; source owner/allocation generation plus content version. Per-geometry remap ownership is required if palette resolution is deferred. |
| Pose version | The exact copied remapped rows used by the geometry occurrence, or a fully owned prepared pose plus owned remap with equivalent proven semantics. Include occurrence/view provenance and current/previous history distinction; do not assume all passes used the same pose. |
| Material version | Effective material/override and technique/pass selection, shader identities, copied evaluated parameter/constant bytes, sampler state, and strong texture-version references. A material-table pointer is not sufficient. |
| Asset texture version | Owned fetch/layout metadata and all required mip/layer payloads, or an already-owned immutable decoded image, coupled to source generation and content version. Share the same version across draws/frames while valid. |
| GPU-produced texture version | Explicit producer pass, image generation, content/subresource version and resolve/alias relationship. Consumption refers to that output version; it does not trigger a guest-memory reload. |
| Completion ownership | Strong references survive queued capture, decoding, encoding, and GPU completion. Budget staged source bytes, decoded CPU bytes, GPU cache bytes, and retained in-flight versions separately; apply bounded backpressure before allowing reuse. |

The staged prerequisites are:

1. **Prove a coherent capture transaction for the selected pilot.** Record model/owner retention, queue generation, and actual selected geometry/material/buffer relationships while the title is executing them. Establish source lifetime and mutation exclusion during each copy. Reject expanding to an unproved resource family merely because the same structs appear readable.
2. **Reuse existing decode and ownership machinery.** Feed copied input versions to current Metal buffer conversion, texture preparation, translated shaders, alias tracking, and history storage. Avoid inventing a second interpretation of guest formats while moving the capture boundary.
3. **Close generation and dirty-event coverage before persistent scene caching.** Cover the direct allocator-backed destruction paths and observed source writers, or constrain the pilot to sources with demonstrated ownership. A post-release generation update cannot protect a copy already racing reclamation.
4. **Publish only complete resource dependencies.** Dynamic buffers, stack palettes, transforms, parameters, and upload-pointer payloads must be owned before asynchronous use. Share immutable versions rather than copying every asset for every draw. Keep exact fallback execution available for unsupported occurrences; do not substitute a stale resource from the same address.
5. **Preserve synchronization and validate occurrences.** Maintain guest CPU readback barriers and output version ordering. Compare captured versus executed draws using the selected buffers, palette rows, transforms, material/pass choice, and resource versions; exercise streaming reuse, alternate buffers, nested locks, retained frames, and cancellation before removing the corresponding guest path. No new runtime tests or builds were performed as part of this research.

**Remaining unknowns:** the full prepared-pose producer/lifetime, complete alternate-buffer/deformation writer coverage, transitive resource protection supplied by each model/streaming category, all texture dictionary/backing-range ownership mappings, and a universal concurrency exclusion mechanism for a whole-frame guest traversal. These limit how far capture may move upstream. They do not prevent a bounded draw-time ownership pilot using the verified interfaces.
<!-- END AGENT:resource_lifetimes -->

## Existing capture infrastructure and migration constraints

<!-- BEGIN ROOT:infrastructure -->
### Metal currently consumes live guest state on the submitting thread

**Verified.** `Gta4MetalGraphicsSystem::SubmitTitleCommand` takes `renderer_mutex_` and calls `Renderer::Submit` immediately. Per-thread temporal-instance metadata is applied under the same lock as its draw. This serializes submission from multiple host threads; it does not mean every submission waits for the GPU. Inside draw encoding, Metal reads the current guest device state and, for a user-pointer draw, its guest vertex bytes. Consequently, moving only the small title-command structs onto a worker queue would change their meaning: the referenced state could be restored, overwritten, or freed before consumption. [Metal submission](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/graphics_system.mm#L104), [device-state read](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/draw.mm#L228), [user-pointer payload read](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/draw.mm#L410).

**Design implication.** Capture must finish while its guest inputs are valid. A later worker receives owned resource versions, copied dynamic data, and immutable state references. The current submission lock is a useful ordering reference, but replacing it requires preserving the order of dependent state changes and commands across producers.

### Cached command lists already separate construction from execution

**Verified.** The host hooks intercept list construction at `sub_828C01E0`, selector changes at `sub_828BF880`, finalization at `sub_828C0338`, execution at `sub_82A47E28`, and destruction at `CCommandBuffer_Destroy`. Captured commands own command bytes and a snapshot of fetch state, shader constants, boolean constants, and fixed state. The cache supports selector-filtered execution and flattening a nested list into another active capture. These are existing integration points, not proposed reverse-engineering targets. [Capture structures](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L423), [construction/finalization hooks](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L4974), [selector replay](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L4083), [execution/destruction hooks](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L5027).

The execution path deliberately patches the current lighting context and assigns a new draw occurrence. `ScopedReplayDrawState` temporarily installs the captured bytes in guest device memory, submits the draw, and restores the previous bytes and appropriate dirty state. Replayed user-pointer vertices are placed in a temporary guest allocation and freed after submission returns. Capturing at list construction alone therefore misses execution-specific state; capturing asynchronously after submission can observe the restored state or expired payload. [Execution-state patching](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L3894), [temporary UP allocation](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L3930), [applied snapshot and allocation release](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L4029), [snapshot restoration](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L526).

**Design implication.** The first correctness reference should capture effective draws at actual submission, while replay state is installed. Separately attach the high-level owner, model, geometry, material, view, and list provenance gathered in surrounding hooks. Once that reference matches the current renderer, move capture earlier where the same resolved inputs can be obtained without executing redundant guest rendering work.

The original guest list-execution function is present in generated code, and MCP metadata confirms its caller `sub_828C0488` and selector-tree callee `sub_82A46EA8`. The current native replacement still updates resource-fence bookkeeping, invokes selector-tree bookkeeping, and preserves pending CPU dirty work. Suppressing original GPU execution does **not** justify suppressing those CPU semantics. [Generated `sub_82A47E28`](../../glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.81.cpp#L21796), [native execution bookkeeping](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L5033). MCP `hookStatus` pointed to an older host file in this query; the checked-in hook above establishes the current implementation.

### Execution provenance exists, but Metal drops part of it

**Verified.** `ScopedExecutedList` decodes the executing retail list, gives the execution a scope ID, and stores it in thread-local context. `Submit` wraps the final command with that provenance, including commands emitted by cached replay. This machinery is enabled by temporal inputs, `REX_GTA4_GPU_PASS_MARKERS=1`, or native profiling. It is not unconditionally active. [Scope and enable policy](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_gpu_pass_context.h#L26), [final submission envelope](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_gpu_pass_context.h#L49).

Metal's `Unwrap` validates and removes the GPU-pass envelope but keeps its `GpuPassOrigin` only in a local variable. The Vulkan native implementation instead copies that origin into the owned command. Thus Metal currently loses useful exact-list provenance at this boundary even though the producer can provide it. The existing temporal path can consume provenance earlier; this finding concerns retaining the complete origin in the renderer. [Metal envelope handling](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/graphics_system.mm#L23), [Vulkan origin retention](../../glue/rexglue-sdk-main/src/graphics/gta4_native/graphics_system.cpp#L3413), [assignment to the owned command](../../glue/rexglue-sdk-main/src/graphics/gta4_native/graphics_system.cpp#L3476).

**Design implication.** Promote validated execution provenance into the scene-capture contract and enable it as part of that feature. Retain unresolved/conflicting attribution explicitly. A material hash, current builder-side phase marker, or viewport pointer must not silently substitute for proven execution identity. Cached lists explicitly exclude `kRenderPhaseMarker` from their captured command types, reinforcing the need to distinguish building a list from executing it. [Cached command classification](../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_native_hooks.cpp#L3216).

### The Vulkan native path already contains reusable ownership patterns

**Verified.** `Gta4NativeGraphicsSystem` makes capture and queue insertion one producer transaction so a partial state delta cannot overtake the bootstrap snapshot it depends on. It captures user-pointer bytes, vertex/index resources, texture fetches and resources, and complete or incremental constant data before worker execution. [Capture transaction](../../glue/rexglue-sdk-main/src/graphics/gta4_native/graphics_system.cpp#L3444), [constant capture](../../glue/rexglue-sdk-main/src/graphics/gta4_native/graphics_system.cpp#L4311), [geometry payload capture](../../glue/rexglue-sdk-main/src/graphics/gta4_native/graphics_system.cpp#L4390), [texture capture](../../glue/rexglue-sdk-main/src/graphics/gta4_native/graphics_system.cpp#L4422).

Its data model distinguishes immutable device storage, versioned constants, owned buffer payloads, and texture origins such as guest snapshots, resolve outputs, host replacements, and packed-depth aliases. Commands reference those resources and also identify their resolve destination, presentation source, and depth-handoff source. This is a stronger starting point for a renderer-independent ownership contract than the title-command ABI alone. [Resource and state types](../../glue/rexglue-sdk-main/src/graphics/gta4_native/graphics_system.h#L295), [owned command dependencies](../../glue/rexglue-sdk-main/src/graphics/gta4_native/graphics_system.h#L403).

**Boundary of the finding.** These structures do not establish that all source invalidation is complete; the resource-lifetime contribution identifies remaining risks. `NativeCommand` also contains Vulkan-specific realization state. Extract the ownership concepts and tested state-version rules rather than importing the entire backend structure into Metal. Share unchanged resource/state generations across draws; avoid turning every draw into a full copy of every resource and constant block.

### Readbacks and guest-visible results remain ordered operations

**Verified.** Metal's texture-lock readback materializes pending clears, verifies the requested host-produced subresource, validates the guest destination, encodes a copy, calls `Flush(true)`, and then writes the result into guest texture storage. It rejects reading a logical render target into an incompatible small placeholder. This is a real CPU consumer of GPU output, not a hardware-only acknowledgement that can be stubbed. [Readback preparation](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/readback.mm#L13), [submission and guest writeback](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/readback.mm#L119).

**Design implication.** The scene renderer needs an ordered operation stream around its reorderable draw regions. A texture lock must wait for its actual producing work and return the promised guest bytes before guest execution continues. Resolve destinations, depth aliases, presentation sources, and offscreen consumers need explicit resource versions and dependencies. They cannot be reconstructed merely by rendering all visible objects once at the end of the frame.
<!-- END ROOT:infrastructure -->

## Unified scene contract and migration sequence

<!-- BEGIN ROOT:synthesis -->
### Target architecture

**Proposed design, derived from the findings above.** Retain guest simulation, animation, visibility/LOD decisions, and CPU-visible rendering semantics. Capture their resolved output into owned scene records. Give the host renderer control over supported draw regions and, later, their pass scheduling. Keep the current Metal shader, resource, target, readback, and presentation machinery as the initial execution layer.

```mermaid
flowchart TD
    G[Guest simulation, animation, visibility and LOD] --> Q[Scene arrays and command-list producers]
    Q --> E[Actual list and DC execution]
    E --> H[Owner, view, model, material and pose context]
    E --> R[Effective draw state including cached replay]
    H --> C[Capture and validate owned scene packets]
    R --> C
    C --> O[Ordered segments and versioned resource dependencies]
    O --> S[Supported scene segments]
    O --> F[Ordered compatibility operations]
    S --> M[Existing Metal shaders, resources and encoders]
    F --> M
    M --> P[Presentation or synchronous guest-visible result]
```

The first implementation captures late enough to observe authoritative effective state. The performance-oriented implementation then moves selected capture earlier, after proving an equivalent semantic contract. These are successive stages of one migration: the late capture is the correctness reference that makes earlier suppression reviewable.

### A shared scene contract

The names below describe proposed concepts, not structures that already exist in the tree.

| Record | Required information | Ownership and identity rule |
| --- | --- | --- |
| `SceneEpoch` | Producer/list generation, contributing tasks, segment sequence, completion/seal state | Must outlive every published record; seal follows a proved producer handoff/completion rule |
| `SceneView` (view occurrence) | Copied camera/projection data, viewport/scissor, output extent, view role, list provenance, temporal epoch | Pointer equality alone cannot identify a view; nested/offscreen views remain distinct |
| `SceneInstance` | Copied world transform, model/drawable identity, producer owner when available, execution occurrence | A stack matrix pointer is not a persistent entity ID; temporal-history identity is optional until a durable owner generation is proved |
| `GeometryVersion` | Owned vertex/index payloads or strong references to already-owned immutable host versions, stream/declaration information, topology and draw ranges, conversion variant | Guest handles identify lookup locations; resource generations identify the actual bytes |
| `PoseVersion` | Resolved per-geometry matrix palette and any additional deformation inputs actually consumed | Copy transient palette bytes while valid; share only when the same content/version is proved |
| `MaterialPassVersion` | Effective technique/pass, shader identities, constant versions, textures/samplers, fixed state and material-specific inputs | Capture the chosen pass after selection; a material ID or diffuse texture alone is insufficient |
| `TextureVersion` | Complete fetch/format interpretation, resource generation, mip/layer identity, payload or host-produced resource reference | Identical fetch words do not prove unchanged payload; guest texture sources and GPU outputs require different ownership rules |
| `AttachmentUse` | Color/depth/stencil target identity, subresource, write version, defined contents and consumer relationships | Aliasing, resolve output and packed-depth dependencies remain explicit |
| `ScenePacket` | References to the records above, draw range, view/segment order, source execution provenance, replacement eligibility | Immutable after publication; each original occurrence has one execution owner |
| `OrderedOperation` | Clear, resolve, target transition, unsupported draw, readback, presentation and required guest acknowledgement | Preserve order at dependency boundaries; do not sort these as ordinary opaque geometry |

This separates identities that the existing code can otherwise conflate: resource lifetime, model/instance ownership, a particular draw execution, temporary pose content, command-arena generation, and temporal history. No one guest address is a substitute for all of them.

**Required invariants:**

- A render worker does not dereference guest geometry, pose, material, or asset-texture memory from an already-published packet. Use owned bytes or references to immutable host versions. A future zero-copy guest pin would require a separate proof and an explicit contract extension; it is not an assumption of this migration.
- Capture copies the effective state before replay restoration, temporary allocations, and stack palettes expire. Dynamic state is copied at its valid boundary; stable resources are shared by version.
- State-delta publication preserves its predecessor order. Multi-producer capture must not enqueue a dependent delta before the version that initializes it.
- A segment cannot be sealed while a contributing producer may append to it. A frame-level label or `Present` observation is not sufficient proof by itself.
- Unsupported work remains in the same ordering domain as supported work. Resolve/readback boundaries and resource consumers close reorderable regions.
- Replacement is exclusive: every eligible original occurrence is either executed through the old path or through its scene packet, never both. Validation precedes suppression.
- Eviction removes cache ownership; actual payload/GPU retirement follows outstanding packet references and GPU completion. Budget pressure cannot invalidate an in-flight generation.

### Migration stages and acceptance conditions

| Stage | Concrete change | Required exit condition |
| --- | --- | --- |
| Establish a baseline | Record a reproducible GTA IV workload and costs by CPU capture, encoding, GPU passes, synchronization, and memory | The dominant costs are measured independently of display/generated-frame cadence |
| Add execution context | Retain validated `GpuPassOrigin` in Metal; join high-level model/geometry/material context to actual draw submission | Candidate draws have explainable provenance; unknown/conflicting attribution remains visible |
| Build an owned reference capture | Capture a bounded set of main-view G-buffer candidates at effective submission, including replay state, geometry, resources and palette | Offline packet inspection and runtime comparison reproduce the state the current draw actually consumes |
| Replay an isolated segment | Execute captured packets through existing Metal shaders and target interfaces; use a separate comparison target where needed during validation | Intermediate outputs and ordered side effects match; capture/queue memory stays bounded |
| Take exclusive ownership of the pilot | Suppress only the validated draw occurrences and execute the corresponding scene segment exactly once | Parity survives streaming, cached replay, repeated views, and unsupported-path transitions |
| Remove redundant guest rendering work | Move capture to proved model/material boundaries; cache immutable material/geometry work and bypass equivalent guest draw/state traversal | Measured CPU savings exceed capture costs while preserving all CPU-visible side effects |
| Expand graph ownership | Replace selected pass families and optimize their dependencies, scheduling, and attachments | Each family has verified inputs/outputs, fallback behavior, visual parity, and measured benefit |

The proposed first pilot is **a verified subset of executed main-view opaque G-buffer geometry**. Preserve the existing translated shader pair, effective constants and textures, target formats, depth/stencil behavior, and resolve destinations. Start with an allowlist supported by actual state and material inspection. The label “G-buffer” alone does not establish that every draw is opaque or reorderable; alpha-tested surfaces, decals, special materials, and auxiliary views need their own evidence.

For partial replacement, close or flush a supported segment before an unsupported draw or a dependent operation. Do not continue issuing the old path while postponing all selected scene draws until frame end: that would change depth, blending, resolve contents, and later consumers. If a candidate cannot be fully validated before suppression, preserve its original ordered execution. If execution has already committed a replacement segment, a fallback must not replay the same original occurrences again.

### Where the work belongs

| Existing area | Proposed responsibility |
| --- | --- |
| `gta4_transition_hooks.cpp` and `gta4_gpu_pass_context.h` | Attach actual list/task execution provenance and verified epoch/segment boundaries |
| `gta4_native_hooks.cpp` model, material and cached-list hooks | Join semantic identities to effective draw capture; preserve list selectors, execution context and CPU bookkeeping |
| Geometry/skinning guest boundary identified in the resource section | Copy resolved transient palette and geometry-dependent inputs before they expire |
| `gta4_native` ownership/state-version structures | Extract backend-independent immutable resource and constant-state contracts, with invalidation coverage audited separately |
| `gta4_metal/graphics_system.mm` | Retain provenance; admit owned records and enforce capture/publication ordering |
| `gta4_metal/draw.mm` and resource preparation | Consume explicit versions instead of late mutable guest reads for migrated packets; retain translated shaders and conversions |
| Metal target/resolve/readback/presentation code | Enforce resource dependencies and guest-visible results across migrated and compatibility segments |

These are responsibilities rather than a proposed wholesale file move. The source links and exact function boundaries are documented in the preceding investigations.

### What should become faster, and what must be measured

The architectural advantage comes from **owning the work before low-level state emission**. That can avoid repeatedly interpreting material state, traversing the same rendering structures, rebuilding equivalent bindings, executing unnecessary passes, and switching attachments where dependencies permit grouping. Keeping Metal does not prevent any of those changes. Replacing Metal with Skate's Vulkan/D3D12 execution code is not required for scene-level ownership.

The initial capture/replay stages can cost more CPU and memory because they add copying and records while still running guest rendering preparation. They are a correctness bridge. A claimed performance win requires a later stage to remove enough old work, or enough GPU work, to exceed that cost. Even then, gameplay/physics CPU time, necessary GPU shading, readbacks, and presentation limits remain separate constraints.

Memory efficiency likewise needs explicit ownership and budgeting. Share immutable geometry, textures and material versions; bound queued segments and retained generations; count both CPU snapshots and GPU allocations; retire resources after their last consumer. Copying Skate's cache limits does not establish a suitable GTA IV budget. Nor should a device that already supports BC textures expand them merely to imitate an iOS fallback. The [source comparison](../reviews/2026-09-23-skate3-native-renderer-comparison.md) explains that platform-specific distinction; the resource investigation above also identifies where Skate still reads guest memory and therefore is not a complete ownership model to copy unchanged.
<!-- END ROOT:synthesis -->

## Unresolved questions and validation gates

<!-- BEGIN ROOT:validation -->
### Correctness gates before suppressing guest rendering

These are proposed acceptance criteria, not tests performed during this research.

| Gate | Evidence required to pass |
| --- | --- |
| Execution attribution | Each candidate draw belongs to a validated list execution and view; unresolved or conflicting origins are counted and excluded from replacement |
| Capture equivalence | The candidate packet matches effective geometry ranges, declaration, shaders, constants, texture/sampler state, fixed state, attachments, world transform, and resolved skin palette at current submission |
| Cached replay equivalence | Selector-filtered lists, repeated execution under different lights/views, nested capture, restored constants, and temporary UP payloads remain correct |
| Resource lifetime | The producer copies coherent input versions while lifetime/mutation protection holds; streaming unload/reload and address reuse cannot change published owned bytes or immutable host versions |
| Publication ordering | All contributing producers are accounted for before sealing a segment; late work cannot enter a published segment, and readbacks wait for their precise dependencies |
| Guest semantics | CPU-side state updates, selector/fence bookkeeping, texture-lock results, and frame acknowledgements still occur when original draw emission is suppressed |
| Visual parity | Compare intermediate G-buffer/depth outputs before post-processing as well as final frames; exercise alpha-tested surfaces, vehicles, peds, interiors, reflections, water, phone/UI, weather, and streaming transitions |
| Bounded failure | Unsupported materials, views, or lifetimes use a defined ordered fallback without drawing the same occurrence twice or using a partially captured scene |

### Measure the benefit on GTA IV under the same workload

Use the same save, route, camera, resolution, antialiasing, graphics overrides, frame limiter, and thermal/power conditions for the current path and each migration stage. Record real guest-frame cadence and GPU completions separately from presentation cadence. This distinction matters because the current presentation path can publish paired real/generated frames and adjust its presentation rate accordingly. [Paired presentation metadata](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/present.mm#L90).

| Cost domain | Measure | Decision it informs |
| --- | --- | --- |
| Guest CPU | Time in scene traversal, DC construction/execution, material selection, and graphics-state preparation | Whether moving capture earlier removes meaningful CPU work |
| Host capture | Snapshot time, copied bytes, resource-version reuse, allocation counts, producer-lock wait | Whether ownership/capture overhead is controlled |
| Host encoding | Metal encoding time, draw count, pipeline/binding changes, render-encoder boundaries | Whether scene grouping reduces host work |
| GPU | Pass timings, attachment traffic, resolves/copies, overdraw, total completion time | Whether pass changes remove GPU work rather than only reshuffle it |
| Synchronization | Frame-ring waits, producer backpressure, explicit readbacks, presentation waits | Whether pacing or a dependency blocks throughput |
| Memory | Resident footprint, guest backing, retained CPU snapshots, Metal allocations, upload staging, queued-frame retention and peak generations | Whether the new representation increases peak memory while reducing encoding cost |
| Frame behavior | Real frame-time distribution, streaming spikes, repeatability after warm-up | Whether improvements survive actual gameplay and resource churn |

Existing facilities support parts of this audit: Metal can capture a GPU trace and log bounded profiling windows; scope records describe actual render encoders, and resolve records associate writes with first observed reads. Those read records indicate binding readiness, not proof that every texel was sampled. [Capture/profile setup](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/renderer.mm#L127), [scope/resolve record semantics](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/profile_records.h#L8).

Do not classify all current rendering as synchronous GPU execution. Normal `Flush(false)` commits work without waiting; explicit waits occur on paths such as readback or exhausted frame-ring slots. Profile those categories independently. [Flush behavior](../../glue/rexglue-sdk-main/src/graphics/gta4_metal/renderer.mm#L174), [frame-ring acquisition and commit](../../glue/rexglue-sdk-main/src/ui/metal/frame_ring.mm#L40).

### Questions that this source audit cannot close by itself

- Which rendering stages dominate the reported M1 Pro frame time under a reproducible gameplay workload?
- Which candidate scene/material families are frequent enough to justify the first replacement, and what is their actual fallback rate?
- Does every resource owner have an observable allocation/reuse boundary, including buffers whose wrapper destructor does not release the underlying D3D object?
- What runtime completion rule proves a candidate scene segment is closed across every participating producer and nested/offscreen view?
- Which attachment writes are unconsumed, which are consumed only by replaceable passes, and which have guest-visible consumers?
- What peak memory does immutable capture require after including old GPU generations, upload staging, streaming overlap, and backpressure?
- Which non-main-view and transparent paths need bespoke capture before any broader traversal can be bypassed?

These are implementation and runtime-validation gates. They must remain explicit; neither metadata labels nor Skate 3's reported frame rate answers them.
<!-- END ROOT:validation -->
