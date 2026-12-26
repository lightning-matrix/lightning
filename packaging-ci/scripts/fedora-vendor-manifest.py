#!/usr/bin/env python3
"""Make Fedora's crate lists name exactly the crates a build used.

usage: cargo tree --edges normal,build --prefix none --format '{p}' ... |
           fedora-vendor-manifest.py cargo-vendor.txt [LICENSE.dependencies]

cargo-vendor.txt comes from %cargo_vendor_manifest and becomes the package's
"Provides: bundled(crate(...))". That macro resolves every feature on every
platform, leaves out path dependencies below the current directory and prints
the others in a form its own generator rejects. LICENSE.dependencies comes from
%cargo_license, which resolves every platform. Both files are rewritten in
place, with the crates "cargo tree" reports on standard input: registry crates
are kept, the patched crates in rust/patched are added by name and version.
"""
import re
import sys

LINE = re.compile(r"^(?P<name>[A-Za-z][\w-]*) v(?P<version>\d\S*)"
                  r"(?: \((?P<source>.*)\))?$")
PATCHED = "/rust/patched/"
# The bridge crate is Lightning itself, not a bundled dependency.
OWN = "matrix-client-rust"


def crates(lines):
    """{"name vX.Y.Z": True when it is one of our patched copies}"""
    found = {}
    for line in lines:
        line = line.rstrip("\n").removesuffix(" (*)").removesuffix(" (proc-macro)")
        if not line:
            continue
        match = LINE.match(line)
        if not match:
            raise SystemExit(f"cannot parse this cargo tree line: {line!r}")
        source = match["source"]
        if match["name"] == OWN:
            continue
        if source is not None and PATCHED not in source:
            raise SystemExit(f"unexpected crate from outside the vendor tarball: {line}")
        found[f"{match['name']} v{match['version']}"] = source is not None
    if len(found) < 100:
        raise SystemExit(f"cargo tree listed only {len(found)} crates")
    return found


def rewrite_manifest(path, used):
    with open(path, encoding="utf-8") as fh:
        vendored = {line.strip().removesuffix(" (proc-macro)") for line in fh}
    missing = sorted(c for c, patched in used.items() if not patched and c not in vendored)
    if missing:
        raise SystemExit("crates in the build but not in " + path + ": " + ", ".join(missing))
    with open(path, "w", encoding="utf-8") as fh:
        fh.writelines(f"{crate}\n" for crate in sorted(used))


def rewrite_licenses(path, used):
    kept = []
    with open(path, encoding="utf-8") as fh:
        for line in fh:
            expression, _, crate = line.rstrip("\n").rpartition(": ")
            # cargo2rpm also turns the slashes of a path into " OR ".
            crate = re.sub(r" \(.*\)$", "", crate)
            if crate in used:
                note = " (with local changes)" if used[crate] else ""
                kept.append(f"{expression}: {crate}{note}\n")
            elif crate.split(" v")[0] == OWN:
                kept.append(f"{expression}: {crate}\n")
    if len(kept) < 100:
        raise SystemExit(f"{path} lists only {len(kept)} crates of this build")
    lost = sorted(c for c, patched in used.items()
                  if patched and not any(f": {c} " in line for line in kept))
    if lost:
        raise SystemExit("no licence line for " + ", ".join(lost))
    with open(path, "w", encoding="utf-8") as fh:
        fh.writelines(sorted(set(kept)))


def main(argv):
    if len(argv) not in (2, 3):
        raise SystemExit(__doc__)
    used = crates(sys.stdin)
    rewrite_manifest(argv[1], used)
    if len(argv) == 3:
        rewrite_licenses(argv[2], used)
    print(f"{len(used)} bundled crates, {sum(used.values())} of them patched")


if __name__ == "__main__":
    main(sys.argv)
