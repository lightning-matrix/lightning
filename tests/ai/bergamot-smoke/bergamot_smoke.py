#!/usr/bin/env python3
"""Real Bergamot/Marian translation smoke for the Linux x86_64 lane.

The engine and model come from the locked flake dev shell; this test refuses to
run against an unpinned host binary or a model whose bytes do not match the
recorded provenance.
"""

import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROVENANCE = json.loads((HERE / "model-provenance.json").read_text())
ENGINE = "translateLocally"


def report(message):
    print(f"BERGAMOT-SMOKE: {message}", flush=True)


def fail(message):
    report(f"FAIL: {message}")
    return 1


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def cpu_flags():
    try:
        text = Path("/proc/cpuinfo").read_text(errors="replace")
    except OSError:
        return set()
    match = re.search(r"^flags\s*:\s*(.*)$", text, re.MULTILINE)
    return set(match.group(1).split()) if match else set()


def engine_env(model_dir, scratch):
    env = dict(os.environ)
    env["XDG_DATA_DIRS"] = str(model_dir.parents[2])
    env["XDG_DATA_HOME"] = str(scratch / "data")
    env["XDG_CONFIG_HOME"] = str(scratch / "config")
    env["XDG_CACHE_HOME"] = str(scratch / "cache")
    return env


def check_source():
    source = os.environ.get("LIGHTNING_BERGAMOT_SOURCE_DIR")
    if not source:
        return "LIGHTNING_BERGAMOT_SOURCE_DIR is unset"
    root = Path(source)
    for relative, expected in PROVENANCE["engine"]["api_files"].items():
        path = root / relative
        if not path.is_file():
            return f"pinned source file is missing: {relative}"
        got = sha256(path)
        if got != expected:
            return f"pinned source file changed: {relative} is {got}, expected {expected}"
    report(f"source: translateLocally {PROVENANCE['engine']['translate_locally_revision'][:12]} "
           f"vendors Bergamot {PROVENANCE['engine']['bergamot_revision'][:12]}; API files match")
    return None


def check_model():
    model_root = os.environ.get("LIGHTNING_BERGAMOT_MODEL_DIR")
    if not model_root:
        return None, "LIGHTNING_BERGAMOT_MODEL_DIR is unset"
    root = Path(model_root)
    if not root.is_dir():
        return None, f"model directory is missing: {root}"
    model_dirs = [entry for entry in root.iterdir()
                  if entry.is_dir() and (entry / "model_info.json").is_file()]
    expected_name = PROVENANCE["model"]["short_name"]
    if len(model_dirs) != 1:
        return None, f"expected one installed model under {root}, found {len(model_dirs)}"
    model_dir = model_dirs[0]
    info = json.loads((model_dir / "model_info.json").read_text())
    if info.get("shortName") != expected_name:
        return None, f"model short name is {info.get('shortName')!r}, expected {expected_name!r}"
    for name, meta in PROVENANCE["model"]["files"].items():
        path = model_dir / name
        if not path.is_file():
            return None, f"model file is missing: {name}"
        size = path.stat().st_size
        if size != meta["size"]:
            return None, f"model file size changed: {name} is {size}, expected {meta['size']}"
        got = sha256(path)
        if got != meta["sha256"]:
            return None, f"model file hash changed: {name} is {got}, expected {meta['sha256']}"
    report(f"model: {expected_name} {PROVENANCE['model']['license']} "
           f"compressed sha256 {PROVENANCE['model']['compressed_sha256']}; files match")
    return model_dir, None


def run_engine(engine, env, source, timeout=120):
    return subprocess.run(
        [engine, "-m", PROVENANCE["model"]["short_name"]],
        input=source,
        text=True,
        capture_output=True,
        timeout=timeout,
        env=env,
    )


def list_models(engine, env):
    return subprocess.run(
        [engine, "-l"],
        text=True,
        capture_output=True,
        timeout=120,
        env=env,
    )


def main():
    if PROVENANCE["engine"]["cpu_floor"] not in cpu_flags():
        return fail("Linux proof requires SSE4.1; the engine was not started")
    source_error = check_source()
    if source_error:
        return fail(source_error)
    model_dir, model_error = check_model()
    if model_error:
        return fail(model_error)
    engine = shutil.which(ENGINE)
    store = os.environ.get("LIGHTNING_BERGAMOT_ENGINE_STORE")
    if not engine or not store or not Path(engine).resolve().is_relative_to(Path(store).resolve()):
        return fail(f"{ENGINE} on PATH does not belong to the pinned source build")
    with tempfile.TemporaryDirectory(prefix="bergamot-smoke-") as scratch:
        return exercise_model(engine, engine_env(model_dir, Path(scratch)))


def exercise_model(engine, env):
    listed = list_models(engine, env)
    if listed.returncode != 0:
        return fail(f"{ENGINE} -l failed: {listed.stderr.strip()[-800:]}")
    if PROVENANCE["model"]["short_name"] not in listed.stdout:
        return fail(f"{ENGINE} does not list the pinned model: {listed.stdout.strip()[-800:]}")

    translated = run_engine(engine, env, "Bonjour\n")
    if translated.returncode != 0:
        return fail(f"translation failed: {translated.stderr.strip()[-1200:]}")
    output = translated.stdout.strip()
    if output != "Hello":
        return fail(f"unexpected translation for Bonjour: {output!r}")

    cancellation_input = ("Bonjour le monde. " * 20000).strip() + "\n"
    process = subprocess.Popen(
        [engine, "-m", PROVENANCE["model"]["short_name"]],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=env,
    )
    process.stdin.write(cancellation_input)
    process.stdin.close()
    time.sleep(0.2)
    process.send_signal(signal.SIGTERM)
    try:
        returncode = process.wait(timeout=10)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()
        return fail("cancelled engine did not exit within 10 s of SIGTERM")
    if returncode != -signal.SIGTERM:
        return fail(f"cancelled engine exited with {returncode}, expected SIGTERM (-15)")

    report("PASS: model load + fr->en translation + process-level cancellation")
    return 0


if __name__ == "__main__":
    sys.exit(main())
