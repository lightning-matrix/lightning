#!/usr/bin/env bash
# tests.sh KIND SHARD SHARDS, run inside the nixos/nix image from the checkout.
set -eo pipefail
kind=$1 shard=$2 shards=$3
export NIX_CONFIG="experimental-features = nix-command flakes"
export CCACHE_DIR=$PWD/.ci-ccache CCACHE_BASEDIR=$PWD CCACHE_NOHASHDIR=true CCACHE_MAXSIZE=350M
export SCCACHE_DIR=$PWD/.ci-sccache SCCACHE_CACHE_SIZE=250M CARGO_HOME=$PWD/.ci-cargo
export CARGO_PROFILE_DEV_DEBUG=0 CARGO_INCREMENTAL=0
git config --global --add safe.directory '*'
mkdir -p out
jobs=$(nproc)

if [ "$kind" != nonrust ]; then
  nix develop -c cargo fetch --locked --manifest-path rust/Cargo.toml
fi
if [ "$kind" = cargo ]; then
  rc=0
  nix develop -c cargo test --manifest-path rust/Cargo.toml -j"$jobs" >out/cargo.log 2>&1 || rc=$?
  grep -E '^test result|FAILED|panicked|^error' out/cargo.log | head -60 || true
  tail -5 out/cargo.log
  test "$rc" = 0
  grep -qE '^test result: ok\. [1-9][0-9]* passed' out/cargo.log
  exit
fi

opts=()
case $kind in
  rust) opts=(-DENABLE_RUST_SDK_BACKEND=ON) ;;
  nonrust) ;;
  nowebrtc) opts=(-DENABLE_RUST_SDK_BACKEND=ON -DLIGHTNING_ENABLE_WEBRTC=OFF -DLIGHTNING_ENABLE_UPDATER=OFF) ;;
  *) echo "unknown kind $kind"; exit 2 ;;
esac
if [ "$kind" != nonrust ]; then
  RUSTC_WRAPPER=$(nix build --no-link --print-out-paths --inputs-from . nixpkgs#sccache)/bin/sccache
  export RUSTC_WRAPPER
fi
nix develop -c cmake -S . -B build-test -G Ninja "${opts[@]}" -DCMAKE_CXX_FLAGS=-g0 -DCMAKE_C_FLAGS=-g0 \
  "-DCMAKE_EXE_LINKER_FLAGS=-Wl,--strip-all" -DCMAKE_JOB_POOLS=lk=3 -DCMAKE_JOB_POOL_LINK=lk >out/configure.log 2>&1 || { tail -40 out/configure.log; exit 1; }

# This shard's tests: every SHARDS-th one of those the regex file selects.
filter=$(cat .github/ci/tests-regex.txt)
nix develop -c ctest --test-dir build-test -N ${filter:+-R "$filter"} >out/ctest-all.txt
grep -oE '^ *Test +#[0-9]+: .*' out/ctest-all.txt | sed -E 's/^ *Test +#[0-9]+: //' |
  awk -v s="$shard" -v n="$shards" 'NR % n == s % n' >out/shard-tests.txt
echo "shard $shard/$shards: $(wc -l <out/shard-tests.txt) of $(grep -cE '^ *Test +#' out/ctest-all.txt) tests"
test -s out/shard-tests.txt
CTEST_REGEX="^($(sed -E 's/[].[^$*+?(){}|\\]/\\&/g' out/shard-tests.txt | paste -sd '|'))\$"
export CTEST_REGEX

source .github/ci/focus.sh
resolve_focus_targets
mapfile -t targets <out/focus-targets.txt
test "${#targets[@]}" -gt 0
if [ "$shard" = 1 ]; then targets+=(lightning-matrix); fi
echo "${#targets[@]} targets"
nix develop -c ccache -z >/dev/null
df -h .
rc=0
nix develop -c cmake --build build-test -j"$jobs" --target "${targets[@]}" -- -k 0 >out/build.log 2>&1 || rc=$?
df -h .
nix develop -c ccache -s
if [ "$rc" != 0 ]; then
  grep -E -A25 '^FAILED:|error:' out/build.log | head -200
  echo "build failed ($rc)"
fi
if [ "$kind" = nowebrtc ]; then exit "$rc"; fi

find build-test -type f \( -path '*/CMakeFiles/*.dir/*.o' -o -name '*.dwo' \) -delete
source .github/ci/qt-env.sh
nix develop -c ctest --test-dir build-test -N -R "$CTEST_REGEX" >out/ctest-registered.txt
CTEST_LOG=out/ctest.log CTEST_RC=0
nix develop -c dbus-run-session -- ctest --test-dir build-test -R "$CTEST_REGEX" -j3 --timeout 1200 \
  --repeat until-pass:2 --output-junit "$PWD/out/ctest.xml" --output-on-failure >"$CTEST_LOG" 2>&1 || CTEST_RC=$?
tail -40 "$CTEST_LOG"
source .github/ci/gate.sh
exit "$rc"
