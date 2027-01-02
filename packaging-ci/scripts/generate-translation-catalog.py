#!/usr/bin/env python3
"""Pin Mozilla's released translation models from a saved registry snapshot."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import sys
import urllib.request
import zlib

REGISTRY_URL = (
    "https://storage.googleapis.com/moz-fx-translations-data--303e-prod-translations-data"
    "/db/models.json"
)
LANGUAGES = "ar cs de es et fi fr he it ja ko lt lv nl pl pt ru sv tr uk zh".split()
ARCHITECTURES = ("tiny", "base", "base-memory")
CHUNK_SIZE = 1024 * 1024


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def download(url, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    partial = destination.with_suffix(".partial")
    request = urllib.request.Request(url, headers={"Accept-Encoding": "identity"})
    try:
        with urllib.request.build_opener(NoRedirect()).open(request, timeout=60) as response:
            with partial.open("wb") as target:
                while chunk := response.read(CHUNK_SIZE):
                    target.write(chunk)
        partial.replace(destination)
    finally:
        partial.unlink(missing_ok=True)


def measure(stream):
    digest = hashlib.sha256()
    size = 0
    while chunk := stream.read(CHUNK_SIZE):
        size += len(chunk)
        digest.update(chunk)
    return size, digest.hexdigest()


def measure_unpacked(stream, limit):
    decoder = zlib.decompressobj(zlib.MAX_WBITS + 16)
    digest = hashlib.sha256()
    size = 0
    while chunk := stream.read(CHUNK_SIZE):
        while chunk:
            data = decoder.decompress(chunk, min(CHUNK_SIZE, limit - size + 1))
            size += len(data)
            if size > limit:
                raise ValueError("unpacked size exceeds limit")
            digest.update(data)
            if decoder.eof:
                if decoder.unused_data or stream.read(1):
                    raise ValueError("bytes after the gzip stream")
                return size, digest.hexdigest()
            chunk = decoder.unconsumed_tail
    raise ValueError("truncated gzip stream")


def measure_file(base_url, cache, file):
    path = file["path"]
    if not re.fullmatch(r"models/(?:[A-Za-z0-9._-]+/)+[A-Za-z0-9._-]+\.gz", path):
        raise ValueError(f"unexpected model path: {path}")
    if any(part in (".", "..") for part in path.split("/")):
        raise ValueError(f"unsafe model path: {path}")
    url = f"{base_url}/{path}"
    cached = cache / path
    if not cached.exists():
        download(url, cached)
    with cached.open("rb") as stream:
        size, sha256 = measure(stream)
        stream.seek(0)
        limit = file.get("uncompressedSize", 128 * CHUNK_SIZE)
        if not isinstance(limit, int) or limit <= 0:
            raise ValueError(f"{path}: invalid registry uncompressed size")
        unpacked_size, unpacked_sha256 = measure_unpacked(stream, limit)
    for key, actual in (
        ("size", size), ("hash", sha256),
        ("uncompressedSize", unpacked_size), ("uncompressedHash", unpacked_sha256),
    ):
        if key in file and actual != file[key]:
            raise ValueError(f"{path}: registry {key} mismatch")
    if min(size, unpacked_size) <= 0:
        raise ValueError(f"{path}: empty file")
    return {
        "compression": "gzip",
        "name": PurePosixPath(path).name.removesuffix(".gz"),
        "sha256": sha256,
        "size": size,
        "unpackedSha256": unpacked_sha256,
        "unpackedSize": unpacked_size,
        "url": url,
    }


def select_model(entries):
    released = [
        model for model in entries
        if model["releaseStatus"] in ("Release", "Release Desktop", "Release Android")
        and model["architecture"] in ARCHITECTURES
    ]
    return min(released, default=None, key=lambda model: (
        ARCHITECTURES.index(model["architecture"]),
        model["releaseStatus"] == "Release Android",
        -model.get("metrics", {}).get("flores200-plus", {}).get("comet22", 0),
        model["files"]["model"]["path"],
    ))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--registry", type=Path, required=True, help=f"snapshot of {REGISTRY_URL}")
    parser.add_argument("--cache", type=Path, required=True, help="directory for downloaded data")
    parser.add_argument("--output", type=Path, default=Path("data/ai/catalog/translation.json"))
    args = parser.parse_args()
    snapshot = args.registry.read_bytes()
    registry = json.loads(snapshot)
    base_url = registry["baseUrl"].rstrip("/")
    if base_url != REGISTRY_URL.removesuffix("/db/models.json"):
        raise ValueError("unexpected registry base URL")

    models = []
    missing = []
    pairs = sorted(pair for language in LANGUAGES for pair in (f"en-{language}", f"{language}-en"))
    with ThreadPoolExecutor(max_workers=8) as pool:
        pending = []
        for pair in pairs:
            model = select_model(registry["models"].get(pair, []))
            if not model:
                missing.append(pair)
                continue
            source, target = pair.split("-")
            if (source, target) != (model["sourceLanguage"], model["targetLanguage"]):
                raise ValueError(f"registry language mismatch: {pair}")
            files = model["files"]
            vocab = {"vocab"} if "vocab" in files else {"srcVocab", "trgVocab"}
            if files.keys() != {"model", "lexicalShortlist"} | vocab:
                raise ValueError(f"unexpected files: {pair}")
            if not files["model"].get("uncompressedHash"):
                raise ValueError(f"missing registry model hash: {pair}")
            futures = [
                pool.submit(measure_file, base_url, args.cache, file)
                for file in files.values()
            ]
            pending.append((pair, source, target, model["architecture"], futures))

        for pair, source, target, architecture, futures in pending:
            models.append({
                "allowedHosts": ["storage.googleapis.com"],
                "capabilities": ["translation"],
                "engine": "bergamot",
                "files": sorted((future.result() for future in futures), key=lambda file: file["name"]),
                "format": "bergamot",
                "homepage": "https://github.com/mozilla/translations",
                "id": f"mozilla-{pair}-{architecture}",
                "languagePairs": [[source, target]],
                "languages": [source, target],
                "license": "MPL-2.0 (repository)",
                "licenseUrl": "https://github.com/mozilla/translations#firefox-translations",
                "publisher": "Mozilla",
            })
            print(pair, architecture, file=sys.stderr)

    result = {
        "models": models,
        "registry": {
            "generated": registry["generated"],
            "sha256": hashlib.sha256(snapshot).hexdigest(),
            "url": REGISTRY_URL,
        },
    }
    args.output.write_bytes((json.dumps(result, indent=2, sort_keys=True) + "\n").encode())
    print("Directions without a release: " + (", ".join(missing) or "none"), file=sys.stderr)


if __name__ == "__main__":
    main()
