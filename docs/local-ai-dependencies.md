# Local AI native dependencies and model provenance

Status: reviewed dependency record for the Local AI work (`lai-*`, `rep-4`,
`PKG-AI-02/03`). Local AI is not implemented at this revision: the GUI links no
inference engine and no engine, helper or model is packaged. This file fixes the
source records, licences, ABI boundary, CPU baseline and model-provenance rules
later cards must use. No build recipe is changed by this document.

Baseline: `28dcd3ae3854988b5c406529ed2a1ecd156a19f5` (project 0.10.7).

Verification vocabulary used below:

- **verified bytes** — the exact file was downloaded and hashed in this review.
- **publisher metadata** — size/hash taken from an immutable publisher revision,
  not from a downloaded byte. A downstream catalog card must still verify the
  installed bytes.
- **missing** — named gap; not a pass.

Digest form: commit IDs are 40 lowercase hex; SHA-256 values are exactly 64
lowercase hex; `nix src` values are `sha256-` SRI strings that decode to 32
bytes. A malformed value is not repaired in place; it is a missing record.

## 1. Decision

| Capability | Helper (separate process) | Engine source | Exact revision | Licence | x86-64 CPU floor | Link |
|---|---|---|---|---|---|---|
| Transcription, dictation | `lightning-ai-whisper` | whisper.cpp | `v1.9.2` = `306c88f4d1286aec1bf96e544632897886af5501` | MIT | SSE2 | static |
| OCR | `lightning-ai-tesseract` | Tesseract | `5.5.3` = `db0ec62f81b0737fbbe184d8fea40af5738f8eef` | Apache-2.0 | SSE2 | static |
| OCR | `lightning-ai-tesseract` | Leptonica | `1.87.0` = `13275a278eb55b5746e33f95fbf5a2c8f604b3ab` | BSD-2-Clause | SSE2 | static |
| Summarisation | `lightning-ai-llama` | llama.cpp | `v0.4.1` = `b29c606e28a01b1bc8c1351026a0fa6e616bf6c4` | MIT | SSE2 | static |
| Translation | `lightning-ai-bergamot` | Bergamot | `9271618ebbdc5d21ac4dc4df9e72beb7ce644774` | MPL-2.0 | SSE4.1 (Int8 kernel min SSSE3) | static |

Each helper is planned as a native C++20 executable built with the pinned
toolchain and statically linked against the engine and its non-system
dependencies. The GUI process links none of them. The helper names and install paths are owned by
`lai-1`/`lai-7`; this record fixes only what may be linked and loaded. Nix
development lanes may use the pinned nixpkgs attributes for headers and link
discovery; shipped helpers build the same source revisions with the flags in
section 3, not the nixpkgs package outputs.

## 2. Pinned build environment

`flake.lock` pins nixpkgs to `44a91898084f46797b5fac650c7e8c9ac38c43d4`
(`narHash sha256-Ft/BRnIqw1MywFoXydKobjjWmDFgDdYtSpJliE8+yUw=`, locked
2026-09-20T16:21:31Z). Versions from that pin:

| Tool | Version |
|---|---|
| GCC / libstdc++ | 15.3.0 |
| glibc | 2.42 |
| Qt | 6.11.2 |
| CMake / Ninja | 4.4.2 / 1.13.2 |
| Rust / Cargo | 1.98.1 |
| ICU | 78.3 |
| OpenSSL / zlib | 3.6.4 / 1.3.2 |
| PCRE2 | 10.48 |
| Python | 3.14.7 |

The project is C++20 (`CMakeLists.txt:118-119`). The helper binaries are separate
processes, so no C++ object or exception crosses into the GUI; a helper is still
built with the same GCC/libstdc++ and linked statically to avoid a distro ABI
dependency.

CPU baseline:

- whisper.cpp, llama.cpp, Tesseract and Leptonica: x86_64 `x86-64`, SSE2 only,
  `-mtune=generic`. The pinned GCC reports `-march=x86-64`, `-mtune=generic`,
  SSE2 enabled. `-march=native` and `/arch:AVX*` are forbidden for shipped
  helpers.
- Bergamot is higher: Marian's non-native x86_64 path adds `-msse4.1`
  unconditionally, so its true floor is SSE4.1, not SSE2. See section 3.4.1.
- aarch64 Linux/macOS: `armv8-a`; no `-mcpu=native`.
- No GPU, accelerator, OpenMP, BLAS or runtime-dispatch backend is enabled in
  the first build. `GGML_NATIVE=OFF`, `GGML_BACKEND_DL=OFF` and
  `GGML_CPU_ALL_VARIANTS=OFF` make whisper.cpp and llama.cpp build the portable
  baseline kernel. A later package card may add per-CPU variants only as a
  reviewed change with measurements.

### 2.1 Effective ggml x86 flags

Both pinned trees use the same ggml option names and the same
`GGML_NATIVE_DEFAULT`/`INS_ENB` logic: whisper.cpp vendors ggml 0.18.1 and
llama.cpp vendors ggml 0.24.0. `GGML_NATIVE_DEFAULT` is ON for an ordinary build
and OFF when `CMAKE_CROSSCOMPILING` is set or `SOURCE_DATE_EPOCH` is defined.
`INS_ENB` is OFF when `GGML_NATIVE` is ON or `GGML_NATIVE_DEFAULT` is OFF, and ON
otherwise. Therefore an ordinary build with `GGML_NATIVE=OFF` silently turns the
optional ISA options **ON** unless they are disabled explicitly; a reproducible
or cross build turns them OFF. Neither default is a guarantee, so every option
is set explicitly.

| Build | `GGML_NATIVE=OFF` result without explicit ISA overrides | Effective x86 flags after the baseline block below |
|---|---|---|
| Ordinary (not cross, no `SOURCE_DATE_EPOCH`) | `INS_ENB=ON`; `GGML_SSE42`, `GGML_AVX`, `GGML_AVX2`, `GGML_BMI2`, `GGML_FMA`, `GGML_F16C` default ON; GCC adds `-msse4.2 -mf16c -mfma -mbmi2 -mavx -mavx2` (AVX2-class); MSVC adds `/arch:AVX2` | no ggml ISA flag; compiler default `-march=x86-64 -mtune=generic` (SSE2) |
| Reproducible (`SOURCE_DATE_EPOCH` set) or cross | `INS_ENB=OFF`; the same six options default OFF; baseline | no ggml ISA flag; compiler default baseline |
| `GGML_NATIVE=ON` (any mode) | `INS_ENB=OFF`; GCC adds `-march=native`; MSVC uses native detection | not allowed; baseline block sets `GGML_NATIVE=OFF` |
| Apple in any mode | `GGML_ACCELERATE=ON`, `GGML_BLAS=ON` and `GGML_METAL=ON` by default | all three forced OFF; no Accelerate/Metal/BLAS |

Required baseline block for **both** trees, in every mode:

```
-DGGML_NATIVE=OFF
-DGGML_ACCELERATE=OFF
-DGGML_BLAS=OFF
-DGGML_METAL=OFF
-DGGML_OPENMP=OFF
-DGGML_LLAMAFILE=OFF
-DGGML_CPU_REPACK=OFF
-DGGML_CPU_HBM=OFF
-DGGML_CPU_KLEIDIAI=OFF
-DGGML_BACKEND_DL=OFF
-DGGML_CPU_ALL_VARIANTS=OFF
-DGGML_SSE42=OFF -DGGML_AVX=OFF -DGGML_AVX2=OFF -DGGML_BMI2=OFF
-DGGML_FMA=OFF -DGGML_F16C=OFF -DGGML_AVX_VNNI=OFF
-DGGML_AVX512=OFF -DGGML_AVX512_VBMI=OFF
-DGGML_AVX512_VNNI=OFF -DGGML_AVX512_BF16=OFF
-DGGML_AMX_TILE=OFF -DGGML_AMX_INT8=OFF -DGGML_AMX_BF16=OFF
-DGGML_CPU_ARM_ARCH=armv8-a
```

`GGML_LLAMAFILE_DEFAULT` differs between the trees: whisper.cpp leaves it unset
and its ggml turns it OFF, while llama.cpp's top level sets it ON. The explicit
`GGML_LLAMAFILE=OFF` keeps both identical. `GGML_ACCELERATE` only emits code on
Apple, but it is disabled everywhere so an ordinary macOS build cannot pick it
up. `GGML_CPU_REPACK` compiles only baseline code when the ISA options above are
OFF, but it is disabled explicitly so no future default changes the shipped
instruction set.

Current-tree fact (lai-7b): `nix/devShells.nix` and `nix/package.nix`
both carry `whisper-cpp`, `tesseract`, `leptonica` and `llama-cpp`, and
the package also imports the reviewed Bergamot prefix derivation on
Linux x86_64 only; `src/ai/` and `cmake/LightningAiRuntimes.cmake`
exist. The versions below remain the pinned nixpkgs candidates the
package lane resolves; an installed-package run is still NOT TESTED.

## 3. Engine source records

`nix src` is the `fetchFromGitHub` / `fetchzip` hash (NAR of the unpacked tree);
`archive sha256` is the SHA-256 of the downloaded GitHub archive. They are
different hash types and both are recorded so Nix and non-Nix lanes do not
confuse them.

| Component | Source | Archive | Archive SHA-256 | nixpkgs attr | nix src |
|---|---|---|---|---|---|
| whisper.cpp | `github.com/ggml-org/whisper.cpp` tag `v1.9.2` | `archive/refs/tags/v1.9.2.tar.gz` | `a6abd064fcca8b85e794d205abf328c522e9451db43a3eadc178b883b7d0e9cd` | `whisper-cpp` 1.9.2 | `sha256-tW3UkERd/4PLpjSObBkZVqJPzue70oGeLDNiQDTDwSU=` |
| Tesseract | `github.com/tesseract-ocr/tesseract` tag `5.5.3` (annotated: `6951ffe10ce031374bcd04fe400811da1e7e04ad`) | `archive/refs/tags/5.5.3.tar.gz` | `9218e62793116d42a9f6d14cd9348518b27f382096eea3d0f2d1a24616bb5884` | `tesseract` 5.5.3 | `sha256-n+ZtLAVi6+dOusK040i/sSjJqw58Ef62uTeimYbMUHk=` |
| Leptonica | `github.com/DanBloomBerg/leptonica` tag `1.87.0` | `archive/refs/tags/1.87.0.tar.gz` | `fa2b40c5caea96d1bb93a97486262aed8731b69ce25a84a6bf5d25323e33f631` | `leptonica` 1.87.0 | `sha256-d67gxWmWN3WfSPuHrjpC+emLyQswJbKV7gzm7D4bpI0=` |
| llama.cpp | `github.com/ggml-org/llama.cpp` tag `v0.4.1` (annotated: `29aaf1c27faa48292357cea2120d94114a545006`) | `archive/refs/tags/v0.4.1.tar.gz` | `ef3d5b1907a391500ae11b5e61a8e2022e0deaac9790899cad9c4e02f03bfb9a` | `llama-cpp` 0.4.1 | `sha256-qu/K1RdJMzOxWr+qnHorpMB4650uctBHW/Og+4oDVLM=` |
| Bergamot | `github.com/browsermt/bergamot-translator` commit `9271618e` | `archive/9271618ebbdc5d21ac4dc4df9e72beb7ce644774.tar.gz` | `e61644b30be0bd698aabef52f19b48d2951ec7806072345d3725ad1839b363a1` | none (missing) | n/a |

### 3.1 whisper.cpp

- Header/ABI: C API in `include/whisper.h`; version via `whisper_version()`;
  model load is `whisper_init_from_file_with_params`; run is `whisper_full`
  with `whisper_full_default_params`; language/segment accessors are the
  `whisper_lang_str`, `whisper_full_get_segment_t0/t1` and
  `whisper_full_get_token_p` family. All were re-read at the pinned tag.
- Accepted when building from source: 1.9.2 up to, but excluding, 1.10, with or
  without `-dev`. `whisper.h` is identical from v1.9.2 to v1.9.5. Shipped
  helpers stay on the pin.
- The nixpkgs engines load ggml's CPU backends as plugins, so the Nix package
  compiles their directory in (`LIGHTNING_AI_{WHISPER,LLAMA}_BACKEND_DIR`).
- Build:
  `-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF
  -DWHISPER_BUILD_TESTS=OFF -DWHISPER_BUILD_EXAMPLES=OFF
  -DWHISPER_BUILD_SERVER=OFF -DWHISPER_CURL=OFF -DWHISPER_SDL2=OFF
  -DWHISPER_COMMON_FFMPEG=OFF -DWHISPER_COREML=OFF -DWHISPER_OPENVINO=OFF
  -DGGML_CUDA=OFF -DGGML_HIP=OFF -DGGML_VULKAN=OFF -DGGML_METAL=OFF
  -DGGML_OPENCL=OFF -DGGML_SYCL=OFF -DGGML_RPC=OFF
  -DGGML_MUSA=OFF -DGGML_ET=OFF -DGGML_WEBGPU=OFF
  -DGGML_ZDNN=OFF -DGGML_OPENVINO=OFF`
  plus every option in the section 2.1 baseline block (native, Accelerate, BLAS,
  Metal, OpenMP, Llamafile, CPU repack/HBM/KleidiAI, backend DL, all CPU
  variants, and the explicit SSE4.2/AVX/AVX2/BMI2/FMA/F16C/AVX-VNNI/AVX-512/AMX
  disables).
- No-network exclusion: `WHISPER_CURL=OFF`; no server example, no
  `wget`/model-download wrapper, no FFmpeg/SDL2; the helper receives model paths
  only and never a URL.
- The nixpkgs package is not used as the shipped helper: it builds examples and
  the server, can enable GPU/BLAS, and carries an SDL2/FFmpeg wrapper.

### 3.2 Tesseract and Leptonica

- Tesseract declares Apache-2.0; Leptonica declares BSD-2-Clause. Link both
  statically as a pair; the reviewed pair is Tesseract 5.5.3 with Leptonica 1.87.0
  (compile/link proof belongs to PKG-AI-02/03).
- ABI: prefer Tesseract's C API (`include/tesseract/capi.h`) or the C++ API
  (`baseapi.h`) from the same pinned source. Tesseract's C++ ABI is not stable
  across versions, so a distro library must not be substituted.
- Leptonica build for the helper:
  `-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DBUILD_PROG=OFF
  -DSW_BUILD=OFF -DENABLE_ZLIB=OFF -DENABLE_PNG=OFF -DENABLE_GIF=OFF -DENABLE_JPEG=OFF
  -DENABLE_TIFF=OFF -DENABLE_WEBP=OFF -DENABLE_OPENJPEG=OFF`.
  The GUI decodes the image and passes raw grayscale pixels, so the OCR helper
  does not need image codecs.
- Tesseract build for the helper:
  `-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DOPENMP_BUILD=OFF
  -DGRAPHICS_DISABLED=ON -DDISABLED_LEGACY_ENGINE=ON -DENABLE_NATIVE=OFF
  -DBUILD_TRAINING_TOOLS=OFF -DBUILD_TESTS=OFF -DINSTALL_CONFIGS=OFF
  -DUSE_SYSTEM_ICU=ON -DDISABLE_CURL=ON -DDISABLE_ARCHIVE=ON -DDISABLE_TIFF=ON`.
  `DISABLE_ARCHIVE=ON` is safe because `tessdata_fast` files are plain
  `.traineddata`; `TessdataManager` falls back to the direct file reader.
- No-network exclusion: `DISABLE_CURL=ON` removes the URL image input;
  `DISABLE_ARCHIVE=ON` removes archive decoding; no training tools, no Pango.
- ICU is a Tesseract dependency (Unicode/ICU licence); pin the packaged ICU
  version with the helper rather than relying on a host copy.

### 3.3 llama.cpp

- Header/ABI: C API in `include/llama.h`; `llama_version()`,
  `llama_model_load_from_file`, `llama_init_from_model` and the
  `llama_model_default_params`/`llama_context_default_params` structures were
  re-read at the pinned tag. `llama_load_model_from_file` and
  `llama_init_from_file` are deprecated at this revision; new code must not use
  the old names from earlier cards.
- Build:
  `-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF
  -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_TOOLS=OFF -DLLAMA_BUILD_EXAMPLES=OFF
  -DLLAMA_BUILD_SERVER=OFF -DLLAMA_BUILD_APP=OFF -DLLAMA_BUILD_UI=OFF
  -DLLAMA_BUILD_COMMON=OFF -DLLAMA_BUILD_IS_DEV=OFF -DLLAMA_OPENSSL=OFF
  -DGGML_CUDA=OFF -DGGML_HIP=OFF -DGGML_VULKAN=OFF -DGGML_METAL=OFF
  -DGGML_OPENCL=OFF -DGGML_SYCL=OFF -DGGML_RPC=OFF
  -DGGML_MUSA=OFF -DGGML_ET=OFF -DGGML_WEBGPU=OFF
  -DGGML_ZDNN=OFF -DGGML_OPENVINO=OFF`
  plus every option in the section 2.1 baseline block. This is required even
  though llama.cpp's top level changes only the `GGML_LLAMAFILE_DEFAULT`; its
  ggml uses the same `INS_ENB` defaulting.
- No-network exclusion: `LLAMA_OPENSSL=OFF` and no server/tools/UI; the
  deprecated `LLAMA_CURL` switch is not compiled into the library-only target.
  Do not ship `llama-server`, `llama-cli` or the web UI.
- The nixpkgs package is not used as the shipped helper: it builds the server,
  UI, OpenSSL support and dynamic CPU backends.

### 3.4 Bergamot and its source closure

Bergamot is not present in nixpkgs at the pin, so its closure is pinned by
commit. All entries below are tarball SHA-256 values of the exact commit.

| Component | Repository | Commit | Archive SHA-256 | Licence | Built |
|---|---|---|---|---|---|
| Bergamot | `browsermt/bergamot-translator` | `9271618ebbdc5d21ac4dc4df9e72beb7ce644774` | `e61644b30be0bd698aabef52f19b48d2951ec7806072345d3725ad1839b363a1` | MPL-2.0 | yes |
| Marian | `browsermt/marian-dev` | `2781d735d4a10dca876d61be587afdab2726293c` | `96f3f31a79899f26217b5fa0a78d6e8a6bc5e7a8e4c50de7bde4c3fa2858999d` | MIT | yes |
| ssplit-cpp | `browsermt/ssplit-cpp` | `a311f9865ade34db1e8e080e6cc146f55dafb067` | `937ded1229ee69f340772056a4ff6daaede5b899f12c4c7b091c40f430c56fd8` | Apache-2.0 code; LGPL-2.1 `nonbreaking_prefixes` data | yes |
| SentencePiece | `browsermt/sentencepiece` | `ae41b7740d7006596bb9257e83340b2620db9d00` | `4d2148ae7e240cd113586004d2cf0102f7ab1bae363b91b2934ee83c5ae3dbbe` | Apache-2.0 | yes |
| intgemm | `kpu/intgemm` | `f7401513da71758dacce52fed1c7855549abee59` | `8e827c445dbb1b117a9667616bac23b3c945e626da0a3466786cfd058ed2f41d` | MIT | x86_64 |
| simd_utils | `browsermt/simd_utils` | `d0793d86aea9036a5bc77b9ca7791dff024168ca` | `829325e164ee2be5dffed51ccf8cc4b776edbb4269d174e79f6708fd89fca59f` | BSD-2-Clause | aarch64 path |
| Ruy | `google/ruy` | `2d950b3bfa7ebfbe7a97ecb44b1cc4da5ac1d6f0` | `6593ec4323ae69e542bde97711d5680069cb802301512063289b1103c5374244` | Apache-2.0 | aarch64 only |
| cpuinfo (Ruy gitlink) | `pytorch/cpuinfo` | `5916273f79a21551890fd3d56fc5375a78d1598d` | `f3c16d5d393d6d1fa6b6ed8621dd0a535552df9bc88cbba739375dde38a93142` | BSD-2-Clause | aarch64 only |
| pybind11 | `pybind/pybind11` | `9ec1128c7aac3d069a4ec2bd1dfc7f57c6526d1c` | `1c7f60cbb628e0a04d42966833b03871611bdd987afead776c8030684dffc1ee` | BSD-3-Clause | no (`COMPILE_PYTHON=OFF`) |

System dependencies pinned with the helpers (`nix src` is the nixpkgs
fixed-output hash; release tarballs use a flat file hash):

| Library | Version | Source | nix src | Licence |
|---|---|---|---|---|
| ICU | 78.3 | `github.com/unicode-org/icu/releases/download/release-78.3/icu4c-78.3-sources.tgz` | `sha256-Oi56R2BLpwLzRYeDCOb+/sphLuiVz0pfIi55Vfq/4MA=` | Unicode-3.0 / ICU |
| PCRE2 | 10.48 | `github.com/PCRE2Project/pcre2/releases/download/pcre2-10.48/pcre2-10.48.tar.bz2` | `sha256-tsaP3286wxOItQqon/D8ScAMmHwW57UUZJHRIAPyyO0=` | BSD-3-Clause |

PCRE2 is required by ssplit; pin it with the package rather than inheriting the
host. Ruy is the Linux aarch64 SGEMM path; intgemm is the x86_64 path. The macOS
ARM path uses Apple Accelerate by upstream default, which is a platform
framework rather than a source build and must be recorded by PKG-AI-02 or
replaced with Ruy in a reviewed change. The WASM, ONNX, FBGEMM, NCCL and server
components are not built.

Ruy's archive does **not** contain its submodules. Ruy's `.gitmodules` names
`third_party/cpuinfo` and `third_party/googletest`; the cpuinfo gitlink is
`5916273f79a21551890fd3d56fc5375a78d1598d` and its archive is
`https://github.com/pytorch/cpuinfo/archive/5916273f79a21551890fd3d56fc5375a78d1598d.tar.gz`
with SHA-256 above. Extraction path: `third_party/cpuinfo` inside the Ruy
archive, i.e. `src/3rd_party/ruy/third_party/cpuinfo` in the assembled Marian
tree. It has no nested submodules. Ruy's googletest gitlink is
`6c58c11d5497b6ee1df3cb400ce30deb72fc28c0`; it is not built because
`RUY_MINIMAL_BUILD=ON` when Ruy is embedded in Marian, so no googletest archive
is needed.

Enabled `add_subdirectory` closure (source review of the pinned trees):

| Directory / component | Source record | Licence | Status |
|---|---|---|---|
| `yaml-cpp` | bundled in the Marian archive; no independent version macro | MIT | built |
| `zlib` | bundled in the Marian archive, 1.2.11 | Zlib | built |
| `faiss` | bundled in the Marian archive, 1.6.3 | MIT | built |
| `pathie-cpp` | bundled in the Marian archive; no independent version macro | BSD-2-Clause | built |
| `intgemm` | `kpu/intgemm` commit `f7401513…` (archive hash above) | MIT | x86_64 |
| `ruy/third_party/cpuinfo` | `pytorch/cpuinfo` commit `5916273f…` (archive hash above) | BSD-2-Clause | aarch64 only |
| `ruy` | `google/ruy` commit `2d950b3b…` (archive hash above) | Apache-2.0 | aarch64 only |
| `sentencepiece` | `browsermt/sentencepiece` commit `ae41b774…` (archive hash above) | Apache-2.0 | built |
| `onnxjs` | `browsermt/onnxjs` submodule | not recorded | not built (`USE_ONNX_SGEMM=OFF`) |
| `fbgemm` | `marian-nmt/FBGEMM` submodule | not recorded | not built (`USE_FBGEMM=OFF`) |
| `nccl` | `marian-nmt/nccl` submodule | not recorded | not built (CUDA off) |
| `googletest` (Ruy) | `google/googletest` gitlink `6c58c11d…` | not recorded | not built (`RUY_MINIMAL_BUILD=ON`) |
| `CLI11` | bundled header-only, 1.6.1 | BSD-3-Clause | included, no target |
| `spdlog` | bundled header-only, 0.13.0 | MIT | included, no target |
| `simd_utils` | `browsermt/simd_utils` commit `d0793d86…` | BSD-2-Clause | aarch64 header path |

These are software records. Model licences are separate and are in section 5;
an engine licence does not determine a model's terms. Source review of the
pinned CMake lists found no other enabled download or `ExternalProject` in this
closure; the disabled entries above are the only skipped subdirectories.

#### 3.4.1 Bergamot x86-64 ISA floor

Marian's non-native x86_64 path does not use `BUILD_ARCH` alone. In
`CMakeLists.txt`, `BUILD_ARCH=x86-64` produces `-march=x86-64`, then the
non-native branch appends `-msse4.1` for every x86_64 build
(`else() if(CMAKE_SYSTEM_PROCESSOR STREQUAL x86_64 ...) set(INTRINSICS
"-msse4.1")`). The effective flags are therefore
`-march=x86-64 -msse4.1`: **SSE4.1 is the true floor of the Linux/macOS x86_64
Bergamot binary**, not SSE2. The Windows MinGW lane must record its actual
`CMAKE_SYSTEM_PROCESSOR` and effective flags; if Marian's branch is not taken,
intgemm's Int8 kernels still require SSSE3, so Windows is not a lower-floor
target either. An MSVC build would map `x86-64` to `/arch:SSE2` by fallback, but
MSVC is not a declared Bergamot target in this record.

intgemm's 8-bit dispatch chooses AVX512VNNI, then AVX512BW, then AVX2, then
SSSE3, then `Unsupported_8bit`; its minimum Int8 kernel is **SSSE3**, but the
whole Marian translation library is compiled with `-msse4.1`, so a CPU with
SSSE3 but without SSE4.1 is not a supported target for this build.

On an older x86-64 CPU without SSE4.1 the helper must report the translation
capability unavailable (probe/load failure) and the package must not advertise
it. The helper must check the feature before engine initialization (CPUID or
`__builtin_cpu_supports("sse4.1")`) because the statically linked binary can
contain SSE4.1 instructions; without that guard the honest result is a failed
process launch, which the controller must surface as unavailable, never as a
translation result. It must not be described as SSE2- or SSSE3-compatible, and
there is no source-backed SSE2 Bergamot/Int8 selection in the pinned revision. Supporting
SSE2 would require a reviewed upstream patch or a different engine/model, not a
flag tweak. PKG-AI-02/03 and the packaging lane must run the dependency smoke on
an SSE4.1-only host (record CPUID/`lscpu`) and record the unavailable result on
an SSE2-only host; this is part of the package lane's proof, not a QSKIP.

- Build: `-DCMAKE_BUILD_TYPE=Release -DBUILD_ARCH=x86-64
  -DCOMPILE_CUDA=OFF -DCOMPILE_WASM=OFF -DCOMPILE_TESTS=OFF
  -DCOMPILE_PYTHON=OFF -DCOMPILE_SERVER=OFF -DUSE_MKL=OFF -DUSE_FBGEMM=OFF
  -DUSE_MPI=OFF -DUSE_NCCL=OFF -DUSE_STATIC_LIBS=ON -DUSE_SENTENCEPIECE=ON
  -DGIT_SUBMODULE=OFF -DSSPLIT_COMPILE_LIBRARY_ONLY=ON
  -DSSPLIT_USE_INTERNAL_PCRE2=OFF -DINTGEMM_CPUID_ENVIRONMENT=OFF`.
  The last switch keeps kernel selection out of the user environment. Move
  `BUILD_ARCH` to `armv8-a` only after PKG-AI-02 proves the ARM path; the
  upstream default is `native`, which is forbidden. The forced `-msse4.1` is a
  Marian source behaviour, not a project choice; it cannot be removed without a
  reviewed patch.
- No-network exclusion: no server, no Python bindings, no WASM, no build-time
  submodule fetch (`GIT_SUBMODULE=OFF`); the source closure is pre-populated at
  the commits above. Marian's own top level runs `git submodule update --init
  --recursive --no-fetch`, which does not fetch; build from a prepared tarball or
  prepopulated tree so it never needs the network. The helper receives local
  model directories only.
- MPL-2.0 obligation: binaries containing Bergamot/Marian MPL files require the
  corresponding source to be made available; the package lane must carry that
  source or a written offer. Do not describe the helper as MIT merely because
  most of its dependencies are permissive.
- Linux x86_64 compile/link, model loading and translation are proven by
  PKG-AI-02 in section 9. ARM64, macOS and the Windows toolchains remain
  unproven and are named missing items.

## 4. GUI link boundary

- `lightning-matrix` must not include an engine header, link an engine library or
  `dlopen` an engine. The only binaries that may link these libraries are the
  `lightning-ai-*` helpers.
- Helpers must be launched as separate processes over the binary framed stdio
  protocol. The GUI passes file paths and image/text bytes, never a URL.
- The helper environment must be reduced and contain no credentials; inference
  is local-file only. This process boundary is crash/lifetime isolation, not a
  security sandbox, and must not be described as one.
- No helper may contain an HTTP client, model downloader, server, web UI, package
  manager, shell-out or auto-updater. The model downloader is the only network
  component and lives in the GUI/controller, not in a helper.
- Model format checks are `ggml`/GGUF magic, `.traineddata` extension and the
  Bergamot file set; these are fast rejection checks, not compatibility proof.
  The installed file must be probed through the helper before it is exposed.

## 5. Model provenance rules

Every catalog entry must carry the publisher, licence, language/pair, byte size,
SHA-256 and an immutable source revision. The rules are:

1. Resolve a tag or branch to a commit and use a URL pinned to that commit. A
   tag, `main`, `latest` or a repository root is not an immutable content
   identity.
2. For Hugging Face files, the immutable revision is the repository commit and
   the publisher's `lfs.oid` is the expected SHA-256; still hash the downloaded
   bytes locally. A filename or extension proves nothing.
3. For multi-file models, every file needs its own size and SHA-256, not only
   the largest file. Hash compressed bytes before decompression; also record the
   declared unpacked size and the measured unpacked hash. Checksum success does
   not make decompression safe; the unpacked-byte cap belongs to the model
   manager.
4. Accept only the redirect hosts actually observed for the pinned URL. Do not
   add a wildcard CDN host.
5. A repository-level licence file is not per-file verification. Record the exact
   licence file at the pinned revision and mark whether the publisher states
   terms per file or only per repository.
6. A changed hash or size is an unavailable/updated model, never a silent
   upgrade. Installed bytes are hashed once at verification and re-checked at
   use where the manager's design requires it.

### 5.1 Whisper (speech-to-text, dictation)

Publisher: OpenAI weights, converted to ggml by `ggml-org/whisper.cpp`.
Canonical route: the Hugging Face repository used by upstream's
`models/download-ggml-model.sh`, pinned to commit
`5359861c739e955e79d9a303bcbc70fb988958b1` (2024-10-29). Observed redirect host:
`huggingface.co` → `us.aws.cdn.hf.co`. The signed CDN URL expires; the downloader
must re-resolve through the pinned `huggingface.co` URL.

| Model | Bytes | SHA-256 | Status |
|---|---:|---|---|
| `ggml-tiny-q5_1.bin` | 32152673 | `818710568da3ca15689e31a743197b520007872ff9576237bda97bd1b469c3d7` | verified bytes |
| `ggml-base-q5_1.bin` | 59707625 | `422f1ae452ade6f30a004d7e5c6a43195e4433bc370bf23fac9cc591f01a8898` | publisher metadata |
| `ggml-small-q5_1.bin` | 190085487 | `ae85e4a935d7a567bd102fe55afc16bb595bdb618e11b2fc7591bc08120411bb` | publisher metadata |

URL form:
`https://huggingface.co/ggerganov/whisper.cpp/resolve/5359861c739e955e79d9a303bcbc70fb988958b1/<file>`.
Licence: MIT at the repository card. The publisher does not state a separate
per-file grant; the catalog must record it as a repository-level MIT statement,
not as verified per-file terms.

### 5.2 Tesseract `tessdata_fast`

Repository `tesseract-ocr/tessdata_fast`, tag `4.1.0` =
`65727574dfcd264acbb0c3e07860e4e9e9b22185`. URL form:
`https://raw.githubusercontent.com/tesseract-ocr/tessdata_fast/65727574dfcd264acbb0c3e07860e4e9e9b22185/<file>`.
All rows below were downloaded and hashed in this review. `osd.traineddata` is
deliberately not part of the catalog. Licence: Apache-2.0 (repository licence);
no separate per-file terms are stated.

| File | Bytes | SHA-256 |
|---|---:|---|
| `ara.traineddata` | 1432056 | `e3206d3dc87fd50c24a0fb9f01838615911d25168f4e64415244b67d2bb3e729` |
| `ces.traineddata` | 3795684 | `934bcaf97ef3348413263331131c9fa7f55f30db333c711929c124fb635f7e1b` |
| `chi_sim.traineddata` | 2469156 | `a5fcb6f0db1e1d6d8522f39db4e848f05984669172e584e8d76b6b3141e1f730` |
| `deu.traineddata` | 1525436 | `19d219bbb6672c869d20a9636c6816a81eb9a71796cb93ebe0cb1530e2cdb22d` |
| `eng.traineddata` | 4113088 | `7d4322bd2a7749724879683fc3912cb542f19906c83bcc1a52132556427170b2` |
| `est.traineddata` | 4458101 | `515d4a773682b286369511e83fe412bcff16a92a886f99c761c1d760a7e30456` |
| `fin.traineddata` | 7865732 | `61a04cd62b507c3d9ae0e1cda399e6715ebf49dea9df47897c8acdcd3bd3e13c` |
| `fra.traineddata` | 1130365 | `ced037562e8c80c13122dece28dd477d399af80911a28791a66a63ac1e3445ca` |
| `heb.traineddata` | 961404 | `11f9e43ab227f786352a50f75c94c2e9906f1baba86d93276da19da7ce0904db` |
| `ita.traineddata` | 2701314 | `b8f89e1e785118dac4d51ae042c029a64edb5c3ee42ef73027a6d412748d8827` |
| `jpn.traineddata` | 2471260 | `1f5de9236d2e85f5fdf4b3c500f2d4926f8d9449f28f5394472d9e8d83b91b4d` |
| `lav.traineddata` | 2717247 | `7d9eaf22254b381f18b806cd6cb647862a397a7221adbce3e22cc421793a8847` |
| `lit.traineddata` | 3154896 | `1e383df5b055583bc01cb5764ecdf74c540753f2cb3f8205e7105361da4bc989` |
| `nld.traineddata` | 6050296 | `ced0e5e046a84c908a6aa7accbef9a232c4a5d9a8276691b81c6ee64d02963f6` |
| `pol.traineddata` | 4765518 | `c4476cdbc0e33d898d32345122b7be1cbf85ace15f920f06c7714756e1ef79b2` |
| `por.traineddata` | 1982756 | `c4932b937207a9514b7514d518b931a99938c02a28a5a5a553f8599ed58b7deb` |
| `rus.traineddata` | 3861738 | `e16e5e036cce1d9ec2b00063cf8b54472625b9e14d893a169e2b0dedeb4df225` |
| `spa.traineddata` | 2294433 | `6f2e04d02774a18f01bed44b1111f2cd7f3ba7ac9dc4373cd3f898a40ea6b464` |
| `swe.traineddata` | 4167034 | `f7304988d41f833efebcc2d529df54b1903ecebbc3da1faabd19a0fddd4fe586` |
| `tur.traineddata` | 4550554 | `7393381111e1152420fc4092cb44eef4237580d21b92bf30d7d221aad192c6b7` |
| `ukr.traineddata` | 3825102 | `d59e53e2bded32f4445f124b4b00240fcac7e8044c003ab822ccb94f0b3db59b` |

### 5.3 llama.cpp (summarisation)

Model choice is not made by this card; the existing plan names Qwen2.5 1.5B
Instruct Q4_K_M. Canonical route: the publisher's Hugging Face repository at an
immutable commit, not a filename or a mirror. Verified metadata at commit
`91cad51170dc346986eccefdc2dd33a9da36ead9`:

| Model | Bytes | SHA-256 | Licence |
|---|---:|---|---|
| `qwen2.5-1.5b-instruct-q4_k_m.gguf` | 1117320736 | `6a1a2eb6d15622bf3c96857206351ba97e1af16c30d7a74ee38970e434e9407e` | Apache-2.0 |

URL form:
`https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/resolve/91cad51170dc346986eccefdc2dd33a9da36ead9/qwen2.5-1.5b-instruct-q4_k_m.gguf`.
The licence file at the same revision is `LICENSE` (Apache-2.0); the card's
`license_link` points at `main`, which must not be used as the pinned URL.
Status: publisher metadata only. The 1.1 GB byte was not downloaded here; the
installed-byte check is a named missing item for the catalog card. A different
model family is acceptable only after the same record is produced for it.

### 5.4 Bergamot / Mozilla translation models

Current publisher route is Mozilla's translations model registry, not the
archived `firefox-translations-models` repository. Registry:

`https://storage.googleapis.com/moz-fx-translations-data--303e-prod-translations-data/db/models.json`

Snapshot used for this review: `generated` `2026-11-29T00:44:00Z`, 188342 bytes,
SHA-256 `96bb6fe1c614891c0a529e99ac7f725733c3430ebe2270e85b46733a9dc17e64`.
The registry is mutable and is not itself an immutable manifest. Its model paths
are directory names, not content hashes, and it gives `uncompressedHash` only
for the model file. Every file must be pinned by its measured SHA-256.

The `en-de` entry was downloaded and checked as the worked example:

| File | Compressed bytes | Compressed SHA-256 | Unpacked bytes | Unpacked SHA-256 |
|---|---:|---|---:|---|
| `lex.50.50.ende.s2t.bin.gz` | 2314750 | `0370d79cda6fed5dfa8f9b2a0009459bd2766893825bb5b8b5114169d18da6c4` | 4347672 | `7ed39f1cffbd68a27ddf05bbfe068de2060f1d7e69f1a20e27ae923551dd7393` |
| `vocab.ende.spm.gz` | 413879 | `3b2ddbfac73f994f151a8994447d6b3d41ab0d3435da56f79c233f34d03e45c2` | 810073 | `69f730becafa48e3bb2c244eab66456877c08959a02f2bd5519b5a3088b62f9c` |
| `model.ende.intgemm.alphas.bin.gz` | 22992073 | `e3a74458faba3ab2752ed8355c5e3979f13395279c8fc1bd3f54a3c2316e4975` | 31561787 | `8df29d9494d19f47fd5d97c6a73474c6f657e9f81c1a607c431d02befdf3810f` |

Exact model object: registry key `models.en-de[0].files.model`, path
`models/en-de/retrain_hr_fix_names_SCgGhxUPQ2WAECHLRtzrMg/exported/model.ende.intgemm.alphas.bin.gz`,
registry `uncompressedSize` 31561787, registry `uncompressedHash`
`8df29d9494d19f47fd5d97c6a73474c6f657e9f81c1a607c431d02befdf3810f`. The measured
compressed object is 22992073 bytes and hashes to
`e3a74458faba3ab2752ed8355c5e3979f13395279c8fc1bd3f54a3c2316e4975`; that value was
recomputed from the exact object, not inferred from the filename, registry path
or a truncated/edited digest. The unpacked model hash equals the registry
`uncompressedHash`; the other unpacked values are local checks. URL form:
`<baseUrl>/models/en-de/retrain_hr_fix_names_SCgGhxUPQ2WAECHLRtzrMg/exported/<file>`
with `baseUrl` from the registry snapshot.

Licence: MPL-2.0 is the repository licence; the registry has no per-file licence
field. Record it as a repository-level statement only, and re-check the terms
per model. Other language pairs are not verified in this card; their registry
entries must go through the same compressed/unpacked hash and limit checks.

## 6. Missing items

| Item | Owner |
|---|---|
| `whisper-cpp`/`tesseract`/`leptonica`/`llama-cpp` are in `nix/devShells.nix` and `nix/package.nix` since lai-7b, and Bergamot is imported on Linux x86_64 only; the missing item is installed-package/live proof | PKG-AI-04..14 |
| Bergamot itself has no nixpkgs package. Linux x86_64 compile/link and model-load proof is in section 9; aarch64, Windows and macOS are not done | PKG-AI-02 / packaging |
| No SSE2-compatible Bergamot/Int8 setup exists in the pinned revision. The shipped x86_64 Bergamot floor is SSE4.1 (Marian `-msse4.1`); the section 9 smoke records the translation result on SSE4.1 and refuses a result below it, but an SSE2-only host run is still a named missing capability | PKG-AI-02 / packaging |
| The package lane must prove the SSE4.1-only and SSE2-only Bergamot outcomes (CPUID/`lscpu` + probe result), not QSKIP them | PKG-AI-03 / packaging |
| Qwen 1.1 GB downloaded-byte hash; whisper base/small downloaded-byte hashes; other Mozilla pairs | model catalog cards |
| Per-file model terms for whisper, tessdata_fast and Mozilla models are repository-level only; no separate per-file grant was found | catalog review |
| Tesseract/Leptonica Windows and macOS source builds; Bergamot Windows/macOS toolchains and the macOS ARM SGEMM choice | packaging cards / PKG-AI-02 |
| `packaging-ci/packaging/common/ai-sources.json` and the source-build script are not created; the nix/CMake prefix recipe is in section 10 | follow-up packaging cards (PKG-AI-04/06/08/10/13) |
| No compile, runtime or inference evidence was produced by this card; it is a read-only dependency record | PKG-AI-02/03 and the feature cards |

## 7. Rejected alternatives

- **Ship the nixpkgs `whisper-cpp`/`llama-cpp` package outputs as the helpers.**
  Rejected: they build examples/servers, GPU-capable backends, OpenSSL support
  and dynamic CPU variants, and their closure is not the CPU-only artifact this
  contract requires.
- **Use `-march=native` or `/arch:AVX2`.** Rejected: the support baseline is
  x86-64/SSE2; a helper must not crash on an older CPU.
- **Build every ggml CPU variant and load one at runtime.** Not selected for the
  first helper: it adds per-CPU shared objects and a loader path across every
  package format. Revisit only with measured CPU cost and a package design.
- **Use distro Tesseract/Leptonica.** Rejected: unstable C++ ABI, uncontrolled
  libcurl/libarchive features, and a version pair that is not the reviewed one.
- **Treat a HF tag, `main`, or the Mozilla registry JSON as an immutable
  manifest.** Rejected: all are mutable; pin commits and measured per-file
  SHA-256 values.
- **Treat a repository licence as per-file model verification.** Rejected by the
  provenance rule; record the repository statement and the missing per-file
  terms explicitly.
- **Build Bergamot's default `BUILD_ARCH=native`.** Rejected: non-portable; use
  `x86-64` (and prove the aarch64 `armv8-a`/Ruy path before claiming it).
- **Call the Bergamot helper SSE2-compatible or override Marian's `-msse4.1`
  from the build command.** Rejected: Marian appends it in source for every
  non-native x86_64 build; removing it needs a reviewed patch, and intgemm's
  Int8 path still has SSSE3 as its own minimum.
- **Fetch cpuinfo from the Ruy archive.** Rejected: the GitHub archive does not
  contain submodules; fetch the pinned `pytorch/cpuinfo` commit separately.

## 8. Verification procedure

Re-checking an engine source record:

1. Resolve the tag/ref to its commit via the forge API; record both the tag object
   and the peeled commit when the tag is annotated.
2. Download the archive at the commit/tag and hash it; compare with the table.
3. In Nix, build the pinned attribute's source path only and compare its
   `fetchFromGitHub` SRI hash. Never update `flake.lock` to obtain a version.
4. Read the header at the pinned revision and record the actual load/run/cancel
   symbols before writing the adapter.
5. For each engine build, list every enabled `add_subdirectory` and check
   whether its source is in the archive or a gitlink; fetch every missing
   gitlink at its pinned commit. Ruy/cpuinfo is the worked example.
6. For ggml builds, set every option in section 2.1 explicitly; an ordinary
   build that relies on defaults is AVX2-class, not baseline, while a
   reproducible/cross build is baseline by accident of a different default.
7. For Bergamot, run the compiled probe on an SSE4.1-only host and on an
   SSE2-only host. Record the CPUID/`lscpu` and the unavailable result; do not
   convert the SSE2 lane into a skip.

Re-checking a model file:

1. Resolve the repository commit; list the file metadata at that revision.
2. Download the exact pinned URL through the same redirect hosts the downloader
   is allowed to use.
3. Hash the compressed bytes; for compressed models record the declared and
   measured unpacked size/hash; compare with the metadata.
4. Probe the installed file through the helper before exposing it. A hash or size
   mismatch, a missing file or a failed probe is `Unavailable`/`ModelIncompatible`;
   never a fallback to a different model or a cloud service.

## 9. Bergamot Linux x86_64 proof (PKG-AI-02)

**Decision.** The initial Linux x86_64 lane is proven with the exact Bergamot
revision from section 3.4 through two registered tests in
`tests/ai/bergamot-smoke/`. The build vehicle is the nixpkgs pin's
`translatelocally` derivation, which vendors that revision as a submodule and
builds it with `-DBUILD_ARCH=x86-64`. This is a proof vehicle only: the shipped
engine remains the project's own `lightning-ai-bergamot` helper with the framed
stdio protocol. `translateLocally` is not linked into the GUI and is not a
fallback engine.

**Exact source identity.**

| Record | Value |
|---|---|
| flake.lock nixpkgs | `44a91898084f46797b5fac650c7e8c9ac38c43d4` |
| nixpkgs attribute | `translatelocally` 0-unstable-2024-05-12 |
| translateLocally revision | `27771d884d3607cf6331da16b15e27aba819573d` |
| `3rd_party/bergamot-translator` gitlink | `9271618ebbdc5d21ac4dc4df9e72beb7ce644774` (matches section 3.4) |
| build arch flag | `-DBUILD_ARCH=x86-64` (nixpkgs package default) |
| compile/link test | `bergamot-source-build`: verifies the dev shell's from-source build log and engine path |

The dev shell adds a distinct derivation attribute
(`LIGHTNING_BERGAMOT_PROOF=1`) to the nixpkgs `translatelocally` recipe. That
changes the output path, so Nix cannot substitute the `cache.nixos.org` copy and
must compile the pinned source on the runner with `-DBUILD_ARCH=x86-64`. The
`bergamot-source-build` test then requires the `translateLocally` on `PATH` to be
inside that store path and reads the derivation's build log through `nix log`,
failing unless it contains compiler lines. This is a fresh runner compile, not a
cache run. Store paths observed at this pin are recorded in the test environment;
the source path used for the API hashes is the same immutable fetch
(`/nix/store/71m3k6cn4pjvspj3gac8j6n24irmk5lb-source` at this evaluation).

The smoke also hashes six public API files under
`3rd_party/bergamot-translator/src/translator/` (`service.h`, `service.cpp`,
`translation_model.h`, `request.h`, `response.h`, `parser.h`); their expected
SHA-256 values are in `tests/ai/bergamot-smoke/model-provenance.json`. A source
tree that does not hash to those values is rejected before the engine runs.

**Public service/model API read at the pin.** `BlockingService::translateMultiple`
and `AsyncService::translate` take a `std::shared_ptr<TranslationModel>`, source
text and a `ResponseOptions`; `Response` exposes the target text and annotations.
`TranslationModel` is built from a Marian YAML/JSON config that names the model,
vocabs and shortlist. The pinned API has `AsyncService::clear()`, which clears
pending requests only; it has no per-request cancel and its destructor joins the
worker threads. Therefore the helper's cancel strategy is process-level:
terminate the isolated child, wait for exit within the caller's budget, and drop
any late output by generation/operation id. The smoke proves SIGTERM exits within
10 s on a large input and that no result is accepted from that process.

**Model provenance.** The smoke uses the nixpkgs `translatelocally-models.fr-en-tiny`
model (`nixpkgs` attribute, `fr-en-tiny` tarball). It is a real Bergamot model,
not a fake engine output; the input text is the synthetic fixture.

| Record | Value |
|---|---|
| URL | `https://data.statmt.org/bergamot/models/fren/fren.student.tiny11.v1.dccea16d03c0a389.tar.gz` |
| compressed bytes / SHA-256 | 17819692 / `dccea16d03c0a3897b4ce085db676ae4bb2777f7e2b1755c04c0f92efa894b01` |
| licence | CC-BY-SA-4.0 (`catalog-entry.yml`) |
| short name / type | `fr-en-tiny` / `tiny` |
| config | `config.intgemm8bitalpha.yml`, `gemm-precision: int8shiftAlphaAll`, `beam-size: 1` |
| vocab / shortlist | `vocab.fren.spm` (source and target), `lex.s2t.bin` |
| model file | `model.intgemm.alphas.bin` |

The test verifies every file and size before loading; the per-file SHA-256 values
are in `model-provenance.json`. A model that does not match is a failed smoke,
never a substitute model.

**CPU contract.** The Marian source appends `-msse4.1` to the x86-64 build, so
SSE4.1 is the runtime floor (section 3.4.1). The smoke checks `/proc/cpuinfo`
before launching the engine and fails the proof when the runner lacks
`sse4_1`. On the SSE4.1 runner it requires the exact translation
`Bonjour` -> `Hello`. CTest registers this proof in the pinned dev shell.

**Lanes.** Only Linux x86_64 is executed here. Windows, macOS and ARM64 are
NOT RUN: this environment has no such builder, and they belong to the follow-up
`PKG-AI-08`/`PKG-AI-10` cards. macOS ARM's default Accelerate SGEMM choice and
the Windows MinGW/MSVC `CMAKE_SYSTEM_PROCESSOR` behaviour are still unproven
(section 6). No result from this lane is evidence for another one.

**Rejected alternatives.**

- **Hand-build a Bergamot/Marian derivation from the section 3.4 closure in this
  card.** Rejected: the full closure needs a new derivation and repeated
  iteration this card cannot execute locally; the locked nixpkgs derivation
  already builds the exact revision and is verified with `--rebuild`.
- **Use the cached `translatelocally` output without rebuilding.** Rejected: it
  proves runtime, not compile/link on the runner.
- **Ship `translateLocally` as the translation helper.** Rejected: it is a GUI
  application, not the bounded binary-stdio helper; it has no job/operation
  identity or generation-scoped result rejection.
- **Cancel inside Bergamot.** Rejected: the pinned API has only `clear()` for
  pending requests; an in-flight batch cannot be cancelled, so cancellation is
  process termination.
- **Use the archived `firefox-translations-models` repository as the model
  source.** Rejected in section 5.4; the registry entry is mutable and the file
  bytes must be pinned by the measured hash.
- **Fall back to an SSE2 kernel, another model or a cloud service when the CPU
  or model is unavailable.** Rejected: the honest state is translation
  unavailable; no automatic fallback.

## 10. Bergamot library install prefix (PKG-AI-03)

**Decision.** `nix/bergamot.nix` builds one installed prefix from the same
pinned source record as section 9: nixpkgs `translatelocally`
`27771d884d3607cf6331da16b15e27aba819573d`, whose
`3rd_party/bergamot-translator` gitlink is Bergamot
`9271618ebbdc5d21ac4dc4df9e72beb7ce644774`. The application recipe is the build
vehicle only. The GUI still links no engine; the prefix exists for the
`lightning-ai-bergamot` helper (`lai-6b`).

**Installed layout.**

| Path | Contents |
|---|---|
| `include/bergamot/tree/` | Headers and the few implementation units a header embeds (`spdlog/details/format.cc`, `threadsafe_batching_pool.cpp`), mirroring the pinned include roots. |
| `include/bergamot/build/` | Generated headers from the build tree. |
| `lib/*.a` | Every static archive the pinned build produced (`bergamot-translator`, `marian`, `ssplit`, `sentencepiece`, `intgemm`, …). |
| `lib/libbergamot.a` | GNU ld script grouping those archives in order-independent form, plus the recorded external libraries. |
| `share/bergamot/include-dirs.txt` | Include roots, relative to the prefix. |
| `share/bergamot/runtime-lib-dirs.txt` | Absolute runtime library directories for the rpath. |

The archive list is the build tree's actual output, not a hand-written list.
The include list is the pinned build's public target interface: the Bergamot
root and `src`, the marian roots its headers include, and the ssplit root, in
the order the build used them. Naming them explicitly keeps a same-named header
(such as `translator/logging.h`) from resolving into an unrelated third-party
tree. Generated headers come from the matching build paths. No source checkout
is read at link time.

**External libraries.** The static archives leave these symbols to the
consumer; the prefix records them and the ld script names them:
BLAS/CBLAS (`pkgs.blas`), PCRE2 (`pkgs.pcre2`), and tcmalloc
(`pkgs.gperftools`, `libtcmalloc_minimal`). They are declared build inputs, not
system packages. They remain dynamic at runtime; a package that needs a fully
static helper must record that separately.

**CMake consumption.** `cmake/FindBergamot.cmake` exposes
`Bergamot::bergamot` with the recorded include dirs, library and rpath.
`find_package(Bergamot REQUIRED)` (the `-DBERGAMOT=ON` path) fails with the
standard missing-package error when the prefix is absent.
`find_package(Bergamot QUIET)` (the `AUTO` path) leaves `Bergamot_FOUND` false
and is not an error; the caller then omits the translation helper. Adapter code
must not treat absence as a translation result.

**Evidence.** `bergamot-link-smoke` (Linux x86_64, in the locked dev shell)
configures both modes, compiles and links a small example against the installed
prefix only, and runs a real `Bonjour` -> `Hello` translation through
`BlockingService`. Other targets are NOT RUN: Windows, macOS and ARM64 recipes
are owned by the follow-up package cards (PKG-AI-04/06/08/10/13), and no result here is evidence for them.

**Not in this card.** `packaging-ci/packaging/common/ai-sources.json` and
`packaging-ci/scripts/build-ai-dependencies.sh` stay with the follow-up package
cards (PKG-AI-04/06/08/10/13). They must record the source closure and the same prefix layout per
target, drive this recipe (or an equivalent source build), verify the installed
bytes, keep model files and the Lightning runtime adapter out of the library
prefix, and run the equivalent compile/link/run gate on each target they claim.
