#!/usr/bin/env python3
"""Prove the installed Bergamot prefix configures, links and runs.

The locked dev shell builds the pinned source into LIGHTNING_BERGAMOT_PREFIX;
this test never reads the source tree. It also checks the find module's two
modes: explicit ON fails when the package is absent, AUTO accepts absence.
"""

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
SMOKE_SOURCE = HERE / "link-smoke"
MODULE_DIR = REPO / "cmake"
ABSENT_ROOT = "/nonexistent-bergamot-prefix"


def report(message):
    print(f"BERGAMOT-LINK-SMOKE: {message}", flush=True)


def fail(message):
    report(f"FAIL: {message}")
    return 1


def cpu_flags():
    try:
        text = Path("/proc/cpuinfo").read_text(errors="replace")
    except OSError:
        return set()
    match = re.search(r"^flags\s*:\s*(.*)$", text, re.MULTILINE)
    return set(match.group(1).split()) if match else set()


def child_env(extra=None):
    env = {key: value for key, value in os.environ.items()
           if key not in ("Bergamot_ROOT", "BERGAMOT_ROOT")}
    env.setdefault("CMAKE_FIND_USE_PACKAGE_REGISTRY", "OFF")
    if extra:
        env.update(extra)
    return env


def configure(cmake, build, mode, root):
    command = [
        cmake, "-S", str(SMOKE_SOURCE), "-B", str(build), "-G", "Ninja",
        f"-DCMAKE_MODULE_PATH={MODULE_DIR}",
        f"-DBERGAMOT_MODE={mode}",
        f"-DBergamot_ROOT={root}",
        "-DCMAKE_PREFIX_PATH=",
        "-DCMAKE_INSTALL_PREFIX=/nonexistent-install-prefix",
        "-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF",
    ]
    return subprocess.run(command, text=True, capture_output=True, timeout=600,
                          env=child_env())


def installed_model():
    root = os.environ.get("LIGHTNING_BERGAMOT_MODEL_DIR")
    if not root:
        return None, "LIGHTNING_BERGAMOT_MODEL_DIR is unset"
    model_dirs = [entry for entry in Path(root).iterdir()
                  if entry.is_dir() and (entry / "model_info.json").is_file()]
    if len(model_dirs) != 1:
        return None, f"expected one installed model under {root}, found {len(model_dirs)}"
    model_dir = model_dirs[0]
    config = model_dir / "config.intgemm8bitalpha.yml"
    if not config.is_file():
        return None, f"model config is missing: {config}"
    return config, None


def check_prefix(prefix):
    manifest = prefix / "share" / "bergamot" / "include-dirs.txt"
    library = prefix / "lib" / "libbergamot.a"
    if not manifest.is_file():
        return f"include manifest is missing: {manifest}"
    if not library.is_file():
        return f"installed library is missing: {library}"
    include_dirs = [line for line in manifest.read_text().splitlines() if line]
    if not include_dirs:
        return "include manifest is empty"
    for relative in include_dirs:
        if not (prefix / relative).is_dir():
            return f"recorded include dir is missing: {relative}"
    if not any((prefix / relative / "translator" / "service.h").is_file()
               for relative in include_dirs):
        return "installed headers do not expose translator/service.h"
    runtime = prefix / "share" / "bergamot" / "runtime-lib-dirs.txt"
    if not runtime.is_file():
        return f"runtime library record is missing: {runtime}"
    return None


def main():
    if "sse4_1" not in cpu_flags():
        return fail("Linux proof requires SSE4.1; the library was not linked")
    if not MODULE_DIR.is_dir():
        return fail(f"find module directory is missing: {MODULE_DIR}")
    prefix_value = os.environ.get("LIGHTNING_BERGAMOT_PREFIX")
    if not prefix_value:
        return fail("LIGHTNING_BERGAMOT_PREFIX is unset")
    prefix = Path(prefix_value)
    if not prefix.is_dir():
        return fail(f"installed prefix is missing: {prefix}")
    prefix_error = check_prefix(prefix)
    if prefix_error:
        return fail(prefix_error)

    cmake = shutil.which("cmake")
    ninja = shutil.which("ninja")
    if not cmake or not ninja:
        return fail("cmake/ninja are not on PATH")

    model_config, model_error = installed_model()
    if model_error:
        return fail(model_error)

    with tempfile.TemporaryDirectory(prefix="bergamot-link-smoke-") as scratch:
        scratch = Path(scratch)

        absent_auto = configure(cmake, scratch / "auto-absent", "AUTO", ABSENT_ROOT)
        if absent_auto.returncode != 0:
            return fail("AUTO mode failed when Bergamot is absent:\n" +
                        (absent_auto.stdout + absent_auto.stderr)[-1500:])
        report("AUTO absence: configure succeeded")

        absent_on = configure(cmake, scratch / "on-absent", "ON", ABSENT_ROOT)
        if absent_on.returncode == 0:
            return fail("ON mode accepted a missing Bergamot package")
        report("ON failure: configure refused the missing package")

        present = configure(cmake, scratch / "present", "ON", prefix)
        if present.returncode != 0:
            return fail("configure against the installed prefix failed:\n" +
                        (present.stdout + present.stderr)[-4000:])
        built = subprocess.run([cmake, "--build", str(scratch / "present")],
                               text=True, capture_output=True, timeout=1800,
                               env=child_env())
        if built.returncode != 0:
            return fail("link against the installed prefix failed:\n" +
                        (built.stdout + built.stderr)[-4000:])

        executable = scratch / "present" / "bergamot-link-smoke"
        if not executable.is_file():
            return fail(f"linked example is missing: {executable}")
        translated = subprocess.run([str(executable), str(model_config), "Hello"],
                                    text=True, capture_output=True, timeout=600,
                                    env=child_env())
        if translated.returncode != 0:
            return fail("linked example failed:\n" +
                        (translated.stdout + translated.stderr)[-4000:])
        if "PASS Hello" not in translated.stdout:
            return fail(f"unexpected linked-example output: {translated.stdout.strip()[-800:]}")

    report("PASS: reproducible include/lib prefix links and translates")
    return 0


if __name__ == "__main__":
    sys.exit(main())
