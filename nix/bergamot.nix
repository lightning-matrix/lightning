# Installed Bergamot translator library prefix for the local-AI helper.
# translateLocally's pinned source vendors the reviewed Bergamot revision; the
# application build is only the build vehicle, never linked into the GUI.
{ pkgs }:
let
  prefixScript = pkgs.writeText "bergamot-prefix.py" ''
    import os
    import shutil
    import sys
    from pathlib import Path

    src = Path(sys.argv[1])
    build = Path(sys.argv[2])
    out = Path(sys.argv[3])
    external_dirs = [Path(p) for p in sys.argv[4].split(":") if p]

    # Some public headers embed an implementation unit (spdlog's format.cc,
    # the batching pool's .cpp); they travel with the headers they belong to.
    TREE_FILES = {".h", ".hpp", ".hh", ".hxx", ".inl", ".inc", ".def", ".tcc",
                  ".c", ".cc", ".cpp"}


    def fail(message):
        sys.stderr.write("bergamot-prefix: " + message + "\n")
        sys.exit(1)


    def tree_files(base):
        found = []
        for dirpath, dirnames, filenames in os.walk(base):
            if ".git" in dirnames:
                dirnames.remove(".git")
            for name in filenames:
                if Path(name).suffix in TREE_FILES:
                    full = Path(dirpath) / name
                    found.append(full.relative_to(base))
        return found


    def copy_files(base, files, dest):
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

    # The pinned build's public include roots, in the order its targets expose
    # them. Naming them explicitly stops a header such as translator/logging.h
    # from resolving into an unrelated tree that also has a file of that name.
    source_roots = [
        "",
        "src",
        "3rd_party/marian-dev/src",
        "3rd_party/marian-dev/src/3rd_party",
        "3rd_party/marian-dev/src/3rd_party/SQLiteCpp/include",
        "3rd_party/marian-dev/src/3rd_party/sentencepiece",
        "3rd_party/marian-dev/src/3rd_party/sentencepiece/third_party/protobuf-lite",
        "3rd_party/marian-dev/src/3rd_party/fbgemm/include",
        "3rd_party/marian-dev/src/3rd_party/intgemm",
        "3rd_party/marian-dev/src/3rd_party/ruy",
        "3rd_party/ssplit-cpp/src/ssplit",
    ]
    build_roots = [
        "3rd_party/bergamot-translator/src/translator",
        "3rd_party/bergamot-translator/3rd_party/marian-dev/src/3rd_party/intgemm",
        "3rd_party/bergamot-translator/3rd_party/marian-dev/src/3rd_party/sentencepiece",
    ]
    copy_files(bergamot, tree_files(bergamot), include_out / "tree")
    if bergamot_build.is_dir():
        copy_files(bergamot_build, tree_files(bergamot_build), include_out / "build")

    include_dirs = []
    for kind, roots in (("tree", source_roots), ("build", build_roots)):
        for relative in roots:
            root = include_out / kind / relative
            if root.is_dir():
                include_dirs.append(root)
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
