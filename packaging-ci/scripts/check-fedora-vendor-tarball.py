#!/usr/bin/env python3
"""Fail when a vendor tarball (or directory) holds prebuilt program files.

usage: check-fedora-vendor-tarball.py <vendor.tar.xz | directory>...

Fedora forbids prebuilt binaries in a source package. Files are judged by name
and by their first bytes, so a renamed object is found too.
"""
import os
import re
import sys
import tarfile

SUFFIX = re.compile(r"\.(a|lib|dll|so(\.\d+)*|o|obj|wasm|exe|dylib|rlib|rmeta|"
                    r"pyc|pyo|class|jar|aar|node|bc)$", re.I)
MAGIC = {
    b"\x7fELF": "ELF object",
    b"MZ": "Windows program",
    b"!<arch>\n": "ar archive",
    b"!<thin>\n": "ar archive",
    b"\0asm": "WebAssembly module",
    b"\xca\xfe\xba\xbe": "Mach-O or Java class",
    b"\xce\xfa\xed\xfe": "Mach-O object",
    b"\xcf\xfa\xed\xfe": "Mach-O object",
    b"BC\xc0\xde": "LLVM bitcode",
}
# Crates that must never be more than an empty stand-in.
STUB_ONLY = re.compile(r"^(openssl-src|windows_\w+|winapi-\w+)-\d")


def problem(name, head):
    if SUFFIX.search(name):
        return "name of a prebuilt file"
    for magic, kind in MAGIC.items():
        # Two letters are too common in text; "MZ" counts only in binary data.
        if head.startswith(magic) and (magic != b"MZ" or b"\0" in head):
            return kind
    return None


def tar_files(path):
    with tarfile.open(path) as tar:
        for member in tar:
            if member.isfile():
                yield member.name, tar.extractfile(member).read(64)
            elif not member.isdir():
                yield member.name, None


def dir_files(path):
    for folder, dirs, names in os.walk(path):
        for name in dirs + names:
            full = os.path.join(folder, name)
            if os.path.islink(full):
                yield full, None
            if os.path.islink(full) or name in dirs:
                continue
            with open(full, "rb") as fh:
                yield os.path.relpath(full, os.path.dirname(os.path.abspath(path))), fh.read(64)


def check(path):
    found, count, crates = [], 0, set()
    for name, head in (dir_files if os.path.isdir(path) else tar_files)(path):
        count += 1
        if head is None:
            found.append(f"{name}: link or special file")
            continue
        parts = name.removeprefix("./").split("/")
        if len(parts) > 2:
            crates.add(parts[1])
            if STUB_ONLY.match(parts[1]) and head and not parts[-1].startswith((".cargo", "Cargo.")):
                found.append(f"{name}: {parts[1]} should be a stub")
                continue
        why = problem(name, head)
        if why:
            found.append(f"{name}: {why}")
    if len(crates) < 100:
        found.append(f"only {len(crates)} crates in {path}; this is not the vendor tree")
    for line in found:
        print(f"FAIL {line}", file=sys.stderr)
    print(f"{path}: {count} files, {len(crates)} crates, {len(found)} problems")
    return not found


def main(argv):
    if len(argv) < 2:
        raise SystemExit(__doc__)
    results = [check(path) for path in argv[1:]]
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
