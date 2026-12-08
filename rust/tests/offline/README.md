# Offline Automerge contract

`run.sh` proves that the pinned Automerge source builds and passes its smoke
cases with no network, using a vendored source tree and a fresh `CARGO_HOME`:

```sh
cargo fetch --locked --manifest-path rust/Cargo.toml   # once, online
bash rust/tests/offline/run.sh
```

The committed fixture lock mirrors `rust/Cargo.lock`; the script asserts every
fixture package matches that lock exactly. It vendors the fixture, writes a
`CARGO_HOME` whose only source is the vendored directory, and runs `cargo test
--offline --locked --test automerge_contract` there. Isolated copies with the
Automerge directory removed or its checksum changed must make Cargo itself fail.

It records the two shipping feature trees (default features and
`--no-default-features`, the CMake DeepFilterNet-off configuration) with normal
and build edges only, so dev-dependency activation cannot decide the flate2
backend. Every shipping configuration must show flate2's `zlib-rs` and
`rust_backend` features, and `--no-default-features` must drop DeepFilterNet.

The size measurements are opt-in. Without `LIGHTNING_CONTRACT_MEASURE_SIZE=1`
the run prints `size comparison skipped (set LIGHTNING_CONTRACT_MEASURE_SIZE=1)`
and stops after the offline, negative, feature-tree, toolchain and source-vendor
checks. With the variable set, the CTest registration's environment supplies the
configured build's actual staticlib path, cargo and rustc, profile, feature
flags, source/build directories and report directory; the script builds the
same package minus Automerge with the same profile, features and compiler and
records both byte counts. When that build is not out-of-tree it records
`configured comparison unavailable: <reason>` and continues. A separate
like-for-like release measurement builds the real package lane (the repository
manifest and lock) and its Automerge-free baseline in the shipping release
profile (`lto=thin`, `codegen-units=16`, default features).

Measured in pipeline 3132000786 (SHA `bb668990`, cargo 1.98.0, rustc 1.98.1):

| Lane | Baseline | Final | Delta |
|---|---:|---:|---:|
| configured staticlib (debug, default features) | 2,461,220,300 B | 2,462,542,420 B | +1,322,120 B |
| release archive (`lto=thin`, `codegen-units=16`) | 1,223,711,154 B | 1,224,402,992 B | +691,838 B |

Registry crates: 528 baseline to 542 final. The source-vendor footprint
(14 crates, 6,545,207 B apparent size in that run) is source bytes, not an
artifact size; the default path reports the portable `du -sk` value.

Reproduce with:

```sh
LIGHTNING_CONTRACT_MEASURE_SIZE=1 ctest --test-dir build-test \
    -R '^automerge-offline-contract$' --output-on-failure
```

CI registers it as the `automerge-offline-contract` CTest test when the Rust
backend, cargo, rustc, bash and the fixture files are all present. The CMake
registration passes `LIGHTNING_CONTRACT_REPORT_DIR` through the test's CTest
environment; `run.sh` honours that variable and writes
`<report-dir>/automerge-offline-contract.txt`. The CMake default is
`${CMAKE_BINARY_DIR}/automerge-offline-contract` (inside the build tree); only
when the variable is unset does the script fall back to `CI_PROJECT_DIR/out`
(and then to its temporary work directory). The default proof path uses only
portable `/bin/sh` text utilities through bash; the opt-in size lane may use
GNU-specific build tools.
