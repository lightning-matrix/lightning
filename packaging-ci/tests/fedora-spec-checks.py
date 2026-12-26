#!/usr/bin/env python3
"""The spec for Fedora's own repositories must match the tree it builds.

Run by test-copr-spec-parity.py. rpm is not needed: this reads files only. The
fedora-review CI job builds the package.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
REPO = os.path.join(ROOT, "..")
errors = []


def check(ok, message):
    if ok:
        print(f"  ok: {message}")
    else:
        sys.stdout.flush()
        print(f"  FAIL: {message}", file=sys.stderr)
        errors.append(message)


def read(*parts, base=REPO):
    with open(os.path.join(base, *parts), encoding="utf-8") as fh:
        return fh.read()


def tags(text, tag):
    return [m.group(1).strip() for m in re.finditer(rf"^{tag}:\s*(.+)$", text, re.M)]


def section(text, name):
    start = re.search(rf"^%{name}\b.*$", text, re.M).end()
    end = re.search(r"^%(description|prep|build|install|check|files|changelog)\b",
                    text[start:], re.M)
    return text[start:start + end.start()] if end else text[start:]


spec = read("packaging", "fedora", "lightning-matrix.spec", base=ROOT)
code = re.sub(r"^#.*\n", "", spec, flags=re.M)
release = read("packaging", "rpm", "lightning.spec", base=ROOT)
cmake = read("CMakeLists.txt") + "".join(
    read("cmake", name) for name in sorted(os.listdir(os.path.join(REPO, "cmake")))
    if name.endswith(".cmake"))
lock = read("rust", "Cargo.lock")


def locked(crate):
    return re.findall(rf'^name = "{re.escape(crate)}"\nversion = "([^"]+)"', lock, re.M)


# --- the same dlopen'd runtime dependencies as the release RPM ---------------
def elements(text):
    return set(re.findall(r"%\{gst_element (\w+)\}", "\n".join(tags(text, "Requires"))))


# Fedora has both AAC decoders in one package, so faad alone is enough here.
check(len(elements(code)) >= 15 and elements(code) == elements(release) - {"fdkaacdec"},
      f"it requires the release RPM's GStreamer elements ({len(elements(code))})")
imports = set()
for folder, _dirs, names in os.walk(os.path.join(REPO, "qml")):
    for name in names:
        if name.endswith(".qml"):
            with open(os.path.join(folder, name), encoding="utf-8") as fh:
                imports |= set(re.findall(r"^import (Qt[A-Za-z.]+)\b", fh.read(), re.M))
modules = set(re.findall(r"qt6qml\(([^)]+)\)", "\n".join(tags(code, "Requires"))))
check(len(imports) >= 5 and imports <= modules,
      f"it requires every Qt QML module the interface imports ({sorted(imports - modules)})")
check("font(materialsymbolsrounded)" in tags(code, "Requires"),
      "it requires the icon font, which the build does not contain")

# --- CMake options ------------------------------------------------------------
used = dict(re.findall(r"-D(LIGHTNING_\w+|ENABLE_RUST_SDK_BACKEND)=(\S+)", section(code, "build")
                       + code[:code.index("Name:")]))
for option, value in {
        "ENABLE_RUST_SDK_BACKEND": "ON", "LIGHTNING_RUST_ONLY": "ON",
        "LIGHTNING_REQUIRE_WEBRTC": "ON", "LIGHTNING_REQUIRE_QT_SVG": "ON",
        "LIGHTNING_ENABLE_UPDATER": "OFF", "LIGHTNING_ENABLE_LOCAL_AI": "OFF",
        "LIGHTNING_ENABLE_DEEPFILTERNET": "OFF", "LIGHTNING_SYSTEM_FONTS": "ON",
        "LIGHTNING_SYSTEM_RNNOISE": "ON", "LIGHTNING_SYSTEM_OPENSSL": "ON",
        "LIGHTNING_INSTALL_APP_ID_FILES": "ON", "LIGHTNING_PORTABLE_QT_ABI": "ON",
}.items():
    check(used.get(option) == value, f"it configures {option}={value}")
check("LIGHTNING_SYSTEM_SQLCIPHER" in used, "it sets LIGHTNING_SYSTEM_SQLCIPHER from its bcond")
# CMake only warns about an option it does not know.
unknown = {o for o in used if not re.search(rf"\b(option|set)\(\s*{o}\b", cmake)}
NEW = {"LIGHTNING_SYSTEM_FONTS", "LIGHTNING_SYSTEM_RNNOISE", "LIGHTNING_SYSTEM_SQLCIPHER",
       "LIGHTNING_SYSTEM_OPENSSL", "LIGHTNING_INSTALL_APP_ID_FILES"}
# All of them, or none on a branch from before they were added.
check(unknown in (set(), NEW), f"CMake knows every option it passes (unknown: {sorted(unknown)})")
if unknown:
    print("  note: this tree does not have the system-library options yet")

# --- Fedora's flags and macros -----------------------------------------------
for forbidden, why in {
        r"%global\s+debug_package": "it builds debuginfo",
        r"_lto_cflags": "it keeps Fedora's LTO setting",
        r"unset\s+\w*FLAGS": "it unsets no compiler or linker flags",
        r"\b(RUST|C|CXX|LD)FLAGS=": "it overrides no compiler or linker flags",
        r"^(Obsoletes|ExclusiveArch):": "it has no Obsoletes and no ExclusiveArch",
        r"suse_version": "it has no openSUSE branch",
        r"GIPHY|KLIPY": "it carries no GIF provider keys",
        r"lightning-updater": "it ships no updater",
        r"%cargo_generate_buildrequires": "it does not mix vendored and packaged crates",
}.items():
    check(not re.search(forbidden, code, re.M), why)
for needed in ("%autorelease", "%autochangelog", "%cargo_prep -v vendor",
               "%cargo_license_summary -n -f %{rust_features}",
               "%{cargo_license -n -f %{rust_features}} >../LICENSE.dependencies",
               "%cargo_vendor_manifest", "ExcludeArch:    %{ix86}",
               "desktop-file-validate", "appstream-util validate-relax --nonet"):
    check(needed in code, f"it uses {needed}")
check(re.search(r"^%license .*rust/cargo-vendor\.txt", code, re.M) is not None,
      "cargo-vendor.txt is a licence file, from which rpm generates the bundled provides")

# --- what it removes and copies in %prep exists ---------------------------------
prep = section(code, "prep")
for path in ("data/fonts", "third_party/rnnoise", "third_party/deepfilternet",
             "rust/patched/matrix-sdk-0.20.0-lightning/LICENSE", "data/README.md"):
    check(path in prep and os.path.exists(os.path.join(REPO, path)), f"%prep's {path} exists")
patched = os.path.join(REPO, "rust", "patched")
for crate in sorted(os.listdir(patched)):
    if os.path.isdir(os.path.join(patched, crate)):
        check(os.path.isfile(os.path.join(patched, crate, "LICENSE")),
              f"rust/patched/{crate} has its licence text")

# --- bundled versions follow Cargo.lock -----------------------------------------
provides = dict(re.findall(r"^Provides:\s+bundled\(([\w-]+)\) = (\S+)$", code, re.M))
check(locked("blake3") == [provides.get("blake3")], "bundled(blake3) is the locked version")
source = locked("sqlcipher-src")
check(len(source) == 1 and f"+sqlcipher-{provides.get('sqlcipher')}-sqlite-"
      f"{provides.get('sqlite')}-" in source[0],
      f"bundled(sqlcipher) and bundled(sqlite) are the locked versions ({source})")
check(any(s.endswith(f"/v{provides.get('sqlcipher')}/sqlcipher-{provides.get('sqlcipher')}.tar.gz")
          for s in tags(code, "Source2")), "Source2 is that SQLCipher release")
# The crate version does not name the library; read it in its base.h on a bump.
check((locked("aws-lc-sys"), provides.get("aws-lc")) == (["0.47.0"], "5.12.0"),
      "bundled(aws-lc) belongs to the locked aws-lc-sys")

# --- the vendor tarball has the crates of the features the spec builds ------------
vendor_script = read("scripts", "make-fedora-vendor-tarball.sh", base=ROOT)
features = re.search(r"^FEATURES=(\S+)$", vendor_script, re.M).group(1)
check(f"%else\n%global rust_features {features}\n%endif" in code,
      f"spec and vendor tarball use the same crate features ({features})")
for crate in re.findall(r"^    '(\S+) \S+'", vendor_script, re.M):
    check(len(locked(crate)) > 0, f"the crate {crate} the tarball trims is still locked")

# --- the tests %check runs exist ---------------------------------------------------
names = re.search(r"^for name in ((?:.|\n)*?); do$", section(code, "check"), re.M)
names = names.group(1).replace("\\", " ").split()
check(len(names) >= 5, f"%check runs some tests ({len(names)})")
for name in names:
    check(re.search(rf"add_test\(NAME {name} COMMAND {name}-test\)", cmake) is not None,
          f"the test {name} exists")

# --- the icon font package ------------------------------------------------------------
fonts = read("packaging", "fedora", "google-material-symbols-fonts.spec", base=ROOT)
families = re.findall(r"^%global fontfamily(\d)\s+(.+)$", fonts, re.M)
check(len(families) == 3 and "Material Symbols Rounded" in dict(families).values(),
      "the icon font spec packages the three styles")
check('"Material Symbols Rounded"' in read("qml", "AppTheme.qml"),
      "the interface draws its icons with the family that spec packages")
for number, family in families:
    conf = re.search(rf"^Source1{number}:\s+(\S+)$", fonts, re.M).group(1)
    check(conf == "65-google-" + family.lower().replace(" ", "-") + "-fonts.conf"
          and f"<family>{family}</family>" in read("packaging", "fedora", conf, base=ROOT),
          f"{conf} is the fontconfig file of {family}")

# --- the helpers --------------------------------------------------------------------
manifest_tool = os.path.join(ROOT, "scripts", "fedora-vendor-manifest.py")
tarball_tool = os.path.join(ROOT, "scripts", "check-fedora-vendor-tarball.py")


def run(tool, *args, stdin=""):
    return subprocess.run([sys.executable, "-B", tool, *args], input=stdin,
                          capture_output=True, text=True, check=False)


with tempfile.TemporaryDirectory() as tmp:
    crates = [f"crate{i} v1.0.{i}" for i in range(120)]
    tree = "\n".join(
        ["matrix-client-rust v1.0.0 (/b/lightning/rust)",
         "matrix-sdk v0.20.0 (/b/lightning/rust/patched/matrix-sdk-0.20.0-lightning)",
         "macro-crate v2.0.0+up.1 (proc-macro)", "crate0 v1.0.0 (*)"] + crates) + "\n"
    manifest = os.path.join(tmp, "cargo-vendor.txt")
    licenses = os.path.join(tmp, "LICENSE.dependencies")

    def write_inputs(vendored):
        with open(manifest, "w", encoding="utf-8") as fh:
            fh.write("\n".join(vendored) + "\n")
        with open(licenses, "w", encoding="utf-8") as fh:
            fh.write("".join(f"MIT: {c}\n" for c in crates + ["windows-sys v0.61.0"])
                     + "MIT OR Apache-2.0: matrix-client-rust v1.0.0\n"
                     "Apache-2.0: matrix-sdk v0.20.0 ( OR b OR lightning OR rust OR patched)\n")

    unused = ["windows-sys v0.61.0", "deep_filter v0.5.7-pre (/b/lightning/third_party/x)"]
    write_inputs(crates + ["macro-crate v2.0.0+up.1"] + unused)
    result = run(manifest_tool, manifest, licenses, stdin=tree)
    listed = read(manifest, base="").splitlines()
    check(result.returncode == 0 and "matrix-sdk v0.20.0" in listed
          and "macro-crate v2.0.0+up.1" in listed and len(listed) == 122,
          "the manifest gains the patched crates and loses the unused ones")
    # cargo2rpm's generator accepts "name vX.Y.Z" and a git suffix, nothing else.
    check(all(re.fullmatch(r"[A-Za-z][\w-]* v\d+\.\d+\.\d+[\w.+-]*", c) for c in listed),
          "every manifest line is one the provides generator can parse")
    text = read(licenses, base="")
    check("windows-sys" not in text and "matrix-client-rust v1.0.0" in text
          and "Apache-2.0: matrix-sdk v0.20.0 (with local changes)" in text,
          "the licence list has the crates of the build only")
    write_inputs(crates)
    check(run(manifest_tool, manifest, licenses, stdin=tree).returncode != 0,
          "a crate that is built but not vendored is an error")
    check(run(manifest_tool, manifest, stdin="").returncode != 0, "an empty cargo tree is an error")

    vendor = os.path.join(tmp, "vendor")
    for i in range(120):
        os.makedirs(os.path.join(vendor, f"crate{i}-1.0.{i}", "src"))
        with open(os.path.join(vendor, f"crate{i}-1.0.{i}", "src", "lib.rs"), "wb") as fh:
            fh.write(b"// source\n")
    check(run(tarball_tool, vendor).returncode == 0, "a clean vendor tree passes the binary check")
    for name, data in (("src/x.a", b""), ("src/x.lib", b""), ("src/x.dll", b""),
                       ("src/x.so.1", b""), ("src/x.o", b""), ("src/x.wasm", b""),
                       ("src/data", b"\x7fELF\x02\x01"), ("src/data", b"!<arch>\n"),
                       ("src/data", b"\0asm\x01\0\0\0")):
        path = os.path.join(vendor, "crate7-1.0.7", name)
        with open(path, "wb") as fh:
            fh.write(data)
        check(run(tarball_tool, vendor).returncode == 1, f"the binary check refuses {name} {data!r}")
        os.remove(path)

# --- no compiled Python in the tree (it would be in Source0) -------------------------
if os.path.exists(os.path.join(REPO, ".git")) and shutil.which("git"):
    tracked = subprocess.run(["git", "-c", f"safe.directory={os.path.realpath(REPO)}", "-C", REPO,
                              "ls-files", "*.pyc", "*.o", "*.a", "*.so"],
                             capture_output=True, text=True, check=False)
    check(tracked.returncode == 0 and not tracked.stdout.strip(),
          f"no compiled files are tracked ({tracked.stdout.split()})")

if errors:
    print(f"\nFedora spec tests FAILED ({len(errors)})", file=sys.stderr)
    sys.exit(1)
print("Fedora spec tests passed")
