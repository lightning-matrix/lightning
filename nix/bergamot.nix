# Installed Bergamot translator library prefix for the local-AI helper.
# translateLocally's pinned source vendors the reviewed Bergamot revision; the
# application build is only the build vehicle, never linked into the GUI.
{ pkgs }:
let
  prefixScript = pkgs.writeText "bergamot-prefix.py" ''
    import os
    import re
    import shutil
    import sys
    from pathlib import Path

    src = Path(sys.argv[1])
    build = Path(sys.argv[2])
    out = Path(sys.argv[3])
    external_dirs = [Path(p) for p in sys.argv[4].split(":") if p]

    HEADERS = {".h", ".hpp", ".hh", ".hxx", ".inl", ".inc", ".def", ".tcc"}
    INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.MULTILINE)


    def fail(message):
        sys.stderr.write("bergamot-prefix: " + message + "\n")
        sys.exit(1)


    def headers(base):
        found = []
        for dirpath, dirnames, filenames in os.walk(base):
            if ".git" in dirnames:
                dirnames.remove(".git")
            for name in filenames:
                if Path(name).suffix in HEADERS:
                    full = Path(dirpath) / name
                    found.append(full.relative_to(base))
        return found


    def copy_headers(base, files, dest):
        for relative in files:
            target = dest / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(base / relative, target)


    def find_library(names):
        for directory in external_dirs:
            for name in names:
                for suffix in (".so", ".a"):
                    candidate = directory / (name + suffix)
                    if candidate.exists():
                        return str(candidate.resolve())
        return None


    bergamot = src / "3rd_party" / "bergamot-translator"
    bergamot_build = build / "3rd_party" / "bergamot-translator"
    if not bergamot.is_dir():
        fail("Bergamot source is missing: " + str(bergamot))

    include_out = out / "include" / "bergamot"
    lib_out = out / "lib"
    share_out = out / "share" / "bergamot"
    for directory in (include_out, lib_out, share_out):
        directory.mkdir(parents=True, exist_ok=True)

    # The upstream targets expose the pinned build's closure through directory
    # include properties; derive the same roots from the headers themselves.
    trees = []
    source_files = headers(bergamot)
    copy_headers(bergamot, source_files, include_out / "tree")
    trees.append(("tree", bergamot, source_files))
    if bergamot_build.is_dir():
        build_files = headers(bergamot_build)
        copy_headers(bergamot_build, build_files, include_out / "build")
        trees.append(("build", bergamot_build, build_files))

    by_name = {}
    for kind, base, files in trees:
        for relative in files:
            by_name.setdefault(relative.name, []).append((kind, relative))

    include_dirs = []
    seen = set()
    for kind, base, files in trees:
        for relative in files:
            try:
                text = (base / relative).read_text(errors="ignore")
            except OSError:
                continue
            for target in INCLUDE.findall(text):
                target = target.replace("\\", "/")
                if target.startswith("./"):
                    target = target[2:]
                matches = [entry for entry in by_name.get(Path(target).name, [])
                           if entry[1].as_posix() == target
                           or entry[1].as_posix().endswith("/" + target)]
                if not matches:
                    continue
                for match_kind, match_relative in matches:
                    root = match_relative.as_posix()[:-len(target)].rstrip("/")
                    key = (match_kind, root)
                    if key not in seen:
                        seen.add(key)
                        include_dirs.append(include_out / match_kind / root)

    for root in (include_out / "tree", include_out / "tree" / "src"):
        if root.is_dir() and all(root != existing for existing in include_dirs):
            include_dirs.insert(0, root)
    if not include_dirs:
        fail("no public include roots were found")

    archives = sorted(build.rglob("*.a"))
    if not archives:
        fail("no static libraries were built")
    used_names = set()
    installed_archives = []
    for archive in archives:
        name = archive.name
        if name in used_names:
            name = archive.parent.name + "-" + name
        used_names.add(name)
        target = lib_out / name
        shutil.copyfile(archive, target)
        installed_archives.append(str(target))

    external = []
    for names in (("libblas",), ("libcblas",), ("libpcre2-8",), ("libtcmalloc_minimal", "libtcmalloc")):
        found = find_library(names)
        if not found:
            fail("external library not found: " + " or ".join(names))
        external.append(found)

    script = ["GROUP ("]
    script.extend("  " + path for path in installed_archives + external)
    script.append("  -lm -lpthread -ldl")
    script.append(")")
    (lib_out / "libbergamot.a").write_text("\n".join(script) + "\n")

    (share_out / "include-dirs.txt").write_text(
        "".join(os.path.relpath(str(path), out) + "\n" for path in include_dirs))
    runtime_dirs = []
    for path in external:
        directory = str(Path(path).parent)
        if directory not in runtime_dirs:
            runtime_dirs.append(directory)
    (share_out / "runtime-lib-dirs.txt").write_text(
        "".join(directory + "\n" for directory in runtime_dirs))
  '';
in
pkgs.translatelocally.overrideAttrs (old: {
  pname = "bergamot-translator-prefix";

  # A distinct attribute forces the source compile instead of a cache hit.
  LIGHTNING_BERGAMOT_PROOF = "1";

  nativeBuildInputs = (old.nativeBuildInputs or [ ]) ++ [ pkgs.python3 ];

  postInstall = (old.postInstall or "") + ''
    source_dir="$sourceRoot"
    case "$source_dir" in
      /*) ;;
      *) source_dir="$NIX_BUILD_TOP/$source_dir" ;;
    esac
    python3 ${prefixScript} "$source_dir" "$PWD" "$out" \
      "${pkgs.lib.makeLibraryPath [ pkgs.blas pkgs.pcre2 pkgs.gperftools ]}"
  '';

  meta = (old.meta or { }) // {
    description = "Bergamot translator library install prefix";
  };
})
