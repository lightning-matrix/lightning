#!/usr/bin/env bash
# Source1 of packaging-ci/packaging/fedora/lightning-matrix.spec: the crates of
# rust/Cargo.lock that a Linux build uses. Crates for other systems or for
# features Fedora leaves off (openssl-src, the windows_* import libraries, ...)
# become empty stubs, and prebuilt files in the remaining crates are removed.
#
#   make-fedora-vendor-tarball.sh <output directory>
#
# Works in a git checkout and in an unpacked release archive, and gives the same
# bytes for the same source and the same cargo and cargo-vendor-filterer. Needs
# network and, on Fedora: cargo cargo-vendor-filterer python3 tar xz
set -Eeuo pipefail
umask 022
export LC_ALL=C TZ=UTC

OUTDIR="${1:?usage: make-fedora-vendor-tarball.sh <output directory>}"
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
TOP="$(cd -- "$SCRIPT_DIR/../.." && pwd)"
LOCK="$TOP/rust/Cargo.lock"

# The bundled SQLCipher needs more crates than the system one, so one tarball
# serves both settings of the spec.
FEATURES=bundled-sqlcipher
PLATFORMS=(x86_64 aarch64 powerpc64le s390x)

# Crate and path. Every entry must still match a locked crate.
EXCLUDE=(
    'aws-lc-sys builder/prebuilt-nasm'       # Windows objects
    'ring pregenerated'                      # Windows objects; ring is not built
    'vcpkg test-data'                        # empty .dll/.lib/.a test files
    'libsqlite3-sys sqlite3'                 # plain SQLite, not the SQLCipher used
    'sqlcipher-src sqlcipher/libtomcrypt'    # OpenSSL is used instead
)

for tool in cargo cargo-vendor-filterer python3 tar xz; do
    command -v "$tool" >/dev/null || { printf 'missing tool: %s\n' "$tool" >&2; exit 1; }
done

version="$(sed -n 's/^version = "\([0-9][0-9.]*\)"$/\1/p' "$TOP/rust/Cargo.toml" | head -n1)"
[[ -n "$version" ]] || { printf 'no version in rust/Cargo.toml\n' >&2; exit 1; }

# The commit time; the files of a GitHub archive carry it as their mtime.
if [[ -z "${SOURCE_DATE_EPOCH:-}" ]]; then
    if [[ -e "$TOP/.git" ]]; then
        SOURCE_DATE_EPOCH="$(git -c "safe.directory=$TOP" -C "$TOP" log -1 --format=%ct)"
    else
        SOURCE_DATE_EPOCH="$(stat -c %Y "$LOCK")"
    fi
fi
export SOURCE_DATE_EPOCH

locked_versions() { # crate
    awk -v want="\"$1\"" '
        /^\[\[package\]\]/ { name = "" }
        $1 == "name" { name = $3 }
        $1 == "version" && name == want { gsub(/"/, "", $3); print $3 }' "$LOCK"
}

mkdir -p "$OUTDIR"
OUTDIR="$(cd -- "$OUTDIR" && pwd)"
work="$(mktemp -d "$OUTDIR/.vendor.XXXXXX")"
trap 'rm -rf "$work"' EXIT
cp -p "$LOCK" "$work/Cargo.lock.before"

args=(--manifest-path "$TOP/rust/Cargo.toml" --versioned-dirs
      --no-default-features --features "$FEATURES"
      --exclude-crate-path '*#tests')
# No --keep-dep-kinds: version 0.5.18 then drops every crate that the last
# platform does not need.
for platform in "${PLATFORMS[@]}"; do
    args+=(--platform "$platform-unknown-linux-gnu")
done
for entry in "${EXCLUDE[@]}"; do
    read -r crate path <<<"$entry"
    mapfile -t versions < <(locked_versions "$crate")
    (( ${#versions[@]} > 0 )) || { printf '%s is no longer in Cargo.lock\n' "$crate" >&2; exit 1; }
    for v in "${versions[@]}"; do
        args+=(--exclude-crate-path "$crate-$v#$path")
    done
done

# Run as a program, not as "cargo vendor-filterer": both forms are supported.
cargo-vendor-filterer "${args[@]}" "$work/vendor"
cmp "$work/Cargo.lock.before" "$LOCK"

for entry in "${EXCLUDE[@]}"; do
    read -r crate path <<<"$entry"
    for left in "$work/vendor/$crate"-[0-9]*/"$path"; do
        [[ ! -e "$left" ]] || { printf 'still there: %s\n' "$left" >&2; exit 1; }
    done
done

# Some crates ship sources with the execute bit, which rpm takes for scripts.
find "$work/vendor" -type d -exec chmod 0755 {} +
find "$work/vendor" -type f -exec chmod 0644 {} +

out="$OUTDIR/lightning-matrix-$version-vendor.tar.xz"
# One xz thread: the output of several depends on their number.
tar -C "$work" --format=gnu --sort=name --owner=0 --group=0 --numeric-owner \
    --mtime="@$SOURCE_DATE_EPOCH" -cf - vendor | xz -6 -T1 >"$work/out.tar.xz"
python3 "$SCRIPT_DIR/check-fedora-vendor-tarball.py" "$work/out.tar.xz"
mv "$work/out.tar.xz" "$out"
sha512sum "$out"
