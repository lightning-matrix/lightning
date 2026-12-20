#!/usr/bin/env bash
set -Eeuo pipefail

# Check the required macOS link and report optional arm64 assets.

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=./scripts/lib.sh
source "$SCRIPT_DIR/lib.sh"
# shellcheck source=./scripts/gitlab-api.sh
source "$SCRIPT_DIR/gitlab-api.sh"

gitlab_api_init
# Sets RELEASE_TAG.
release_contract_env

tmp_dir="$(mktemp -d)"
trap 'rm -rf "$tmp_dir"' EXIT

missing=0

links_json="$tmp_dir/links.json"
api_json_get "/releases/${RELEASE_TAG}/assets/links?per_page=100" "$links_json"

# Match the filename suffix, not the editorial link name; the website
# (data-lg-match) and check-assets.py key on the same suffix.
if [[ "${RELEASE_WITHOUT_MACOS:-false}" == true ]]; then
    printf 'macOS asset omitted from this run (RELEASE_WITHOUT_MACOS=true)\n'
elif jq -e '[.[] | select(.url | endswith("-macos-arm64.zip"))] | length > 0' \
        "$links_json" >/dev/null; then
    printf 'ok: the macOS bundle is attached to %s\n' "$RELEASE_TAG"
else
    printf 'MISSING: %s has NO macOS asset, although publication requires a green\n' \
        "$RELEASE_TAG" >&2
    printf '  macOS build and write-manifest.sh refuses a missing bundle.\n' >&2
    printf '  Something between the build and the release link lost it. Read the\n' >&2
    printf '  publish-packages and finalize-release logs, then docs/macos-packaging.md\n' >&2
    printf '  ("The artifact upload").\n' >&2
    printf '  DO NOT backfill with attach-existing: a publishing pipeline rebuilds\n' >&2
    printf '  every format, those bytes differ from the published ones, and\n' >&2
    printf '  SHA256SUMS would no longer cover what is published.\n' >&2
    missing=1
fi

# --- arm64, optional (2026-11-04) ---------------------------------------------
#
# Published only when the gitlab.com lane's arm64 packages validated and were
# collected, so an absent one is reported and never fails the pipeline.
arm64_present=0
for name in "lightning_${PACKAGE_VERSION}_arm64.deb" \
            "lightning_${PACKAGE_VERSION}_ubuntu2604_arm64.deb" \
            "lightning-${PACKAGE_VERSION}-1.aarch64.rpm" \
            "Lightning-${PACKAGE_VERSION}-aarch64.AppImage" \
            "lightning_${PACKAGE_VERSION}_arm64.snap"; do
    if jq -e --arg n "/$name" '[.[] | select(.url | endswith($n))] | length > 0' \
            "$links_json" >/dev/null; then
        printf 'ok: optional arm64 asset %s is attached\n' "$name"
        arm64_present=$((arm64_present + 1))
    else
        printf 'optional arm64 asset ABSENT from %s: %s (read the gitlab-com-packages-arm64 log)\n' \
            "$RELEASE_TAG" "$name" >&2
    fi
done
printf '%d of 5 optional arm64 assets are attached to %s\n' "$arm64_present" "$RELEASE_TAG"

if (( missing )); then
    die "a required asset is missing from ${RELEASE_TAG}"
fi

printf 'Every required asset is present on %s\n' "$RELEASE_TAG"
