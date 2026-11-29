# Provenance

This folder is our own Rust code, written to behave like GTA IV. What the game does was read from the
Xbox 360 `default.xex` with Title Update 8; functions and data are cited by their 0x82xxxxxx address in
that image. No game code, decompiler output, assets or data are included.

The program reads the player's own copy of the game (an `.iso` or a game folder) at run time. The RAGE
archive key is not stored: `gta4-data/src/rage_key.rs` keeps only its SHA-1 and finds the key in the
player's exe.

Copied from other projects:

- `crates/gta4-data/src/xex/` (XEX2 reader, AES-128, LZX) is from the
  [Skate 3 Rust engine](https://github.com/SK8-ENGINE/skate-3-rust-engine) (`crates/skate-data/src/xex`),
  GPL-3.0-only. It holds the published Xbox 360 retail XEX key; the LZX decoder follows libmspack's `lzxd.c`.
- `crates/gta4-data/src/xenon.rs`: the Xbox 360's vrsqrtefp estimate (its 32-entry table and interpolation) and its
  frsqrte estimate (its 16-entry table and special values) are from Xenia
  ([has207/xenia-edge](https://github.com/has207/xenia-edge), `src/xenia/cpu/backend/vrsqrte_table.cc` and
  `src/xenia/cpu/backend/x64/x64_backend.cc`), under Xenia's BSD licence:

  > Copyright (c) 2015, Ben Vanik. All rights reserved.
  >
  > Redistribution and use in source and binary forms, with or without modification, are permitted provided that
  > the following conditions are met:
  > * Redistributions of source code must retain the above copyright notice, this list of conditions and the
  >   following disclaimer.
  > * Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the
  >   following disclaimer in the documentation and/or other materials provided with the distribution.
  > * Neither the name of the project nor the names of its contributors may be used to endorse or promote products
  >   derived from this software without specific prior written permission.
  >
  > THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED
  > WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
  > PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL BEN VANIK BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
  > SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
  > SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
  > LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
  > OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
- `crates/gta4-data/src/xenon.rs`: the vrefp estimate's 32-segment table and lookup rule are izcarti's, measured on a
  real PS3 (RPCS3 commit cb450d7e8, `ppu_vrefp_segments` / `ppu_vrefp` in `rpcs3/Emu/Cell/Common.h`), given to this
  project under the MIT licence ([RPCS3 PR #19783](https://github.com/RPCS3/rpcs3/pull/19783#issuecomment-6197595910),
  2026-10-15). No other RPCS3 code is used.

  > Copyright (c) 2026 izcarti
  >
  > Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
  > documentation files (the "Software"), to deal in the Software without restriction, including without limitation
  > the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and
  > to permit persons to whom the Software is furnished to do so, subject to the following conditions:
  >
  > The above copyright notice and this permission notice shall be included in all copies or substantial portions
  > of the Software.
  >
  > THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
  > THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
  > AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
  > CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
  > IN THE SOFTWARE.
- Bevy and the other crates in `Cargo.toml` are dependencies fetched by Cargo under their own licenses
  (Bevy: MIT or Apache-2.0); none of their code is copied here.

The WGSL shaders in `crates/gta4-viewer/src/` are written for this project; no compiled game shader is included.
