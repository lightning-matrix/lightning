#!/usr/bin/env bash
# Builds the Fedora package of this checkout in a Fedora container, the way
# Fedora's builders do without mock: Fedora's compiler flags, only packages from
# its repositories, and no network once the build requirements are installed.
# Run as root; everything it leaves is in <outdir>.
#
#   fedora-review.sh <outdir>
#
# FEDORA_RELEASE=1 takes Source0 from GitHub and makes the vendor tarball from it;
# only the specs come from the checkout. The source packages it leaves are then
# the ones to submit. FEDORA_SRPM_ONLY=1 stops after making them.
#
# Every check runs even when an earlier one fails; the exit status is the sum.
set -Eeuo pipefail
umask 022
OUTDIR="${1:?usage: fedora-review.sh <outdir>}"
TOP="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
FEDORA="$TOP/packaging-ci/packaging/fedora"
SCRIPTS="$TOP/packaging-ci/scripts"
mkdir -p "$OUTDIR"
OUTDIR="$(cd -- "$OUTDIR" && pwd)"
failed=()

step() { printf '\n=== %s ===\n' "$*"; }
note_failure() { printf 'FAILED: %s\n' "$*" >&2; failed+=("$*"); }

step tools
dnf install -y cargo cargo-vendor-filterer fonts-rpm-macros git-core gzip iproute \
    python3 redhat-rpm-config rpm-build rpmautospec rpmdevtools rpmlint tar util-linux xz \
    'dnf-command(builddep)'
[[ "$(rpm -E '%autorelease')" != '%autorelease' ]] || { echo 'no %autorelease macro' >&2; exit 1; }
id builder >/dev/null 2>&1 || useradd --create-home builder
BUILD=/home/builder/rpmbuild
rm -rf "$BUILD"
mkdir -p "$BUILD"/{BUILD,BUILDROOT,RPMS,SOURCES,SPECS,SRPMS}

# runuser keeps root's HOME, where rpmbuild would look for its tree.
as_builder() { runuser -u builder -- env HOME=/home/builder "$@"; }
# As the build user, without any network but loopback.
offline() {
    unshare --net -- sh -c \
        'ip link set lo up && exec runuser -u builder -- env HOME=/home/builder "$@"' sh "$@"
}

step 'sources'
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=safe.directory GIT_CONFIG_VALUE_0="$TOP"
version="$(sed -n 's/^    VERSION \([0-9][0-9.]*\)$/\1/p' "$TOP/CMakeLists.txt" | head -n1)"
[[ -n "$version" ]] || { echo 'no version in CMakeLists.txt' >&2; exit 1; }
source0="$BUILD/SOURCES/lightning-matrix-$version.tar.gz"
vendor_scripts="$SCRIPTS"
if [[ "${FEDORA_RELEASE:-}" == 1 ]]; then
    cp "$FEDORA/lightning-matrix.spec" "$BUILD/SPECS/"
    spectool --get-files --source 0 --directory "$BUILD/SOURCES" "$BUILD/SPECS/lightning-matrix.spec"
    [[ -f "$source0" ]] || { echo "the spec is not at version $version" >&2; exit 1; }
    tar -xzf "$source0" -C /tmp
    vendor_scripts="/tmp/lightning-$version/packaging-ci/scripts"
else
    # What GitHub serves for a tag: the repository's name and the version.
    git -C "$TOP" archive --format=tar --prefix="lightning-$version/" HEAD | gzip -n >"$source0"
    sed "s/^Version:        .*/Version:        $version/" "$FEDORA/lightning-matrix.spec" \
        >"$BUILD/SPECS/lightning-matrix.spec"
fi
"$vendor_scripts/make-fedora-vendor-tarball.sh" "$BUILD/SOURCES"
cp "$FEDORA/google-material-symbols-fonts.spec" "$BUILD/SPECS/"
cp "$FEDORA"/*.conf "$BUILD/SOURCES/"
cp "$BUILD/SOURCES/lightning-matrix-$version-vendor.tar.xz" "$OUTDIR/"
# The sources with a URL that are not there yet.
for spec in "$BUILD"/SPECS/*.spec; do
    spectool --list-files --all "$spec"
done
spectool --get-files --directory "$BUILD/SOURCES" "$BUILD/SPECS/google-material-symbols-fonts.spec"
spectool --get-files --source 2 --directory "$BUILD/SOURCES" "$BUILD/SPECS/lightning-matrix.spec"
chown -R builder: /home/builder

if [[ "${FEDORA_SRPM_ONLY:-}" == 1 ]]; then
    step 'source packages only'
    for spec in "$BUILD"/SPECS/*.spec; do as_builder rpmbuild -bs "$spec"; done
    cp "$BUILD"/SRPMS/*.src.rpm "$BUILD"/SPECS/*.spec "$OUTDIR/"
    rpmlint "$BUILD"/SPECS/*.spec "$BUILD"/SRPMS/*.src.rpm 2>&1 | tee "$OUTDIR/rpmlint.txt" || :
    if grep -qE ': E: ' "$OUTDIR/rpmlint.txt"; then exit 1; fi
    exit 0
fi

step 'icon font package'
dnf builddep -y "$BUILD/SPECS/google-material-symbols-fonts.spec"
offline rpmbuild -ba "$BUILD/SPECS/google-material-symbols-fonts.spec" 2>&1 |
    tee "$OUTDIR/fonts-build.log" | tail -n 40
dnf install -y "$BUILD"/RPMS/noarch/google-material-symbols-rounded-fonts-*.rpm
rpm -q --provides google-material-symbols-rounded-fonts | tee "$OUTDIR/fonts-provides.txt"
grep -qx 'font(materialsymbolsrounded)' "$OUTDIR/fonts-provides.txt" ||
    note_failure 'the font package does not provide font(materialsymbolsrounded)'

step 'source package and build requirements'
as_builder rpmbuild -bs "$BUILD/SPECS/lightning-matrix.spec"
srpm="$(echo "$BUILD"/SRPMS/lightning-matrix-*.src.rpm)"
dnf builddep -y "$srpm"

step 'build without network'
offline true || { echo 'this container may not create a network namespace' >&2; exit 1; }
if offline ip route get 192.0.2.1 >/dev/null 2>&1; then
    echo 'the build would have network; not building' >&2
    exit 1
fi
if ! offline rpmbuild -ba "$BUILD/SPECS/lightning-matrix.spec" >"$OUTDIR/build.log" 2>&1; then
    tail -n 150 "$OUTDIR/build.log"
    exit 1
fi
tail -n 60 "$OUTDIR/build.log"
cp "$BUILD"/SRPMS/*.src.rpm "$BUILD"/SPECS/*.spec "$OUTDIR/"
find "$BUILD/RPMS" -name '*.rpm' ! -name '*debug*' -exec cp {} "$OUTDIR/" \;
arch="$(uname -m)"
main="$(echo "$BUILD/RPMS/$arch"/lightning-matrix-[0-9]*."$arch".rpm)"
rpm -qp --provides "$main" >"$OUTDIR/provides.txt"
rpm -qp --requires "$main" >"$OUTDIR/requires.txt"
rpm -qpl "$main" | tee "$OUTDIR/files.txt"

step 'compiler flags and debuginfo'
# Rust and C++ both have to use the distribution's flags.
grep -q -- '-D_FORTIFY_SOURCE=3' "$OUTDIR/build.log" || note_failure "Fedora's C++ flags are missing"
grep -q -- '-Cstrip=none' "$OUTDIR/build.log" ||
    echo 'note: cargo printed no rustc command lines, so its flags are not visible in the log'
debuginfo=("$BUILD/RPMS/$arch"/lightning-matrix-debuginfo-*.rpm)
[[ -e "${debuginfo[0]}" ]] || note_failure 'no debuginfo package'

step 'bundled provides'
(( $(grep -c '^bundled(crate(' "$OUTDIR/provides.txt") >= 300 )) ||
    note_failure 'too few bundled(crate(...)) provides'
for want in 'bundled(crate(matrix-sdk))' 'bundled(crate(matrix-sdk-crypto))' \
        'bundled(crate(matrix-sdk-sqlite))' 'bundled(aws-lc)' 'bundled(sqlcipher)'; do
    grep -qF "$want" "$OUTDIR/provides.txt" || note_failure "missing Provides: $want"
done

step 'installation'
dnf install -y "$main"
as_builder QT_QPA_PLATFORM=offscreen lightning-matrix --version ||
    note_failure 'the installed program does not start'
if rpm -qpl "$main" | grep -iE '\.(ttf|otf)$|updater'; then
    note_failure 'the package contains a font or the updater'
fi

step 'licence tag'
git clone --quiet --depth 1 \
    https://forge.fedoraproject.org/legal/fedora-license-data.git /tmp/fedora-license-data
cp "/usr/share/licenses/lightning-matrix/LICENSE.dependencies" "$OUTDIR/"
python3 "$SCRIPTS/check-fedora-license.py" "$(rpm -qp --qf '%{license}' "$main")" \
    "$OUTDIR/LICENSE.dependencies" /tmp/fedora-license-data/data 2>&1 |
    tee "$OUTDIR/license-check.txt" || note_failure 'licence tag'

step rpmlint
rpmlint "$FEDORA"/*.spec "$BUILD"/SRPMS/*.src.rpm "$BUILD"/RPMS/*/*.rpm \
    >"$OUTDIR/rpmlint.txt" 2>&1 || :
cat "$OUTDIR/rpmlint.txt"
if grep -qE ': E: ' "$OUTDIR/rpmlint.txt"; then note_failure 'rpmlint errors'; fi

# Only information: it wants mock, which a container may not allow.
step 'fedora-review (information only)'
if dnf install -y fedora-review mock; then
    usermod -a -G mock builder
    mkdir -p /home/builder/review
    cp "$BUILD"/SPECS/lightning-matrix.spec "$BUILD"/SRPMS/lightning-matrix-*.src.rpm \
        "$BUILD"/RPMS/*/*.rpm /home/builder/review/
    chown -R builder: /home/builder/review
    (cd /home/builder/review &&
        timeout 40m runuser -u builder -- env HOME=/home/builder fedora-review --name lightning-matrix --prebuilt \
            --mock-options '--isolation=simple --no-cleanup-after') \
        >"$OUTDIR/fedora-review.log" 2>&1 || echo 'fedora-review did not finish; see its log'
    find /home/builder/review -name review.txt -exec cp {} "$OUTDIR/" \;
    tail -n 30 "$OUTDIR/fedora-review.log"
fi

step result
if (( ${#failed[@]} )); then
    printf 'failed: %s\n' "${failed[@]}" >&2
    exit 1
fi
echo 'the Fedora package builds and passes every check'
