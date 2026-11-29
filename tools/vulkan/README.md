# Vulkan temporal shader variants

`temporal_shader_variants.py` builds an **additive** offline archive. It reads the
complete current stock cache and override manifest. It never replaces
`LibertyRecompLib/shader/shader_cache.cpp`, regenerates PPC code, or removes a
shader because it fails compilation. Publication requires every expected stock,
override, early, and late entry to pass validation. A stock-cache change during
generation rejects publication.

Read the repository LibertyRecomp and build/run skills before building. The
missing-shader capture workflow remains authoritative when adding original
shaders to the stock inventory. This generator recovers the embedded source of
the already verified inventory through `tools/metal/shader_archive.py`; its
source-only mode does not invoke the Metal compiler.

Use the DXC executable **and shared-library directory selected by the native
renderer CMake configuration**. On this Apple Silicon checkout the executable is
bundled, but CMake selects `/usr/local/lib/libdxcompiler.dylib`. The bundled DXC
1.8 library crashes in SPIR-V legalization on the original, unmodified Bink pixel
shader. The selected host library compiles it without changing its behavior.

```sh
python3 tools/vulkan/temporal_shader_variants.py \
  --work out/vulkan-temporal/work \
  --output out/vulkan-temporal/temporal.bin \
  --dxc tools/XenosRecomp/thirdparty/dxc-bin/bin/arm64/dxc-macos \
  --dxc-library-path /usr/local/lib \
  --spirv-val /opt/homebrew/bin/spirv-val \
  --glslang /usr/local/bin/glslangValidator \
  --zstd-library /opt/homebrew/lib/libzstd.dylib
```

Other hosts should pass their corresponding CMake-selected tools. No runtime
compiler is used. Vendor-enabled macOS apps package the resulting archive in
`Contents/Resources/shaders/vulkan-temporal.bin`; other platforms use
`shaders/vulkan-temporal.bin` beside the executable. The explicit
`liberty_vulkan_temporal_archive` CMake target is available for offline validation
without an enabled vendor SDK. The JSON sidecar records complete identities and hashes,
including the actual DXC shared library, source inventory, and generator.

## Shader contract

`gta4_native/temporal/shader_contract.h` is the host ABI. The push block is exactly
48 bytes, consisting of unsigned 64-bit GPU addresses:

| Offset | Address |
| --- | --- |
| 0 | Current vertex constants |
| 8 | Current pixel constants |
| 16 | Current shared constants |
| 24 | Previous vertex constants |
| 32 | Previous shared constants |
| 40 | Temporal draw parameters |

The original vertex body executes with the current constants and then with the
immutable previous vertex/shared banks. This includes the original bone and
object transforms. Varyings 18 and 19 carry the unjittered current/previous clip
positions; original varying locations remain fixed. Jitter changes rasterization
only. The fragment wrapper preserves material calculations, discard, and early
versus late testing. It emits current-to-previous pixel motion at attachment 4,
reactivity at 5, and expected previous device depth at 6. Unknown correspondence
writes a negative previous-depth sentinel. Hash zero, stock pixel, early selects
the depth-only fragment producer.

The renderer must retain the original native color and alpha-to-coverage patching
for guest outputs, while leaving attachments 4–6 untouched. It must provide real
resource/instance history and reject unsupported deformation inputs. Having a
compiled variant alone does not establish valid scene motion.

DXC documents invocation-private static globals and its push-constant/interface
attributes in its [SPIR-V mapping manual](https://github.com/microsoft/DirectXShaderCompiler/blob/main/docs/SPIR-V.rst).
The generator reflects every emitted push-member type and byte offset, exported
entry/stage, and temporal interface, and runs `spirv-val` before publication.
`shader_archive_test.cpp` checks malformed ranges, flags, identities, truncation,
and preservation of a previous archive after a rejected replacement.

## Verification recorded during implementation

The original stock inventory has 1,356 shaders and remains byte-identical at
SHA-256 `a84017cf07263f14784cc7a03befdbd3993959bbd3390b33cf6372653f37eb79`.
The complete additive archive has 2,699 modules: the stock inventory with 706
late variants, 320 overrides with 316 late variants, and the depth-only producer.
All pass SPIR-V and ABI checks. The actual archive passed the runtime parser's
64-check suite. This is offline/module validation; runtime GPU and gameplay
verification must also cover the renderer's producers, resource transitions,
and provider dispatch.
