#!/usr/bin/env python3
"""Prove the pinned Bergamot source was compiled on this runner.

The locked dev shell uses a distinct derivation attribute so Nix cannot
substitute the cache copy; the engine on PATH must come from that build, and its
build log must contain compiler output.
"""

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROVENANCE = json.loads((HERE / "model-provenance.json").read_text())["engine"]


def report(message):
    print(f"BERGAMOT-SOURCE-BUILD: {message}", flush=True)


def fail(message):
    report(f"FAIL: {message}")
    return 1


def main():
    derivation = os.environ.get("LIGHTNING_BERGAMOT_DRV")
    store_path = os.environ.get("LIGHTNING_BERGAMOT_ENGINE_STORE")
    source = os.environ.get("LIGHTNING_BERGAMOT_SOURCE_DIR")
    if not derivation or not store_path or not source:
        return fail("the locked dev shell did not export the pinned source build")
    if not Path(derivation).is_file():
        return fail(f"pinned Bergamot derivation is missing: {derivation}")
    if not Path(source).is_dir():
        return fail(f"pinned Bergamot source is missing: {source}")
    engine = shutil.which("translateLocally")
    if not engine:
        return fail("translateLocally is not on PATH")
    if not os.path.realpath(engine).startswith(store_path + os.sep):
        return fail(f"engine {engine} is not from the from-source build {store_path}")

    report(f"translateLocally {PROVENANCE['translate_locally_revision'][:12]} "
           f"(Bergamot {PROVENANCE['bergamot_revision'][:12]}, BUILD_ARCH={PROVENANCE['build_arch']})")
    command = [
        "nix", "--extra-experimental-features", "nix-command flakes",
        "log", derivation,
    ]
    try:
        log = subprocess.run(command, text=True, capture_output=True, timeout=120)
    except subprocess.TimeoutExpired:
        return fail("reading the source build log timed out")
    text = log.stdout + log.stderr
    if log.returncode != 0:
        return fail(f"source build log is unavailable: {text.strip()[-1500:]}")
    compiled = [line for line in text.splitlines()
                if "Building CXX object" in line or "Building C object" in line]
    if not compiled:
        return fail(f"build log has no compiler output: {text.strip()[-1500:]}")
    report(f"compiled {len(compiled)} translation units; output {store_path}")
    report("PASS: pinned source compiled and linked on this runner")
    return 0


if __name__ == "__main__":
    sys.exit(main())
