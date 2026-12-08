#!/usr/bin/env bash
# Offline proof for the pinned Automerge source (rust/tests/automerge_contract.rs).
#
# Builds a fixture crate from the versions already pinned in rust/Cargo.lock
# using only a vendored source directory and a fresh CARGO_HOME, runs the three
# smoke cases, then proves Cargo itself refuses a missing source or checksum.
# It also records the shipping feature trees, the active flate2 backend in each
# shipping configuration, the configured build's staticlib versus an equivalent
# baseline, and a like-for-like release comparison using the real package lane.
#
# Requires: cargo, bash and a CARGO_HOME whose cache was populated by
# `cargo fetch --locked` for rust/Cargo.lock (the CI test jobs do that). The
# configured-build comparison additionally needs the CMake-supplied artifact
# path, profile and features; without them that section is reported as
# unavailable and the rest of the proof still runs.
set -Eeuo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../../.." && pwd)
main_lock="$repo/rust/Cargo.lock"
main_home=${CARGO_HOME:-$HOME/.cargo}
cargo_bin=${LIGHTNING_CONTRACT_CARGO:-cargo}
rustc_bin=${LIGHTNING_CONTRACT_RUSTC:-rustc}
work=$(mktemp -d "${TMPDIR:-/tmp}/lightning-offline.XXXXXX")
out_dir=${LIGHTNING_CONTRACT_REPORT_DIR:-${CI_PROJECT_DIR:-$work}/out}
trap 'rm -rf "$work"' EXIT
mkdir -p "$out_dir"
report="$work/report.txt"
: >"$report"

if [ -n "${LIGHTNING_CONTRACT_RUSTC:-}" ]; then
    export RUSTC="$LIGHTNING_CONTRACT_RUSTC"
fi

say() { printf '%s\n' "$*" | tee -a "$report"; }
fail() {
    printf 'FAIL: %s\n' "$*" >&2
    for log in "$work"/*.log; do
        [ -s "$log" ] || continue
        printf -- '--- %s (tail) ---\n' "$log" >&2
        tail -40 "$log" >&2
    done
    exit 1
}

size_of() { wc -c < "$1" | tr -d '[:space:]'; }

# In-place edit without GNU sed -i.
sed_edit() { # expression file
    sed "$1" "$2" > "$2.tmp"
    mv "$2.tmp" "$2"
}

largest_file() { # glob
    local best=0 file bytes
    for file in "$@"; do
        [ -f "$file" ] || continue
        bytes=$(size_of "$file")
        [ "$bytes" -gt "$best" ] && best=$bytes
    done
    printf '%s' "$best"
}

# Print "name<TAB>version<TAB>checksum" for every package in a Cargo.lock.
triples() {
    awk '
        function emit() { if (n != "") print n "\t" v "\t" c }
        /^\[\[package\]\]/ { emit(); n = ""; v = ""; c = "" }
        /^name = "/ { n = $0; sub(/^name = "/, "", n); sub(/"$/, "", n) }
        /^version = "/ { v = $0; sub(/^version = "/, "", v); sub(/"$/, "", v) }
        /^checksum = "/ { c = $0; sub(/^checksum = "/, "", c); sub(/"$/, "", c) }
        END { emit() }
    ' "$1" | sort
}

# The real package lane without the Automerge dependency: same crate sources,
# the current lock is pruned offline, and the result must be reproducible.
make_baseline() {
    base="$work/production-baseline"
    mkdir -p "$base"
    cp -a "$repo/rust/src" "$base/src"
    cp "$repo/rust/Cargo.toml" "$base/Cargo.toml"
    cp "$repo/rust/Cargo.lock" "$base/Cargo.lock"
    ln -s "$repo/rust/patched" "$base/patched"
    ln -s "$repo/third_party" "$work/third_party"
    sed_edit '/^# Collaborative documents (D19):/,/^automerge = /d' "$base/Cargo.toml"
    sed_edit '/^\[dev-dependencies\]$/,/^$/d' "$base/Cargo.toml"
    sed_edit "s#path = \"patched/#path = \"$repo/rust/patched/#g; s#path = \"../third_party/#path = \"$repo/third_party/#g" "$base/Cargo.toml"
    if grep -q '^automerge' "$base/Cargo.toml"; then
        fail "could not remove the Automerge dependency from the baseline manifest"
    fi
    CARGO_HOME="$main_home" "$cargo_bin" metadata --offline \
        --manifest-path "$base/Cargo.toml" --format-version 1 \
        >"$work/baseline-lock.log" 2>&1 ||
        fail "offline baseline lock update"
    CARGO_HOME="$main_home" "$cargo_bin" metadata --offline --locked \
        --manifest-path "$base/Cargo.toml" --format-version 1 \
        >>"$work/baseline-lock.log" 2>&1 ||
        fail "baseline lock is not reproducible"
}

if [ -n "${LIGHTNING_CONTRACT_REPORT_DIR:-}" ] && [ -n "${LIGHTNING_CONTRACT_BUILD_DIR:-}" ]; then
    case "$out_dir" in
        "$LIGHTNING_CONTRACT_BUILD_DIR"/*)
            say "report directory: $out_dir (inside the build tree)" ;;
        *)
            say "report directory override: $out_dir (outside the build tree)" ;;
    esac
fi

# 1. The committed fixture lock must mirror rust/Cargo.lock exactly, so the
#    vendored run uses the same sources as the application build.
mkdir -p "$work/crate"
cp "$here/Cargo.toml" "$here/Cargo.lock" "$work/crate/"
cp "$repo/rust/tests/automerge_contract.rs" "$work/crate/automerge_contract.rs"
triples "$main_lock" >"$work/main.triples"
triples "$work/crate/Cargo.lock" >"$work/fixture.triples"
awk -F "$(printf '\t')" '
    NR == FNR { pinned[$1 "\t" $2] = $3; next }
    {
        if (pinned[$1 "\t" $2] != $3) {
            print "fixture package differs from rust/Cargo.lock: " $1 " " $2
            bad = 1
        }
    }
    END { if (bad) exit 1; print "fixture mirrors rust/Cargo.lock" }
' "$work/main.triples" "$work/fixture.triples" >"$work/mirror.txt" ||
    fail "fixture lock does not mirror rust/Cargo.lock"
cat "$work/mirror.txt" | tee -a "$report"
awk -F "$(printf '\t')" '$1 == "automerge" && $2 == "0.12.0" { found = 1 } END { exit !found }' \
    "$work/main.triples" || fail "rust/Cargo.lock does not pin automerge 0.12.0"
say "rust/Cargo.lock pins automerge 0.12.0; fixture uses the same checksum"

# 2. Vendor the fixture from the real cache, then run it with a fresh Cargo
#    home that can only see the vendored directory.
mkdir -p "$work/vendor"
CARGO_HOME="$main_home" "$cargo_bin" vendor --offline --locked \
    --manifest-path "$work/crate/Cargo.toml" "$work/vendor" \
    >"$work/vendor-config.toml" 2>"$work/vendor.log" ||
    fail "cargo vendor --offline --locked"
grep -q '^directory = ' "$work/vendor-config.toml" ||
    fail "cargo vendor printed no source replacement"
automerge_vendor=""
for candidate in "$work/vendor"/automerge "$work/vendor"/automerge-*; do
    if [ -d "$candidate" ]; then
        automerge_vendor=$candidate
        break
    fi
done
[ -n "$automerge_vendor" ] || fail "cargo vendor produced no automerge source"
automerge_dir=$(basename "$automerge_vendor")

run_vendored() { # vendor home target log
    local vendor=$1 home=$2 target=$3 log=$4
    rm -rf "$home" "$target"
    mkdir -p "$home"
    sed "s#^directory = .*#directory = \"$vendor\"#" \
        "$work/vendor-config.toml" >"$home/config.toml"
    CARGO_HOME="$home" CARGO_TARGET_DIR="$target" CARGO_NET_OFFLINE=true \
        CARGO_PROFILE_TEST_DEBUG=0 CARGO_INCREMENTAL=0 \
        "$cargo_bin" test --offline --locked --manifest-path "$work/crate/Cargo.toml" \
        --test automerge_contract -- --test-threads=1 >"$log" 2>&1
}

run_vendored "$work/vendor" "$work/home" "$work/target" "$work/smoke.log" ||
    fail "vendored offline smoke"
grep -q 'test result: ok\. 3 passed' "$work/smoke.log" ||
    fail "expected 3 passing smoke cases"
for case in automerge_contract_utf16_indices_and_cursors \
            automerge_contract_two_replica_merge_and_named_heads \
            automerge_contract_change_transport_roundtrip; do
    grep -q "^test $case \.\.\. ok" "$work/smoke.log" ||
        fail "smoke case $case did not pass"
done
say "offline smoke: 3 passed with vendored sources, fresh CARGO_HOME, --offline --locked"
rm -rf "$work/target"

# 3. Negative controls: Cargo, not the fixture network, must reject the source.
cp -a "$work/vendor" "$work/vendor-missing"
rm -rf "$work/vendor-missing/$automerge_dir"
if run_vendored "$work/vendor-missing" "$work/home-missing" \
    "$work/target-missing" "$work/missing.log"; then
    fail "cargo accepted a vendor tree without the Automerge source"
fi
grep -qi 'automerge' "$work/missing.log" ||
    fail "missing-source failure does not name automerge"
say "negative: removing the Automerge source makes Cargo fail"
rm -rf "$work/vendor-missing" "$work/target-missing"

cp -a "$work/vendor" "$work/vendor-bad"
checksum_file="$work/vendor-bad/$automerge_dir/.cargo-checksum.json"
sed -E 's/"package": ?"[0-9a-f]{64}"/"package":"0000000000000000000000000000000000000000000000000000000000000000"/' \
    "$checksum_file" > "$checksum_file.tmp"
mv "$checksum_file.tmp" "$checksum_file"
grep -q '0000000000000000' "$checksum_file" ||
    fail "could not rewrite the vendored Automerge checksum"
if run_vendored "$work/vendor-bad" "$work/home-bad" \
    "$work/target-bad" "$work/bad-checksum.log"; then
    fail "cargo accepted a vendor tree with a changed Automerge checksum"
fi
grep -qi 'checksum' "$work/bad-checksum.log" ||
    fail "checksum failure does not report a checksum problem"
say "negative: changing the Automerge checksum makes Cargo fail"
rm -rf "$work/vendor-bad" "$work/target-bad"

# 4. Shipping feature trees, dev-dependency activation excluded. The two
#    production configurations are the CMake default (deepfilternet on) and
#    -DLIGHTNING_ENABLE_DEEPFILTERNET=OFF (--no-default-features).
for cfg in default no-default-features; do
    flags=()
    [ "$cfg" = no-default-features ] && flags=(--no-default-features)
    tree="$work/flate2-$cfg.txt"
    CARGO_HOME="$main_home" "$cargo_bin" tree --offline --locked \
        --edges normal,build,features -i flate2 "${flags[@]}" \
        --manifest-path "$repo/rust/Cargo.toml" >"$tree" 2>"$tree.err" ||
        fail "cargo tree -i flate2 for $cfg"
    grep -q 'flate2 feature "zlib-rs"' "$tree" ||
        fail "$cfg: automerge's zlib-rs feature is not active"
    grep -q 'flate2 feature "rust_backend"' "$tree" ||
        fail "$cfg: the default rust_backend is not active"
    grep -q 'automerge v0.12.0' "$tree" ||
        fail "$cfg: automerge is missing from the shipping tree"
    grep -q 'compression-codecs' "$tree" ||
        fail "$cfg: reqwest's compression-codecs path is missing"
    if grep -q '\[dev-dependencies\]' "$tree"; then
        fail "$cfg: dev dependencies leaked into the shipping tree"
    fi
    if [ "$cfg" = no-default-features ]; then
        if grep -q 'deep_filter' "$tree"; then
            fail "$cfg: DeepFilterNet is present with --no-default-features"
        fi
    else
        grep -q 'deep_filter' "$tree" ||
            fail "$cfg: DeepFilterNet is missing from the default tree"
    fi
    features=$(grep -o 'flate2 feature "[^"]*"' "$tree" | sort -u | tr '\n' ' ')
    say "shipping $cfg: $features"
done

cargo_version=$("$cargo_bin" --version 2>/dev/null || echo unknown)
rustc_version=$("$rustc_bin" --version 2>/dev/null || echo unknown)
say "toolchain: $cargo_version; $rustc_version"

added_bytes=0
for name in automerge hex hexane itertools leb128 sha2 digest block-buffer \
            crypto-common const-oid hybrid-array smol_str zlib-rs borsh; do
    dir="$work/vendor/$name"
    [ -d "$dir" ] || fail "vendored Automerge lane is missing $name"
    added_bytes=$((added_bytes + $(du -sk "$dir" | awk '{print $1 * 1024}')))
done
say "source-vendor footprint (not an artifact/package size): 14 crates, $added_bytes bytes"

# Sections 5 and 6 build the real package lane twice (release LTO) and take
# several minutes, so they run only on explicit opt-in.
if [ "${LIGHTNING_CONTRACT_MEASURE_SIZE:-}" = 1 ]; then
    make_baseline

    # 5. The configured build's real staticlib versus the same package minus
    #    Automerge, using the CMake-supplied path, profile, features and compiler.
    #    If the configured build cannot support the comparison, say so and keep
    #    this evidence separate from the release lane below.
    final_staticlib=${LIGHTNING_CONTRACT_FINAL_STATICLIB:-}
    profile=${LIGHTNING_CONTRACT_PROFILE:-}
    feature_string=${LIGHTNING_CONTRACT_FEATURES:-}
    build_dir=${LIGHTNING_CONTRACT_BUILD_DIR:-}
    source_dir=${LIGHTNING_CONTRACT_SOURCE_DIR:-$repo}
    configured_reason=""
    if [ -z "$final_staticlib" ]; then
        configured_reason="CMake did not supply the staticlib path"
    elif [ ! -f "$final_staticlib" ]; then
        fail "configured staticlib is missing: $final_staticlib"
    elif [ -z "$profile" ] || { [ "$profile" != debug ] && [ "$profile" != release ]; }; then
        configured_reason="unknown cargo profile '$profile'"
    elif [ -z "$build_dir" ] || [ "$build_dir" = "$source_dir" ]; then
        configured_reason="in-source or unknown build directory"
    elif [ "${final_staticlib#"$build_dir"/}" = "$final_staticlib" ]; then
        configured_reason="staticlib is outside the build directory"
    fi
    if [ -n "$configured_reason" ]; then
        say "configured comparison unavailable: $configured_reason"
    else
        profile_flag=()
        [ "$profile" = release ] && profile_flag=(--release)
        feature_args=()
        if [ -n "$feature_string" ]; then
            read -r -a feature_args <<<"$feature_string"
        fi
        CARGO_HOME="$main_home" CARGO_TARGET_DIR="$work/configured-baseline-target" \
            "$cargo_bin" build --offline --locked "${profile_flag[@]}" \
            "${feature_args[@]}" --lib --manifest-path "$base/Cargo.toml" \
            >"$work/configured-baseline-build.log" 2>&1 ||
            fail "configured baseline build"
        baseline_staticlib="$work/configured-baseline-target/$profile/libmatrix_client_rust.a"
        [ -f "$baseline_staticlib" ] || fail "configured baseline staticlib was not produced"
        baseline_bytes=$(size_of "$baseline_staticlib")
        final_bytes=$(size_of "$final_staticlib")
        say "configured staticlib: profile=$profile features='$feature_string' build_dir=$build_dir out_of_tree=yes"
        say "configured staticlib: baseline=$baseline_bytes bytes final=$final_bytes bytes delta=$((final_bytes - baseline_bytes)) bytes"
        say "configured staticlib paths: baseline=$baseline_staticlib final=$final_staticlib"
    fi

    # 6. Like-for-like release measurement using the real package lane: the release
    #    archive that the package links, baseline versus final, with the shipping
    #    release profile. Source-vendor footprint is reported separately.
    release_env=(CARGO_PROFILE_RELEASE_LTO=thin CARGO_PROFILE_RELEASE_CODEGEN_UNITS=16)
    release_target="$work/release-target"
    env "${release_env[@]}" CARGO_HOME="$main_home" CARGO_TARGET_DIR="$release_target" \
        "$cargo_bin" build --release --offline --locked --lib \
        --manifest-path "$repo/rust/Cargo.toml" >"$work/release-final-build.log" 2>&1 ||
        fail "release final build"
    cp "$release_target/release/libmatrix_client_rust.a" "$work/release-final.a"
    env "${release_env[@]}" CARGO_HOME="$main_home" CARGO_TARGET_DIR="$release_target" \
        "$cargo_bin" build --release --offline --locked --lib \
        --manifest-path "$base/Cargo.toml" >"$work/release-baseline-build.log" 2>&1 ||
        fail "release baseline build"
    cp "$release_target/release/libmatrix_client_rust.a" "$work/release-baseline.a"
    release_baseline=$(size_of "$work/release-baseline.a")
    release_final=$(size_of "$work/release-final.a")
    say "release artifact: profile=release lto=thin codegen_units=16 features=default (deepfilternet)"
    say "release artifact: baseline=$release_baseline bytes final=$release_final bytes delta=$((release_final - release_baseline)) bytes"

    final_packages=$(grep -c '^source = "registry' "$main_lock")
    baseline_packages=$(grep -c '^source = "registry' "$base/Cargo.lock")
    say "package set: registry crates baseline=$baseline_packages final=$final_packages"
else
    say "size comparison skipped (set LIGHTNING_CONTRACT_MEASURE_SIZE=1)"
fi

test_binary=$(largest_file "$work/target/debug/deps"/automerge_contract-*)
automerge_rlib=$(largest_file "$work/target/debug/deps"/libautomerge-*.rlib)
say "proof artifacts: automerge_contract test binary=${test_binary:-unknown} bytes libautomerge rlib=${automerge_rlib:-unknown} bytes"

cp "$report" "$out_dir/automerge-offline-contract.txt"
[ -f "$out_dir/automerge-offline-contract.txt" ] || fail "report was not written"
cat "$report"
