# Linux port of the Graine (macOS) consumer

Goal: build and run the actively developed consumer in
`glue/rexglue-sdk-main/gta4-recomp` on Linux x86-64, instead of the legacy
`LibertyRecomp/` host that the Linux and Windows presets build today.

Status legend: **done**, **in progress**, **todo**.

## Background

- The `linux-*` presets build the legacy host (`LibertyRecomp/` +
  `LibertyRecompLib/`). It was not migrated when the vendored SDK was replaced
  (a1d3a84d, 2026-07-18) and no longer compiles: its `main.cpp` drives
  `rex::Runtime` through APIs that were removed, and its renderer
  (`gpu/video.cpp`, Plume) has been mostly frozen since September 2026.
- The macOS consumer (`gta4-recomp/src`) is almost entirely portable C++: only
  three Objective-C++ files (~510 lines: Game Center, user music, microphone
  permission). Its default renderer off macOS is already `gta4-native`
  (`gta4_renderer_policy.h`), a Vulkan renderer that macOS runs through
  MoltenVK.
- Metal-only (`src/graphics/gta4_metal`, built only on Apple): the native scene
  renderer, sun lighting and shadows, GTAO and contact shadows, TAA, MetalFX.
  These are not expected on Linux.
- The `repository-checks.yml` desktop workflow has never passed (14 failures,
  1 cancellation), so the Linux build has no CI baseline.

## 0. Shared build-system fixes

| # | Step | Where | Status |
|---|---|---|---|
| 0.1 | glslang calls `find_package(PythonInterp)`. vcpkg's `find_package` macro carries the top-level CMP0148=NEW policy, so CMake 4.x hides the legacy module. Add a FindPython3-based shim. | `glue/rexglue-sdk-main/cmake/compat/FindPythonInterp.cmake`, loaded before `add_subdirectory(glslang)` in `glue/rexglue-sdk-main/thirdparty/CMakeLists.txt` | done |
| 0.2 | snappy uses `_mm256_*` under `#if defined(__AVX__)` without including `<immintrin.h>`; `-march=sandybridge` defines `__AVX__`. Force-include the header for snappy on x86-64. | `glue/rexglue-sdk-main/thirdparty/CMakeLists.txt` (snappy block) | done |
| 0.3 | The bundled DXC 1.8 (`tools/XenosRecomp/thirdparty/dxc-bin/bin/x64/dxc-linux`) segfaults compiling `LibertyRecompLib/shader_overrides/bink/ps_bink.hlsl`, the same crash the macOS branch works around. Prefer a host DXC (1.10, `directx-shader-compiler`) on Linux and fall back to the bundled one. | `glue/rexglue-sdk-main/src/graphics/CMakeLists.txt` (Linux DXC branch) | done: CMake prefers a host `dxc` (verified with DXC 1.10 from `directx-shader-compiler`) and warns when only the bundled one is found |
| 0.4 | `toolchains/linux-clang.cmake` sets `CMAKE_SYSTEM_PROCESSOR` only when `VCPKG_TARGET_ARCHITECTURE` is known, which is not the case for the top-level configure. It ends up empty, so the SDK compiles with `-mcmodel=small` although Linux x86-64 needs `-mcmodel=large` for the recompiled image (`glue/rexglue-sdk-main/CMakeLists.txt:117`). Derive the architecture from `VCPKG_TARGET_TRIPLET`, then from the host (approach from upstream PR #11), so the `linux-arm64-*` presets also target aarch64 on an x86-64 host. | `toolchains/linux-clang.cmake` | done: `CMAKE_SYSTEM_PROCESSOR=x86_64`, not cross-compiling, all compile lines use `-mcmodel=large` (needs a fresh configure). With the `arm64-linux` triplet the toolchain picks aarch64 |

Done when: `rexgpu-gta4-native` and `rexgpu-xenos` build on Linux, and compile
lines show `-mcmodel=large`.

Result: both plugins, `librexruntime.so` and `libTracyClient.so` build into
`glue/rexglue-sdk-main/out/linux-amd64/` (previously `out/linux-/`, because the
processor was empty).

## 1. Route Linux desktop builds to the Graine consumer (done)

1. In the top-level `CMakeLists.txt` (lines 27-32), generalize
   `LIBERTY_RECOMP_GRAINE_MAC` into a consumer switch that is ON for Apple
   desktop and Linux desktop. Add an option to keep building the legacy host.
2. Keep `cmake/CheckMacOSToolchain.cmake` Apple-only. Make the
   `FMT_USE_CONSTEVAL` definition, the vcpkg check and the early `return()`
   follow the new switch.
3. Keep the `linux-*` presets and the vcpkg toolchain; vcpkg already supplies
   curl, OpenSSL and zlib.

Done when: `cmake --preset linux-release` configures only `glue/`.

Result: the top-level `CMakeLists.txt` now sets `LIBERTY_RECOMP_GRAINE_CONSUMER`
for macOS and Linux desktop builds (`LIBERTY_RECOMP_GRAINE_MAC` remains for the
macOS toolchain check only). `-DLIBERTY_RECOMP_LEGACY_HOST=ON` restores the
legacy host on Linux (not yet exercised). A fresh `linux-release` configure
contains only SDK targets; `gta4-recomp` still defines no executable on Linux
until step 2.

## 2. Linux executable target (done)

`gta4-recomp/CMakeLists.txt` defines the executable only inside
`if(APPLE AND LIBERTY_RECOMP_TARGET_PLATFORM STREQUAL "desktop")`. Extend the
condition to Linux desktop and split the block:

- Shared: all `src/*.cpp` sources, the four generated `gta4_scene_*.inc`
  steps, include directories, compile definitions, the `-O0` override for
  `generated/gta4_register.cpp`, the link libraries (`rex::runtime`, xxHash,
  CURL, OpenSSL Crypto, SDL3, utf8cpp, zlib), and
  `liberty_stage_vulkan_temporal_archive` (it already copies to
  `<exe>/shaders/` for non-bundle targets).
- Rust `scene_view` object: use `--target x86_64-unknown-linux-gnu` instead of
  `${arch}-apple-darwin`, drop `MACOSX_DEPLOYMENT_TARGET`, and keep `lipo`
  Apple-only.
- Apple-only: entitlements, `.icns`, every `MACOSX_PACKAGE_LOCATION` and
  `MACOSX_BUNDLE*` property, the `.mm` sources and `-fobjc-arc`, the
  AVFoundation and GameKit frameworks, `MetalShaderArchive`, the Metal pass
  library, MoltenVK staging, `BundleMacOSRuntime.cmake`, `codesign` and
  `verify_macos_bundle.py`.
- Renderer plugins on Linux:
  `rexglue_configure_target(LibertyRecomp GPU_PLUGINS xenos gta4-native)`.
- Output: `${CMAKE_BINARY_DIR}/LibertyRecomp/`, with no spaces in the file
  name. The rpath is already `$ORIGIN`.
- `GTA4_RECOMP_ASSET_XEX` must stay defined: `gta4_app.h:27` checks only that
  it is defined.

Done when: the target links, and the binary, `librexruntime.so` and both
`librexgpu-*.so` plugins sit in one directory.

Result: `gta4-recomp/CMakeLists.txt` builds `LibertyRecomp` on Linux (macOS
bundle steps unchanged, now under `if(APPLE)`). Everything compiles, including
all 84 generated files with `-mcmodel=large`; the link fails only on the 12
symbols of the three Objective-C++ features (step 3). Fixes this step needed
beyond the plan:

- `gta4_native_hooks.cpp` blocked the render thread with Darwin's
  `os_sync_wait_on_address`. It now goes through `WaitOnWord`/`WakeAllOnWord`,
  which use `os_sync` on macOS (same calls as before) and shared `futex` on
  Linux.
- `gta4_scene_level1.inc` logged thread CPU time with Darwin's
  `clock_gettime_nsec_np`; it now uses POSIX `clock_gettime`.
- `rexglue_configure_target` (`glue/rexglue-sdk-main/cmake/rexglue_helpers.cmake`)
  copied `librexruntime` and `libTracyClient` next to the host only on Apple.
  It now does so on all Unix platforms, because the host's RPATH is `$ORIGIN`.

## 3. Linux versions of the three Objective-C++ features (v1 done)

| Feature | Interface | Linux v1 | Later |
|---|---|---|---|
| Game Center achievements | `achievement_bridge_gc.h` (`Initialize`, `SubmitAchievement`; called only from `gta4_app.cpp`) | no-op stub | none needed |
| Microphone permission | `network/gta4_microphone_permission.h` | return `kAuthorized`, call `completion()` immediately | none needed |
| User music player | `input/user_music_player.h` (pimpl; used by `gta4_app.cpp:803-808` and `gta4_input_hooks.cpp`) | stub with `HasTracks() == false` | SDL3 audio with the bundled FFmpeg (`.mp3`, `.flac`, `.wav`, `.m4a`, `.aac`, `.aiff`) |

CMake selects the `.mm` file on Apple and the `.cpp` file elsewhere.

Result: `src/achievement_bridge_none.cpp`,
`src/network/gta4_microphone_permission_none.cpp` and
`src/input/user_music_player_none.cpp` are built on Linux. `LibertyRecomp`
links, and `out/build/linux-release/LibertyRecomp/` contains the executable
(RUNPATH `$ORIGIN`), `librexruntime.so`, `libTracyClient.so` and both GPU
plugins; `ldd` resolves every dependency. `shaders/vulkan-temporal.bin` is
staged only when FSR 3 or DLSS is enabled, which matches macOS.

## 4. Resource layout without an app bundle (done)

1. Five call sites build `GetExecutableFolder().parent_path() / "Resources"`:
   `gta4_app.cpp:1106`, `gta4_font_selection_trace.cpp:147`,
   `install/gta4_installer.cpp:418`, `rpf_button_prompts.cpp:460` and `:478`.
   Replace them with one helper (for example `gta4::BundledResourceRoot()`)
   that returns `<exe>/../Resources` on macOS and `<exe>/resources` elsewhere,
   matching the renderer's Linux layout (`<exe>/shaders/`).
2. Copy these into `<exe>/resources/` after each build: button prompts (9
   variants from `LibertyRecompLib/private/button_prompts`), font atlases
   (including `tlad/` and `tbogt/`), `res/touch_icons/*.png` and
   `LibertyRecompLib/aes_key.bin`. The installer refuses to run without the
   key.

Done when: button prompts and fonts load and the installer finds the key.

Result: `src/gta4_resource_paths.h` provides `gta4::BundledResourceRoot()`
(`<exe>/../Resources` on Apple, unchanged; `<exe>/resources` elsewhere), used
by all five call sites. On Linux a POST_BUILD step copies the same 77 files the
macOS bundle carries, placing each by its `MACOSX_PACKAGE_LOCATION`: 9 button
prompt variants, the font atlases with `tlad/` and `tbogt/`, 55 touch icons and
`aes_key.bin`. The installer and button prompts also fall back to the source
tree (`GTA4_RPF_AES_KEY_SOURCE`, `GTA4_BUTTON_PROMPT_ASSET_ROOT`); the font
atlases and touch icons have no fallback.

## 5. Renderer bring-up

- Already handled in the code: the non-Mac default is `gta4-native`; the
  frontend hides the Metal, MetalFX and TAA choices
  (`gta4_frontend_hooks.cpp:239-353`); startup falls back when the Metal
  backend is absent (`gta4_app.cpp:686-728`).
- The Apple-only code in `gta4_native` has non-Mac paths. The process memory
  snapshot (`graphics_system.cpp:953`) returns zeros off macOS; a
  `/proc/self/status` version can be added for the profiling overlay.
- Keep `--gpu_plugin=xenos` as the fallback renderer.
- Expected on Linux: FSR1, SMAA, sun shafts, MSAA and SSAA. FSR 3 only with
  `REXGLUE_ENABLE_FIDELITYFX=ON` (OFF by default); DLSS and XeSS only with
  their SDKs.

## 6. First-run milestones (done)

1. The window opens and the setup dialog appears. The data root is
   `$XDG_DATA_HOME/LibertyRecomp`, falling back to
   `~/.local/share/LibertyRecomp` (`src/core/filesystem_posix.cpp`).
2. The base game installs from an extracted folder or ISO, with the TU8
   package matching the disc's media ID.
3. The game boots to the main menu with `--gpu_plugin=xenos`.
4. The game boots to the main menu with `gta4-native`, the least-tested pair
   (on macOS it runs through MoltenVK and is not the default).
5. In game: loading, audio, SDL3 controller input and saves.

Result (2026-12-23, CachyOS, KDE Wayland, `--gpu_plugin=xenos`): milestones 1,
2, 3 and 5 pass. The setup dialog opened, and the base game (extracted folder)
plus the TU8 package installed 6.7 GB into `~/.local/share/LibertyRecomp`. That
also checks the step 4 resources at run time: the AES key and the button
prompts. The game reached the main menu and in-game play, with working audio
and input. No code changes were needed. Notes:

- The title update must be chosen with **Select File** on the STFS package
  (`TU_1A581VI_000000K000000.0000000000205`). **Select Folder** treats the
  folder as extracted files and fails with "The title update must contain
  exactly one default.xexp." The macOS app behaves the same way.
- Release builds log nothing unless started with `--diagnostics` (optionally
  `--diagnostics_categories=...`). `--log_file` alone has no effect.
- Some separator characters in the setup dialog's detection line render as
  `?`: a glyph is missing from the dialog font. This is cosmetic.

Milestone 4 (`--gpu_plugin=gta4-native`, RADV) first showed some lights in blue.
On a portability device (MoltenVK) the renderer builds ordinary texture views
with identity swizzles. On desktop Vulkan it took the other branch and applied
the guest fetch swizzle in the view as well. That swapped red and blue on
32-bit ARGB textures with swizzle `0x60A` (BGRA): night emissives, vehicle
badges, hair, water and `gta_im`. Desktop Vulkan now keeps the identity views
too (`src/graphics/gta4_native/graphics_system.cpp`). The new
`--gta4_native_texture_view_swizzle` flag restores the old branch for
comparison. With the fix, the lights look right and in-game play works on
`gta4-native`. Windows and any other non-portability Vulkan device would have
hit the same bug.

`--diagnostics` on `gta4-native` turns on every trace and writes about 5 MB of
log per second. The log file rotates at 21 × 5 MB, but stdout gets the same
volume with no limit. Use `--diagnostics_categories` to narrow it.

Likely problem areas: the code model (step 0.4), the 4 GB guest memory mapping,
the SIGSEGV-based MMIO handler, and Vulkan capability checks on RADV.
Useful tools: `lldb`, RenderDoc and the Vulkan validation layers.

## 7. Packaging (done; AppImage or Flatpak later)

- `install()` rules for the binary, the `.so` files, `resources/` and
  `shaders/`.
- The SDK plugins link with an absolute `RUNPATH` to
  `glue/rexglue-sdk-main/out/linux-amd64`; installed copies need `$ORIGIN`.
- Desktop entry: `LibertyRecomp/res/linux/io.github.ozordi.libertyrecomp.desktop`
  plus a PNG icon from `LibertyRecomp/res/icons`.
- Later: AppImage or Flatpak.

Result:

- `RUNPATH`: `rexglue_configure_target` now gives the SDK libraries it stages
  (`rexruntime`, `TracyClient` and the requested GPU plugins) the RUNPATH
  `$ORIGIN`, through `_rexglue_use_origin_rpath` in
  `cmake/rexglue_helpers.cmake`. CMake's `CMAKE_BUILD_RPATH_USE_ORIGIN` did not
  cover them, because the SDK writes its libraries outside the consumer's
  build tree. They depend only on one another, so `$ORIGIN` works both in
  `out/linux-amd64` and next to the game. Imported targets from an installed
  SDK are left unchanged.
- Install: `cmake --install out/build/linux-release --component LibertyRecomp
  [--prefix <prefix>]` installs:
  - `<prefix>/lib/LibertyRecomp/`: the staged folder, with the executable, the
    SDK libraries and `resources/`. A temporal shader archive or FidelityFX,
    DLSS or XeSS runtimes are included when a build stages them.
  - `<prefix>/bin/LibertyRecomp`: a relative symlink to the executable. The
    executable finds its folder through `/proc/self/exe`.
  - The desktop entry and the hicolor icons from 16 to 512 px.

  A plain `cmake --install` without `--component` also installs the
  third-party projects' headers and static libraries (fmt, spdlog, SDL3 and
  others) and fails on the missing `libSDL3_test.a`. Use the component.
- Logs: with `--diagnostics`, the log folder was next to the executable, which
  is usually read-only once installed. Linux now uses the user folder, as
  macOS does: `$XDG_DATA_HOME/Liberty Recompiled/logs` (`src/ui/rex_app.cpp`).
  That is the SDK's per-app folder, named after the display name. Game data
  stays in `$XDG_DATA_HOME/LibertyRecomp`.
- Verified: a test install to a separate prefix resolves every library
  inside `<prefix>/lib/LibertyRecomp`. Started through the `bin` symlink with
  `--gpu_plugin=gta4-native`, it loaded the plugins and resources from that
  prefix and reached the game.
- `--diagnostics_categories=logging` keeps the general log (about 300 KB for
  half a minute) without the renderer traces.

## 8. CI (written; not yet run on GitHub)

- Point the Ubuntu and Arch jobs in `.github/workflows/repository-checks.yml`
  at the new target.
- Optionally add `build-linux.yml`, modeled on `build-macos.yml`.

Result: the Linux jobs already built the `LibertyRecomp` target, which on
Linux now means the Graine consumer (step 1), but they lacked its tools.

- `repository-checks.yml`:
  - Ubuntu job (`linux-debug`):
    - frees disk space;
    - installs LLVM 23 from apt.llvm.org, the version tested locally
      (`ubuntu-24.04` ships only clang 16–18);
    - adds `libx11-xcb-dev`, `libcurl4-openssl-dev`, `glslang-tools` and
      `spirv-tools`;
    - installs DXC v1.10.2611 from Microsoft's GitHub release, pinned by
      SHA-256.
  - Arch job: adds `rust`, `glslang`, `spirv-tools` and
    `directx-shader-compiler`.
  - Both print the clang, rustc and dxc versions.
- `build-linux.yml` (new; push to `main`, `beta` or `linux-port`, PRs to
  `main`, or manual): builds `linux-release` on Ubuntu 24.04 with the same
  toolchain. It installs the `LibertyRecomp` component with
  `DESTDIR` and `--prefix /usr`, then checks that:
  - the executable, the `bin` symlink, `resources/aes_key.bin` and the
    desktop entry exist;
  - every binary's RUNPATH is `$ORIGIN` or empty;
  - `ldd` finds every library.

  It uploads the tree as `LibertyRecomp-linux-x86_64-Release-<sha>.tar.gz`,
  which extracts over `/`.
- Tool needs found along the way:
  - `rustc` for the scene view object (edition 2024, so Rust 1.85 or later);
  - `glslangValidator` and `spirv-val`, which the shader override compiler
    requires;
  - curl and OpenSSL from the game's CMake;
  - `x11-xcb` through pkg-config in `src/ui`.
- Verified locally: both files parse as YAML. The verification and
  packaging script ran against the local build and produced a 39 MB
  tarball. Its RUNPATH check rejects absolute paths.
- Not verified: neither workflow has run on GitHub yet, and `origin` is the
  upstream repository. The `linux-debug` preset has never been built locally
  (only `linux-release`). Debug builds of the 171 MB of generated code may
  need more disk or time than the release job.

## 9. Cleanup (done for Linux)

- Windows also builds the legacy host. Decide whether it moves next or keeps
  the legacy path.
- Changes that only help the legacy host can be kept or reverted after that
  decision: `LibertyRecomp/cpu/ppc_legacy_aliases.h` and its includes in
  `stdafx.h` and `cpu/ppc_context.h`, the Linux AES branch in
  `LibertyRecomp/install/rpf_extractor.cpp`, and the Rijndael lines in
  `LibertyRecomp/CMakeLists.txt`.
- Harmless either way: the o1heap guard in `thirdparty/CMakeLists.txt` and the
  `<cstdint>` include in `tools/liberty_debugger/command_parser.h`.

Result:

- The legacy-host edits listed above were never committed. They are now
  reverted, including the o1heap guard and the `<cstdint>` include. Upstream
  PR #11 (`linux-build-fixes`) takes the legacy host on Linux further: OpenSSL
  AES, a vendored o1heap v3, `dlfcn.h` and the ImGui `SDL_ENABLE_OLD_NAMES`
  fix. It still links an empty function table, so it does not run the game.
  This branch leaves the legacy host to that PR. `-DLIBERTY_RECOMP_LEGACY_HOST=ON`
  on Linux therefore fails the same way it does on `main`.
- Windows is unchanged and still builds the legacy host. Moving it to the
  Graine consumer would need Windows versions of the futex shim in
  `gta4_native_hooks.cpp`, the thread CPU clock in `gta4_scene_level1.inc`
  and the stand-ins from step 3, plus resource staging. That is a separate
  port for the maintainers to decide on.

## Open follow-ups

- A real user music player for Linux (SDL3 audio with the bundled FFmpeg),
  replacing the `HasTracks() == false` stand-in from step 3.
- Run both workflows from step 8 on GitHub, including the never-built
  `linux-debug` preset.
- AppImage or Flatpak packaging on top of the `LibertyRecomp` install
  component.
- The setup dialog's font is missing the separator glyph (step 6).
- Optional: an installer shortcut that takes a title update folder holding
  one STFS package, so **Select Folder** works for TU8 (step 6). This would
  also change macOS.
- Step 5's memory snapshot was skipped; the in-game runs in step 6 showed no
  memory problems.
