#!/usr/bin/env bash
# Runner side of the Linux jobs: pkg-linux.sh resolve|build|validate [format]
set -Eeuo pipefail
here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=pkg-env.sh
. "$here/pkg-env.sh"
phase="$1" format="${2:-}"

in_container() { # image phase format [docker args...]
    local image="$1" p="$2" f="$3"
    shift 3
    docker run --rm "${lane_env[@]}" -e BASE_IMAGE="$image" "$@" \
        -v "$GITHUB_WORKSPACE:$CI_ROOT" -w "$CI_ROOT" \
        "$image" bash "$CI_ROOT/.github/ci/pkg-container.sh" "$p" "$f"
}

extra=()
case "$format" in
    deb|appimage|"") image=$DEBIAN_IMAGE ;;
    deb-ubuntu) image=$UBUNTU_IMAGE extra+=(-e DEB_SUFFIX=ubuntu2604) ;;
    rpm) image=$FEDORA_IMAGE ;;
    # flatpak-builder and flatpak run need bwrap user namespaces.
    flatpak) image=$DEBIAN_IMAGE extra+=(--privileged) ;;
    *) echo "unknown format: $format" >&2; exit 1 ;;
esac

case "$phase" in
    resolve) in_container "$image" resolve "" ;;
    build)
        if [[ "$format" != flatpak ]]; then
            mkdir -p "$GITHUB_WORKSPACE/.ci-ccache"
            extra+=(-v "$GITHUB_WORKSPACE/.ci-ccache:/cache/ccache" -e CCACHE_MAXSIZE=200M)
        fi
        in_container "$image" build "$format" "${extra[@]}"
        ;;
    validate)
        # Validators refuse to see a source checkout.
        sudo rm -rf "$GITHUB_WORKSPACE/work"
        if [[ "$format" == rpm ]]; then
            rc=0
            if [[ "${RUN_FEDORA:-true}" == true ]]; then
                in_container "$FEDORA_IMAGE" validate rpm || rc=1
                mkdir -p /tmp/fedora-reports
                cp "$GITHUB_WORKSPACE"/dist/rpm-* /tmp/fedora-reports/ || true
            fi
            if [[ "${RUN_OPENSUSE:-false}" == true ]]; then
                in_container "$TUMBLEWEED_IMAGE" validate rpm-opensuse || rc=1
            fi
            # The second run overwrites the first one's reports.
            if [[ -d /tmp/fedora-reports ]]; then
                sudo mkdir -p "$GITHUB_WORKSPACE/dist/fedora"
                sudo cp /tmp/fedora-reports/* "$GITHUB_WORKSPACE/dist/fedora/" || true
            fi
            exit "$rc"
        fi
        in_container "$image" validate "$format" "${extra[@]}"
        ;;
    *) echo "unknown phase: $phase" >&2; exit 1 ;;
esac
