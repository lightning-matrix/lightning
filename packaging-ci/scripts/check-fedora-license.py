#!/usr/bin/env python3
"""Compare a spec's License tag with the licences of what was linked.

usage: check-fedora-license.py <License expression> <LICENSE.dependencies>
                               <fedora-license-data/data>

The expression comes from "rpmspec -q --srpm --qf '%{license}'" or from the
built package, LICENSE.dependencies from the build, and the third argument from
https://forge.fedoraproject.org/legal/fedora-license-data. Fails when the tag
lacks a term, has one that nothing explains, or when a licence is not allowed.
"""
import os
import re
import sys
import tomllib

# Not from a crate: Lightning itself, and CC0 for content (provider logos and
# AppStream metadata). "blessing" and BSD-3-Clause come from the SQLCipher line.
OWN = {frozenset(["GPL-3.0-or-later"]), frozenset(["CC0-1.0"])}


def terms(expression):
    """The AND-ed terms of an SPDX expression, each a frozenset of OR choices."""
    tokens = re.findall(r"\(|\)|[^\s()]+", expression.replace("/", " OR "))
    position = 0

    def factor():
        nonlocal position
        token = tokens[position]
        position += 1
        if token == "(":
            value = disjunction()
            if tokens[position] != ")":
                raise ValueError(f"unbalanced expression: {expression}")
            position += 1
            return value
        if position < len(tokens) and tokens[position] == "WITH":
            token += " WITH " + tokens[position + 1]
            position += 2
        return {frozenset([token])}

    def conjunction():
        nonlocal position
        value = factor()
        while position < len(tokens) and tokens[position] == "AND":
            position += 1
            value = value | factor()
        return value

    def disjunction():
        nonlocal position
        value = conjunction()
        while position < len(tokens) and tokens[position] == "OR":
            position += 1
            other = conjunction()
            if len(value) != 1 or len(other) != 1:
                raise ValueError(f"AND inside OR is not handled: {expression}")
            value = {next(iter(value)) | next(iter(other))}
        return value

    result = disjunction()
    if position != len(tokens):
        raise ValueError(f"cannot parse: {expression}")
    return result


def load_status(folder):
    status = {}
    for name in os.listdir(folder):
        if name.endswith(".toml"):
            with open(os.path.join(folder, name), "rb") as fh:
                entry = tomllib.load(fh)["license"]
            status[entry["expression"]] = set(entry["status"])
    if len(status) < 300:
        raise SystemExit(f"{folder} is not the Fedora licence data")
    return status


def show(term):
    return " OR ".join(sorted(term))


def main(argv):
    if len(argv) != 4:
        raise SystemExit(__doc__)
    status = load_status(argv[3])
    errors = []

    needed = {}
    with open(argv[2], encoding="utf-8") as fh:
        for line in fh:
            expression, _, crate = line.strip().rpartition(": ")
            if not expression:
                errors.append(f"no licence: {line.strip()}")
                continue
            for term in terms(expression):
                allowed = frozenset(t for t in term if "allowed" in status.get(t, ()))
                if not allowed:
                    errors.append(f"{crate}: no allowed licence in {show(term)}")
                needed.setdefault(allowed, []).append(crate)

    tag = terms(argv[1])
    for term in tag:
        for name in term:
            if name not in status:
                errors.append(f"License tag: {name} is not in Fedora's licence data")
            elif "allowed" not in status[name] and frozenset([name]) not in OWN:
                errors.append(f"License tag: {name} is {', '.join(status[name])}")
    for term, crates in sorted(needed.items(), key=lambda item: show(item[0])):
        if term and term not in tag:
            errors.append(f"License tag lacks ({show(term)}): {', '.join(crates[:5])}")
    for term in sorted(tag - set(needed) - OWN, key=show):
        errors.append(f"License tag has ({show(term)}), which nothing in the build explains")

    for error in errors:
        print(f"FAIL {error}", file=sys.stderr)
    print(f"{len(needed)} different terms in the build, {len(tag)} in the tag, {len(errors)} problems")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
