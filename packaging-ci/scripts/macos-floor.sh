#!/usr/bin/env bash
# macOS deployment-floor comparison, shared by validate-macos-artifacts.sh and
# tests/test-macos-floor.sh.

# Compares macOS versions numerically; a missing trailing component counts as
# zero, so 14 == 14.0 == 14.0.0. Succeeds when $1 is not newer than $2.
version_le() {
    local a_major a_minor a_patch b_major b_minor b_patch
    IFS=. read -r a_major a_minor a_patch <<<"$1"
    IFS=. read -r b_major b_minor b_patch <<<"$2"
    a_major=${a_major:-0}
    a_minor=${a_minor:-0}
    a_patch=${a_patch:-0}
    b_major=${b_major:-0}
    b_minor=${b_minor:-0}
    b_patch=${b_patch:-0}
    if (( 10#$a_major != 10#$b_major )); then
        if (( 10#$a_major < 10#$b_major )); then return 0; else return 1; fi
    fi
    if (( 10#$a_minor != 10#$b_minor )); then
        if (( 10#$a_minor < 10#$b_minor )); then return 0; else return 1; fi
    fi
    if (( 10#$a_patch <= 10#$b_patch )); then return 0; else return 1; fi
}

# Succeeds when a binary built for minos $2 can run on the declared floor $1.
minos_fits_floor() { version_le "$2" "$1"; }

# Prints the highest of the version arguments; missing components count as zero.
macos_highest_version() {
    local highest="" version
    for version in "$@"; do
        [[ -n "$version" ]] || continue
        if [[ -z "$highest" ]] || ! version_le "$version" "$highest"; then
            highest="$version"
        fi
    done
    printf '%s\n' "$highest"
}

# Prints the deployment target for a Qt minimum $1 and an optional requested
# floor $2. Returns 1 when the Qt minimum is newer than the requested floor.
macos_deployment_target() {
    local qt_floor="$1" requested="${2:-}"
    if [[ -z "$requested" ]]; then
        printf '%s\n' "$qt_floor"
        return 0
    fi
    version_le "$qt_floor" "$requested" || return 1
    printf '%s\n' "$requested"
}

# Reads one architecture block of `otool -l -arch all` output on stdin. $1 is
# the floor, $2 the location for diagnostics. Returns 0 when the block names a
# macOS floor that fits, 1 when that floor is newer, 2 when no macOS floor can
# be read (LC_BUILD_VERSION must say platform 1, or a legacy version is used).
macos_floor_block_violations() {
    local floor="$1" where="$2" line kind="" value platform=""
    local count=0 foreign=""
    while IFS= read -r line; do
        case "$line" in
            *"cmd LC_BUILD_VERSION"*) kind=build; platform=""; continue ;;
            *"cmd LC_VERSION_MIN_MACOSX"*) kind=legacy; continue ;;
        esac
        case "$kind" in
            build)
                if [[ "$line" =~ ^[[:space:]]*platform[[:space:]]+([0-9]+) ]]; then
                    platform="${BASH_REMATCH[1]}"
                    continue
                fi
                [[ "$line" =~ ^[[:space:]]*minos[[:space:]]+([0-9]+(\.[0-9]+)*) ]] \
                    || continue
                value="${BASH_REMATCH[1]}"
                kind=""
                if [[ -z "$platform" || "$platform" != 1 ]]; then
                    foreign="${foreign:-${platform:-none}}"
                    continue
                fi ;;
            legacy)
                [[ "$line" =~ ^[[:space:]]*version[[:space:]]+(0x[0-9a-fA-F]+|[0-9]+(\.[0-9]+)*) ]] \
                    || continue
                value="${BASH_REMATCH[1]}"
                kind=""
                if [[ "$value" == 0x* ]]; then
                    local n=$((value))
                    value="$(((n >> 16) & 0xffff)).$(((n >> 8) & 0xff)).$((n & 0xff))"
                fi ;;
            *) continue ;;
        esac
        count=$((count + 1))
        if ! minos_fits_floor "$floor" "$value"; then
            printf '  %s: macOS %s is newer than the %s floor\n' \
                "$where" "$value" "$floor" >&2
            return 1
        fi
    done
    if (( count == 0 )); then
        if [[ -n "$foreign" ]]; then
            printf '  %s: LC_BUILD_VERSION platform %s is not macOS\n' \
                "$where" "$foreign" >&2
        else
            printf '  %s: no macOS deployment statement — cannot inspect\n' \
                "$where" >&2
        fi
        return 2
    fi
    return 0
}

# Reads `otool -l -arch all` output for one artifact on stdin, named $2, and
# audits each architecture block against floor $1. Returns 0 when every slice
# names a macOS floor that fits, 1 when a slice is newer, 2 when any slice has
# no readable macOS floor.
macos_floor_listing_violations() {
    local floor="$1" label="$2" line="" slice="" block=""
    local violations=0 unreadable=0 checked=0 rc i where
    local -a names=() blocks=()
    while IFS= read -r line || [[ -n "$line" ]]; do
        if [[ "$line" =~ \(architecture\ (.+)\):$ ]]; then
            names+=("$slice")
            blocks+=("$block")
            slice="${BASH_REMATCH[1]}"
            block=""
        else
            block+="$line"$'\n'
        fi
    done
    names+=("$slice")
    blocks+=("$block")
    for i in "${!blocks[@]}"; do
        # A universal listing starts with an empty block before its first header.
        if (( i == 0 )) && [[ -z "${names[i]}" && -z "${blocks[i]}" ]]; then
            continue
        fi
        checked=$((checked + 1))
        where="$label"
        [[ -n "${names[i]}" ]] && where="$label [${names[i]}]"
        rc=0
        macos_floor_block_violations "$floor" "$where" <<<"${blocks[i]}" || rc=$?
        if (( rc == 1 )); then
            violations=$((violations + 1))
        elif (( rc == 2 )); then
            unreadable=$((unreadable + 1))
        fi
    done
    if (( checked == 0 )); then
        printf '  %s: no macOS deployment statement — cannot inspect\n' \
            "$label" >&2
        return 2
    fi
    if (( violations > 0 )); then
        return 1
    fi
    if (( unreadable > 0 )); then
        return 2
    fi
    return 0
}

# Audits every regular file under directory $1 against floor $2. A file that
# `file` classifies as non-Mach-O is skipped; a traversal or classification
# failure is an inspection failure, never a skip. Prints per-artifact
# diagnostics and a summary. Returns 0 only when enumeration succeeded and
# every Mach-O slice fits the floor.
macos_floor_audit_bundle() {
    local app_dir="$1" floor="$2"
    local list walk_failed=0 over_floor=0 unreadable=0
    local macho relative kind file_rc listing rc
    list="$(mktemp "${TMPDIR:-/tmp}/lightning-macos-floor.XXXXXX")" || {
        printf '  %s: cannot create a file list — cannot inspect\n' \
            "$app_dir" >&2
        return 1
    }
    if ! find "$app_dir" -type f >"$list" 2>/dev/null; then
        walk_failed=1
    fi
    while IFS= read -r macho || [[ -n "$macho" ]]; do
        relative="${macho#"$app_dir"/}"
        file_rc=0
        kind="$(file -b "$macho" 2>/dev/null)" || file_rc=$?
        if (( file_rc != 0 )); then
            printf '  %s: cannot classify the file — cannot inspect\n' \
                "$relative" >&2
            unreadable=$((unreadable + 1))
            continue
        fi
        case "$kind" in
            *Mach-O*) ;;
            *) continue ;;
        esac
        listing="$(otool -l -arch all "$macho" 2>/dev/null)" || listing=""
        rc=0
        macos_floor_listing_violations "$floor" "$relative" <<<"$listing" || rc=$?
        if (( rc == 1 )); then
            over_floor=$((over_floor + 1))
        elif (( rc != 0 )); then
            printf '  %s: cannot inspect its macOS deployment statement\n' \
                "$relative" >&2
            unreadable=$((unreadable + 1))
        fi
    done <"$list"
    rm -f "$list"
    if (( walk_failed > 0 )); then
        printf '  FAIL: could not enumerate every file under %s\n' \
            "$app_dir" >&2
        return 1
    fi
    if (( over_floor > 0 || unreadable > 0 )); then
        printf '  FAIL: %d bundled binaries exceed the %s floor, %d cannot be inspected\n' \
            "$over_floor" "$floor" "$unreadable" >&2
        return 1
    fi
    printf '  ok: every bundled Mach-O slice is within the %s floor\n' "$floor"
    return 0
}
