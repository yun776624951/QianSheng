# Third-party dependency versions

Every component here is vendored: upstream source is copied into `third_party/` and
compiled by `CMakeLists.txt`; there is no package manager and no submodule. This file
records the exact upstream object each component came from, so the tree can be
reproduced and audited.

Scope: `third_party/` only. The optional AI voice path under `ai/` vendors its own
Python code and is documented there.

Hashes are the first 16 hex digits of the SHA-256 of the vendored file, measured on
2026-12-09.

Verify one file:

    (Get-FileHash -Algorithm SHA256 third_party/<file>).Hash.Substring(0, 16).ToLower()

Fetch an upstream file to compare against:

    curl.exe -o out.h https://raw.githubusercontent.com/<owner>/<repo>/<ref>/<path>

| Component | Version | Upstream ref | License | Local changes |
|---|---|---|---|---|
| Dear ImGui | 1.93.1 | tag `v1.93.1` = commit `1ddd7ee13d12cf2663ca175141e38398fab39711` (2026-11-26) | MIT | none |
| miniaudio | 0.11.26 | tag `0.11.26` = commit `877ea4a7c2601c7b0f2a44e83dfac42e6470fea6` (2026-10-31) | Public Domain (Unlicense) or MIT-0, our choice | none |
| nlohmann/json | 3.12.0 plus develop commits | develop commit `322063822f66533bb81ef8e938fd07e5f6394917` (2026-11-23), **not a tag** | MIT | none |
| RNNoise | 0.1.1 | tag `v0.1.1` = commit `6cbfd53eb348a8d394e0757b4025c6ded34eb2b6` (2024-04-10) | BSD-3-Clause | 3 files patched for MSVC |

## Dear ImGui

- Upstream: <https://github.com/ocornut/imgui>, tag `v1.93.1`, commit
  `1ddd7ee13d12cf2663ca175141e38398fab39711` ("Version 1.93.1", 2026-11-26).
- License: MIT, `third_party/imgui/LICENSE.txt` (Copyright (c) 2014-2026 Omar Cornut),
  unmodified.
- Local changes: none. All 15 files are byte-identical to the tag. `imconfig.h` is the
  stock template; `IMGUI_DISABLE_OBSOLETE_FUNCTIONS` is passed by `CMakeLists.txt`
  instead of being edited into `imconfig.h`, so an upgrade never has to merge a config.
- Vendored subset: core + the Win32/DX11 backends only. Backend files come from the
  upstream `backends/` directory and are flattened into `third_party/imgui/`.
- History: before v1.2.0 the tree held a 1.93.1 WIP snapshot that differed from the tag
  only in the version banner. It was replaced by the tagged files, which is why the
  `imgui.h` macros now read `"1.93.1"` / `19310` instead of `"1.93.1 WIP"` / `19304`.

| File | sha256 |
|---|---|
| `imconfig.h` | `fa91f606da783669` |
| `imgui.cpp` | `fbfc418629d5e86a` |
| `imgui.h` | `0c3429ce2ed7a676` |
| `imgui_draw.cpp` | `ddf314f4c712b3cd` |
| `imgui_internal.h` | `83f5a016a7bfaf43` |
| `imgui_tables.cpp` | `21dee187d6073985` |
| `imgui_widgets.cpp` | `e6b16f4bfaa4c503` |
| `imgui_impl_dx11.cpp` | `ee561259e75ca08c` |
| `imgui_impl_dx11.h` | `393acaa0fd95acb8` |
| `imgui_impl_win32.cpp` | `6a602ce28470bb20` |
| `imgui_impl_win32.h` | `2736595b8de1e568` |
| `imstb_rectpack.h` | `c2fd035bb5579aaa` |
| `imstb_textedit.h` | `1596ceb3f28e83db` |
| `imstb_truetype.h` | `e5d9abe6e4b99ac8` |
| `LICENSE.txt` | `173506a2d6f7fb67` |

## miniaudio

- Upstream: <https://github.com/mackron/miniaudio>, tag `0.11.26`, commit
  `877ea4a7c2601c7b0f2a44e83dfac42e6470fea6` ("Version 0.11.26", 2026-10-31).
- License: dual, `third_party/miniaudio.LICENSE` — Public Domain (Unlicense) or MIT-0
  (Copyright 2025 David Reid), our choice. File is byte-identical to upstream `LICENSE`.
- Local changes: none. `miniaudio.h` is byte-identical to the tag; its header macros read
  `MA_VERSION_MAJOR 0` / `MA_VERSION_MINOR 11` / `MA_VERSION_REVISION 26`.

| File | sha256 |
|---|---|
| `miniaudio.h` | `6b376c7fbb1352ba` |
| `miniaudio.LICENSE` | `457f1b500e0adf6b` |

## nlohmann/json

- Upstream: <https://github.com/nlohmann/json>, **develop branch snapshot**, commit
  `322063822f66533bb81ef8e938fd07e5f6394917` ("Cut long tokens in parse error messages at
  UTF-8 character boundaries", 2026-11-23).
- License: MIT, `third_party/json.LICENSE` (Copyright (c) 2013-2026 Niels Lohmann),
  byte-identical to upstream `LICENSE.MIT`.
- Local changes: none. `json.hpp` is byte-identical to
  `single_include/nlohmann/json.hpp` at that commit.
- Not reproducible from a tag: the file still reports
  `NLOHMANN_JSON_VERSION_MAJOR 3` / `MINOR 12` / `PATCH 0`, but it is 49106 lines
  (`wc -l`, i.e. newline-terminated) while tag `v3.12.0` (annotated tag
  `65ee68451d8eb2b5f3a30b410476ab83deb3289b` -> commit
  `55f93686c01528224f448c19128836e7df245f72`, 2025-04-11) is 25526 lines. The vendored
  file carries a large amount of post-3.12.0 develop work, so it must be fetched by commit
  SHA, never by version tag.
- It is also behind develop HEAD (`0d64be771432e05b25eca119918c666cf8e9aa0e`,
  2026-12-06), which adds two more header commits (a shift-based UTF-8 DFA in
  `2271b9cf9319ec8d8b7a2961b78b22c3ccb8ebcb` and a `dump()` reservation change in
  `4f29dcf8a0dafc627becb1f1b367b40956fc419c`). Re-pinning means moving to a newer
  commit, not to a tag.

| File | sha256 |
|---|---|
| `json.hpp` | `68ac40c3e8a2c8f9` |
| `json.LICENSE` | `d64d1b4d948aa775` |

## RNNoise

- Upstream: <https://github.com/xiph/rnnoise>, tag `v0.1.1` (annotated tag object
  `babe7fbbd7e3c2da808f11ba9a08eae7d4402bbb`) -> commit
  `6cbfd53eb348a8d394e0757b4025c6ded34eb2b6`, tagged 2024-04-10 by Jean-Marc Valin as
  "Last classic version".
- License: BSD-3-Clause, `third_party/rnnoise/COPYING`, unmodified.
- Local changes: `third_party/rnnoise/QIANSHENG_CHANGES.txt` is the authoritative note.
  Behaviour is intended to be bit-identical; the edits only make MSVC accept the code:
  - `src/pitch.c`, `src/celt_lpc.c`: C99 variable-length arrays replaced by fixed-size
    buffers plus a `celt_assert` on the bound.
  - `src/denoise.c`: define `M_PI` when the compiler does not.
  - Training/build helpers (`compile.sh`, `rnn_train.py`, `rnn_reader.c`) are not
    vendored; the model weights are, in `src/rnn_data.c`.
- Not adopted: upstream `v0.2` (annotated tag object
  `c9137adac37fe21ede831f8a0aa31c17560c01e7` -> commit
  `904a876dce1f9ab8860c0a5000ed151f9f6eef58`, 2024-04-15). It changes the API and the
  weight distribution, so it needs a deliberate port plus a keyboard-noise regression run
  before it can replace v0.1.1 here.

Patched files (upstream sha256 -> vendored sha256):

| File | upstream v0.1.1 | vendored |
|---|---|---|
| `src/celt_lpc.c` | `3ad2508b5110e2a2` | `ad41f6add33eeca1` |
| `src/denoise.c` | `b56b222b3db7533e` | `e29ab5c27716cc7d` |
| `src/pitch.c` | `72523f1c918146a2` | `476083d0a6806b1d` |

Unpatched files (identical to v0.1.1):

| File | sha256 |
|---|---|
| `include/rnnoise.h` | `9d6c8bd5607d1795` |
| `src/arch.h` | `1686a3ca5817bb7d` |
| `src/celt_lpc.h` | `2190d9bd519c4528` |
| `src/common.h` | `fa6069db8f7fd18d` |
| `src/kiss_fft.c` | `0db4a5555a6b9cf2` |
| `src/kiss_fft.h` | `ab292aa012ca5a78` |
| `src/opus_types.h` | `e2c1075e26567b8d` |
| `src/pitch.h` | `e2f062636f973034` |
| `src/rnn.c` | `c6c343a607490996` |
| `src/rnn.h` | `7c2bcf38a81080fe` |
| `src/rnn_data.c` | `7b90ed18f065a345` |
| `src/rnn_data.h` | `e756aad79f6f0710` |
| `src/tansig_table.h` | `835fcdf08d5b92e2` |
| `src/_kiss_fft_guts.h` | `0214dfe2aabb3b81` |
| `AUTHORS` | `348b0956050157b7` |
| `COPYING` | `e2f59ff41d9d03ad` |

QianSheng-only file (no upstream counterpart):

| File | sha256 |
|---|---|
| `QIANSHENG_CHANGES.txt` | `4a64514c8abe971c` |
