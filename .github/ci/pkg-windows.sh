#!/usr/bin/env bash
# MinGW cross-build, artifact validation and Wine smoke test on the builder image.
set -Eeuo pipefail
here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=pkg-env.sh
. "$here/pkg-env.sh"

image=registry.gitlab.com/lightning-matrix/lightning/windows-builder@sha256:3ebc44193e0c6980eb14759b01d0aaf2f7942f220eb856202a7fbc69c42a2012

if ! docker pull "$image"; then
    echo "::warning::the pinned Windows builder image is not anonymously pullable; building it from the Dockerfile"
    context="$(mktemp -d)"
    cp -a "$GITHUB_WORKSPACE/packaging-ci/packaging" "$context/"
    df="$context/packaging/windows/Dockerfile"

    # Fedora withdraws superseded versions. Unpin only what is gone, in this
    # temporary copy, and say so: that image differs from the pinned one.
    base="$(awk '/^FROM /{print $2; exit}' "$df")"
    mapfile -t pins < <(grep -oE '[A-Za-z0-9+_.-]+-[0-9][A-Za-z0-9+_.~^-]*\.fc44(\.[a-z0-9_]+)?' "$df" | sort -u)
    available="$(docker run --rm "$base" dnf -q repoquery --qf '%{name}-%{version}-%{release}\n' "${pins[@]}")"
    # An empty answer means a broken query, not that everything was withdrawn.
    [[ -n "$available" ]] || { echo "dnf repoquery returned nothing" >&2; exit 1; }
    for pin in "${pins[@]}"; do
        arch=""
        [[ "$pin" =~ \.(x86_64|noarch)$ ]] && arch=".${BASH_REMATCH[1]}"
        nevr="${pin%"$arch"}"
        grep -qxF "$nevr" <<<"$available" && continue
        name="$(sed -E 's/-[^-]+-[^-]+$//' <<<"$nevr")"
        echo "::warning::Fedora no longer has $pin; installing the current $name instead"
        sed -i "s/${pin//./\\.}\([ ;]\|$\)/$name$arch\1/g" "$df"
    done

    image=lightning-windows-builder:local
    docker build -t "$image" -f "$df" "$context"
fi

# Privileged like gitlab.com's runners, for Wine.
docker run --rm --privileged "${lane_env[@]}" -e BASE_IMAGE="$image" --user 0 \
    -v "$GITHUB_WORKSPACE:$CI_ROOT" -w "$CI_ROOT" \
    --entrypoint bash "$image" -c '
        set -Eeuo pipefail
        git config --global --add safe.directory "*"
        ./packaging-ci/scripts/prepare-pinned-source.sh
        ./packaging-ci/scripts/build-windows.sh
        cd dist/windows
        for f in *-portable.zip *.msi *-setup.exe; do sha256sum "$f" >"$f.sha256"; done'
