# Installed Bergamot translator library prefix for the local-AI helper.
# translateLocally's pinned source vendors the reviewed Bergamot revision; the
# application build is only the build vehicle, never linked into the GUI.
{ pkgs }:
let
  prefixScript = pkgs.writeText "bergamot-prefix.py" ''
    import json
    import os
    import shlex
    import shutil
    import sys
    from pathlib import Path

    src = Path(sys.argv[1])
    build = Path(sys.argv[2])
    out = Path(sys.argv[3])
    external_dirs = [Path(p) for p in sys.argv[4].split(":") if p]

    HEADERS = {".h", ".hpp", ".hh", ".hxx", ".inl", ".inc", ".def", ".tcc"}


    def fail(message):
        sys.stderr.write("bergamot-prefix: " + message + "\n")
        sys.exit(1)


    def under(path, root):
        try:
            path.relative_to(root)
            return True
        except ValueError:
            return False


    def copy_headers(root, dest):
        root = Path(root)
        for dirpath, dirnames, filenames in os.walk(root):
            if ".git" in dirnames:
                dirnames.remove(".git")
            for name in filenames:
                if Path(name).suffix in HEADERS:
                    target = dest / Path(dirpath).relative_to(root) / name
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(os.path.join(dirpath, name), target)


    def find_library(names):
        for directory in external_dirs:
            for name in names:
                for suffix in (".so", ".a"):
                    candidate = directory / (name + suffix)
                    if candidate.exists():
                        return str(candidate.resolve())
        return None


    include_out = out / "include" / "bergamot"
    lib_out = out / "lib"
    share_out = out / "share" / "bergamot"
    for directory in (include_out, lib_out, share_out):
        directory.mkdir(parents=True, exist_ok=True)

    compile_commands = build / "compile_commands.json"
    if not compile_commands.is_file():
        fail("compile_commands.json is missing from the build tree")

    entries = json.loads(compile_commands.read_text())
    marker = "3rd_party/bergamot-translator/src/"
    source_roots = set()
    build_roots = set()
    for entry in entries:
        filename = entry.get("file", "").replace("\\", "/")
        if marker not in filename:
            continue
        arguments = entry.get("arguments")
        if not arguments:
            arguments = shlex.split(entry.get("command", ""))
        directory = Path(entry.get("directory", build))
        index = 0
        while index < len(arguments):
            argument = arguments[index]
            include = None
            if argument in ("-I", "-isystem", "-iquote"):
                if index + 1 < len(arguments):
                    include = arguments[index + 1]
            elif argument.startswith("-I"):
                include = argument[2:]
            elif argument.startswith("-isystem"):
                include = argument[len("-isystem"):]
            if include:
                candidate = Path(include)
                if not candidate.is_absolute():
                    candidate = directory / candidate
                try:
                    candidate = candidate.resolve()
                except OSError:
                    pass
                if under(candidate, src):
                    source_roots.add(candidate)
                elif under(candidate, build):
                    build_roots.add(candidate)
            index += 1

    bergamot = src / "3rd_party" / "bergamot-translator"
    bergamot_build = build / "3rd_party" / "bergamot-translator"
    source_roots = {path for path in source_roots if under(path, bergamot)}
    build_roots = {path for path in build_roots if under(path, bergamot_build)}
    if not source_roots:
        fail("no Bergamot include roots were found in compile_commands.json")

    include_dirs = []
    common = Path(os.path.commonpath([str(path) for path in source_roots]))
    copy_headers(common, include_out / "tree")
    for path in sorted(source_roots):
        include_dirs.append(include_out / "tree" / path.relative_to(common))
    if build_roots:
        common = Path(os.path.commonpath([str(path) for path in build_roots]))
        copy_headers(common, include_out / "build")
        for path in sorted(build_roots):
            include_dirs.append(include_out / "build" / path.relative_to(common))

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
    (share_out / "runtime-lib-dirs.txt").write_text("".join(directory + "\n" for directory in runtime_dirs))
  '';
in
pkgs.translatelocally.overrideAttrs (old: {
  pname = "bergamot-translator-prefix";

  # A distinct attribute forces the source compile instead of a cache hit.
  LIGHTNING_BERGAMOT_PROOF = "1";

  cmakeFlags = (old.cmakeFlags or [ ]) ++ [ "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON" ];
  nativeBuildInputs = (old.nativeBuildInputs or [ ]) ++ [ pkgs.python3 ];

  postInstall = (old.postInstall or "") + ''
    python3 ${prefixScript} "$sourceRoot" "$PWD" "$out" \
      "${pkgs.lib.makeLibraryPath [ pkgs.blas pkgs.pcre2 pkgs.gperftools ]}"
  '';

  meta = (old.meta or { }) // {
    description = "Bergamot translator library install prefix";
  };
})
