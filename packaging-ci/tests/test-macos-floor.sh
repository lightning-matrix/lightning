#!/usr/bin/env bash
# The deployment floor must accept a binary built for the same or an older
# macOS and flag one built for a newer macOS (GitHub issue #97), so the bundle
# never claims support a bundled Mach-O cannot honour.
set -Eeuo pipefail
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=../scripts/macos-floor.sh
source "$SCRIPT_DIR/../scripts/macos-floor.sh"

failures=0
check() {
    local desc="$1" floor="$2" minos="$3" want="$4" got
    if minos_fits_floor "$floor" "$minos"; then got=ok; else got=flagged; fi
    if [[ "$got" == "$want" ]]; then
        printf '  ok: %s\n' "$desc"
    else
        printf '  FAIL: %s (floor %s, minos %s: %s, wanted %s)\n' \
            "$desc" "$floor" "$minos" "$got" "$want" >&2
        failures=$((failures + 1))
    fi
}

# build-macos.sh picks the highest Qt minimum and applies the requested floor.
highest_case() {
    local desc="$1" wanted="$2" got ok=1
    shift 2
    got="$(macos_highest_version "$@")"
    [[ "$got" == "$wanted" ]] || ok=0
    if (( ok )); then
        printf '  ok: %s\n' "$desc"
    else
        printf '  FAIL: %s (highest %s, wanted %s)\n' "$desc" "$got" "$wanted" >&2
        failures=$((failures + 1))
    fi
}
floor_case() {
    local desc="$1" want_rc="$2" wanted="$3" rc out ok=1
    shift 3
    out="$(macos_deployment_target "$@" 2>&1)" && rc=0 || rc=$?
    [[ "$rc" == "$want_rc" && "$out" == "$wanted" ]] || ok=0
    if (( ok )); then
        printf '  ok: %s\n' "$desc"
    else
        printf '  FAIL: %s (rc %s wanted %s; output %s wanted %s)\n' \
            "$desc" "$rc" "$want_rc" "$out" "$wanted" >&2
        failures=$((failures + 1))
    fi
}

highest_case "the highest Qt minimum wins" 14.0.1 14.0 14.0.1 13.5
highest_case "a patch-bearing minimum beats its two-part form" 14.0.1 14.0 14.0.1
highest_case "a missing patch counts as zero" 14.0 14.0 14.0.0
highest_case "a higher minor wins" 14.1 14.0.1 14.1
floor_case "automatic derivation keeps the patch minimum" 0 14.0.1 14.0.1
floor_case "automatic derivation from the highest Qt minimum" 0 14.0.1 \
    "$(macos_highest_version 14.0 14.0.1)"
floor_case "a requested 14.1 accepts a 14.0.1 Qt minimum" 0 14.1 14.0.1 14.1
floor_case "an equal requested floor is accepted" 0 14.0.1 14.0.1 14.0.1
floor_case "a requested 14.0 rejects a 14.0.1 Qt minimum" 1 "" 14.0.1 14.0
floor_case "a requested 14 rejects a 14.0.1 Qt minimum" 1 "" 14.0.1 14

check "an older minos fits the floor" 26.0 11.0 ok
check "an equal minos fits the floor" 26.0 26.0 ok
check "a missing patch component is zero" 14.0 14.0.0 ok
check "a missing minor component is zero" 14.0 14 ok
check "a patch-newer minos is flagged" 26.0 26.0.1 flagged
check "a patch-newer-than-a-two-part floor is flagged" 14.0 14.0.1 flagged
check "a newer minos is flagged" 26.0 27.0 flagged
check "a newer minor is flagged" 14.0 14.1 flagged

# One artifact listing, as `otool -l -arch all` prints it. Every needle must
# appear in the diagnostic, so an artifact/slice can be traced from the output.
LISTING_LABEL="Lightning.app/Contents/Frameworks/Sample.framework/Versions/A/Sample"
listing_case() {
    local desc="$1" floor="$2" want_rc="$3" listing="$4" rc out needle ok=1
    shift 4
    out="$(macos_floor_listing_violations "$floor" "$LISTING_LABEL" \
               <<<"$listing" 2>&1)" && rc=0 || rc=$?
    [[ "$rc" == "$want_rc" ]] || ok=0
    for needle in "$@"; do
        [[ "$out" == *"$needle"* ]] || ok=0
    done
    if (( ok )); then
        printf '  ok: %s\n' "$desc"
    else
        printf '  FAIL: %s (rc %s wanted %s, output: %s)\n' \
            "$desc" "$rc" "$want_rc" "$out" >&2
        failures=$((failures + 1))
    fi
}

listing_case "a slice within the floor passes" 26.0 0 '
cmd LC_BUILD_VERSION
cmdsize 32
platform 1
minos 14.0
sdk 14.0'

listing_case "a legacy LC_VERSION_MIN_MACOSX within the floor passes" 26.0 0 '
cmd LC_VERSION_MIN_MACOSX
cmdsize 16
version 10.13
sdk 10.13'

listing_case "a legacy hex version within the floor passes" 26.0 0 '
cmd LC_VERSION_MIN_MACOSX
cmdsize 16
version 0x000e0000
sdk 0x000e0000'

listing_case "a legacy hex 14.0.0 fits a 14.0 floor" 14.0 0 '
cmd LC_VERSION_MIN_MACOSX
cmdsize 16
version 0x000e0000
sdk 0x000e0000'

listing_case "a legacy hex 14.0.1 is flagged by a 14.0 floor" 14.0 1 '
cmd LC_VERSION_MIN_MACOSX
cmdsize 16
version 0x000e0001
sdk 0x000e0001' "$LISTING_LABEL" "14.0.1"

listing_case "an over-floor legacy slice is flagged" 26.0 1 '
cmd LC_VERSION_MIN_MACOSX
cmdsize 16
version 27.0
sdk 27.0' "$LISTING_LABEL" "27.0"

listing_case "an over-floor legacy hex slice is flagged" 26.0 1 '
cmd LC_VERSION_MIN_MACOSX
cmdsize 16
version 0x001b0000
sdk 0x001b0000' "$LISTING_LABEL" "27.0.0"

listing_case "a universal binary with a higher later slice is flagged" 26.0 1 '
Lightning.app/Contents/Frameworks/Sample (architecture arm64):
cmd LC_BUILD_VERSION
cmdsize 32
platform 1
minos 14.0
sdk 14.0
Lightning.app/Contents/Frameworks/Sample (architecture x86_64):
cmd LC_BUILD_VERSION
cmdsize 32
platform 1
minos 27.0
sdk 27.0' "$LISTING_LABEL" "x86_64" "27.0"

listing_case "a universal binary with a slice lacking a macOS floor fails" 26.0 2 '
Lightning.app/Contents/Frameworks/Sample (architecture arm64):
cmd LC_BUILD_VERSION
cmdsize 32
platform 1
minos 14.0
sdk 14.0
Lightning.app/Contents/Frameworks/Sample (architecture x86_64):
Mach header
     magic  cputype cpusubtype  caps    filetype ncmds sizeofcmds      flags' \
    "$LISTING_LABEL" "x86_64" "no macOS deployment statement"

listing_case "an iOS LC_BUILD_VERSION is not a macOS floor" 26.0 2 '
cmd LC_BUILD_VERSION
cmdsize 32
platform 2
minos 14.0
sdk 14.0' "$LISTING_LABEL" "platform 2 is not macOS"

listing_case "an unreadable artifact names its path" 26.0 2 '
Mach header
     magic  cputype cpusubtype  caps    filetype ncmds sizeofcmds      flags' \
    "$LISTING_LABEL"

listing_case "an empty listing names its path" 26.0 2 '' "$LISTING_LABEL"

# The bundle-wide audit must fail when enumeration or classification fails,
# instead of treating either as "not a Mach-O" and skipping it.
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
BUNDLE_APP="$WORK/Lightning.app"
mkdir -p "$BUNDLE_APP"

audit_case() {
    local desc="$1" want_rc="$2" want="$3" out rc ok=1
    out="$(macos_floor_audit_bundle "$BUNDLE_APP" 26.0 2>&1)" && rc=0 || rc=$?
    [[ "$rc" == "$want_rc" ]] || ok=0
    [[ "$out" == *"$want"* ]] || ok=0
    if (( ok )); then
        printf '  ok: %s\n' "$desc"
    else
        printf '  FAIL: %s (rc %s wanted %s, output: %s)\n' \
            "$desc" "$rc" "$want_rc" "$out" >&2
        failures=$((failures + 1))
    fi
}

find() { return 1; }
audit_case "the bundle audit fails when traversal fails" 1 \
    "could not enumerate every file"
unset -f find

find() { printf '%s\n' "$BUNDLE_APP/unclassifiable"; return 0; }
file() { return 1; }
audit_case "the bundle audit fails when a file cannot be classified" 1 \
    "cannot classify the file"
unset -f file find

find() { printf '%s\n' "$BUNDLE_APP/readme.txt"; return 0; }
file() { printf 'ASCII text\n'; return 0; }
otool() { printf 'otool must not inspect a non-Mach-O file\n' >&2; return 99; }
audit_case "a regular non-Mach-O file is skipped" 0 \
    "every bundled Mach-O slice"
unset -f otool file find

find() { printf '%s\n' "$BUNDLE_APP/Lightning"; return 0; }
file() { printf 'Mach-O 64-bit executable arm64\n'; return 0; }
otool() { printf 'cmd LC_BUILD_VERSION\ncmdsize 32\nplatform 1\nminos 14.0\nsdk 14.0\n'; }
audit_case "a Mach-O within the floor passes the bundle audit" 0 \
    "every bundled Mach-O slice"
unset -f otool file find

if (( failures > 0 )); then
    printf '%d deployment-floor comparisons wrong\n' "$failures" >&2
    exit 1
fi
printf 'macOS deployment-floor comparison tests passed\n'
