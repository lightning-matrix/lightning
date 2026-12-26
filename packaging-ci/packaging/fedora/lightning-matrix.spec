# The spec for Fedora's own repositories (dist-git: rpms/lightning-matrix).
# The release RPM and COPR use packaging-ci/packaging/rpm/ instead.

# Fedora's sqlcipher (4.5.2, on SQLite 3.39.2) is too old for libsqlite3-sys
# (3.45.3 or newer) and is built without FTS5, which the message search needs.
# Turn this on when sqlcipher is 4.14.0 or newer with FTS5.
%bcond system_sqlcipher 0
%bcond check 1

%global app_id org.lightning_matrix.Lightning

%if %{with system_sqlcipher}
%global rust_features system-sqlcipher
%else
%global rust_features bundled-sqlcipher
%endif

# Full Rust debuginfo on top of the crate's fat LTO can run a builder out of
# memory. Level 1 still gives usable backtraces; fractal does the same.
%global rustflags_debuginfo 1

# On an 8 GB builder two parallel jobs fit and four do not (measured in COPR).
%constrain_build -m 4096

# Options shared by the build and by the tests in %%check.
%global common_options %{shrink:
    -DCMAKE_BUILD_TYPE=Release
    -DLIGHTNING_DISABLE_CCACHE=ON
    -DLIGHTNING_ENABLE_DEEPFILTERNET=OFF
    -DLIGHTNING_ENABLE_LOCAL_AI=OFF
    -DLIGHTNING_ENABLE_UPDATER=OFF
    -DLIGHTNING_REQUIRE_QT_SVG=ON
    -DLIGHTNING_SYSTEM_FONTS=ON
    -DLIGHTNING_SYSTEM_RNNOISE=ON
}

Name:           lightning-matrix
Version:        0.11.2
Release:        %autorelease
Summary:        Native Matrix desktop client

# Lightning itself (C++, QML, sounds, icons) is GPL-3.0-or-later. The rest is
# linked statically or compiled in:
#
# From %%cargo_license_summary, crates that are not for Linux left out. The full
# list per crate is in LICENSE.dependencies.
#   0BSD OR MIT OR Apache-2.0: adler2
#   Apache-2.0: matrix-sdk*, vodozemac, prost, livekit-protocol and others
#   Apache-2.0 OR GPL-2.0-only: self_cell
#   Apache-2.0 OR ISC OR MIT: rustls, hyper-rustls, rustls-native-certs
#   Apache-2.0 OR MIT, MIT OR Apache-2.0: most crates
#   Apache-2.0 WITH LLVM-exception OR Apache-2.0 OR MIT: rustix, linux-raw-sys
#   BSD-2-Clause OR Apache-2.0 OR MIT: zerocopy
#   BSD-3-Clause: curve25519-dalek, ed25519-dalek, x25519-dalek, subtle
#   BSL-1.0: xxhash-rust
#   BlueOak-1.0.0 OR MIT OR Apache-2.0: anymap3
#   CC0-1.0 OR Apache-2.0 OR Apache-2.0 WITH LLVM-exception: blake3
#   CC0-1.0 OR MIT-0 OR Apache-2.0: constant_time_eq
#   ISC: rustls-webpki, untrusted
#   ISC AND (Apache-2.0 OR ISC): aws-lc-rs
#   ISC AND (Apache-2.0 OR ISC) AND Apache-2.0 AND MIT AND BSD-3-Clause AND
#     (Apache-2.0 OR ISC OR MIT) AND (Apache-2.0 OR ISC OR MIT-0): aws-lc-sys
#   MIT: ruma*, tokio, automerge, rusqlite and others
#   (MIT OR Apache-2.0) AND Unicode-3.0: emojis, unicode-normalization
#   MIT OR Apache-2.0 OR Zlib: miniz_oxide, tinyvec*, bytemuck, wide, safe_arch
#   MPL-2.0: eyeball*, readlock*, as_variant, async-rx, strass
#   MPL-2.0+: imbl, imbl-sized-chunks
#   Unicode-3.0: icu_*, zerovec and others
#   Unlicense OR MIT: memchr, aho-corasick, jiff and others
#   Zlib: zlib-rs, foldhash, konst, const_panic, typewit
#
# CC0-1.0 is not allowed for code, so it is dropped from the two OR expressions
# above, as the licence rules ask. It stays in the tag for content only: the
# sign-in provider logos (Simple Icons) and the AppStream metadata.
#
# Not seen by %%cargo_license_summary, because the crate that carries it
# (sqlcipher-src) is a build dependency:
#   BSD-3-Clause AND blessing: SQLCipher and the SQLite inside it
#
# data/emoji-catalog.tsv: (MIT OR Apache-2.0) AND Unicode-3.0
License:        %{shrink:
    GPL-3.0-or-later AND
    Apache-2.0 AND
    BSD-3-Clause AND
    BSL-1.0 AND
    CC0-1.0 AND
    ISC AND
    MIT AND
    MPL-2.0 AND
    MPL-2.0+ AND
    Unicode-3.0 AND
    Zlib AND
    %{!?with_system_sqlcipher:blessing AND}
    (0BSD OR MIT OR Apache-2.0) AND
    (Apache-2.0 OR Apache-2.0 WITH LLVM-exception) AND
    (Apache-2.0 OR GPL-2.0-only) AND
    (Apache-2.0 OR ISC) AND
    (Apache-2.0 OR ISC OR MIT) AND
    (Apache-2.0 OR ISC OR MIT-0) AND
    (Apache-2.0 OR MIT) AND
    (Apache-2.0 OR MIT-0) AND
    (Apache-2.0 WITH LLVM-exception OR Apache-2.0 OR MIT) AND
    (BSD-2-Clause OR Apache-2.0 OR MIT) AND
    (BlueOak-1.0.0 OR MIT OR Apache-2.0) AND
    (MIT OR Apache-2.0 OR Zlib) AND
    (Unlicense OR MIT)
}
URL:            https://github.com/lightning-matrix/lightning
Source0:        %{url}/archive/v%{version}/%{name}-%{version}.tar.gz
# The Rust crates of rust/Cargo.lock for Linux, without the prebuilt Windows
# objects some of them carry. Reproducible; made from the unpacked Source0 with
#   packaging-ci/scripts/make-fedora-vendor-tarball.sh <output directory>
Source1:        %{name}-%{version}-vendor.tar.xz
# What the generated sqlcipher.c in the sqlcipher-src crate was made from. Not
# used by the build; pregenerated code has to come with its sources.
Source2:        https://github.com/sqlcipher/sqlcipher/archive/v4.19.0/sqlcipher-4.19.0.tar.gz

# Nothing depends on this package on i686, see
# https://fedoraproject.org/wiki/Changes/EncourageI686LeafRemoval
ExcludeArch:    %{ix86}

# The crates are vendored: 87 of the 440 crates.io crates this build uses have
# no compatible version in Fedora (counted in rawhide on 2026-12-26), among
# them the whole Matrix SDK, and three SDK crates carry local changes that
# rust/patched/README.md describes.
BuildRequires:  cargo-rpm-macros >= 26
BuildRequires:  cmake >= 3.21
BuildRequires:  gcc
BuildRequires:  gcc-c++
BuildRequires:  python3
BuildRequires:  cmake(Qt6Concurrent)
BuildRequires:  cmake(Qt6Core) >= 6.7
BuildRequires:  cmake(Qt6DBus)
BuildRequires:  cmake(Qt6Gui)
BuildRequires:  cmake(Qt6GuiPrivate)
BuildRequires:  cmake(Qt6LinguistTools)
BuildRequires:  cmake(Qt6Multimedia)
BuildRequires:  cmake(Qt6Network)
BuildRequires:  cmake(Qt6Qml)
BuildRequires:  cmake(Qt6Quick)
BuildRequires:  cmake(Qt6QuickControls2)
BuildRequires:  cmake(Qt6Sql)
BuildRequires:  cmake(Qt6Svg)
BuildRequires:  cmake(Qt6Widgets)
BuildRequires:  pkgconfig(gstreamer-1.0)
BuildRequires:  pkgconfig(gstreamer-allocators-1.0)
BuildRequires:  pkgconfig(gstreamer-app-1.0)
BuildRequires:  pkgconfig(gstreamer-rtp-1.0)
BuildRequires:  pkgconfig(gstreamer-sdp-1.0)
BuildRequires:  pkgconfig(gstreamer-video-1.0)
BuildRequires:  pkgconfig(gstreamer-webrtc-1.0)
BuildRequires:  pkgconfig(libpulse)
BuildRequires:  pkgconfig(libsecret-1)
BuildRequires:  pkgconfig(openssl) >= 3.0
BuildRequires:  pkgconfig(rnnoise) >= 0.2
BuildRequires:  pkgconfig(zlib)
%if %{with system_sqlcipher}
BuildRequires:  pkgconfig(sqlcipher) >= 3.51.3
%endif
# For %%check
BuildRequires:  desktop-file-utils
BuildRequires:  libappstream-glib
%if %{with check}
BuildRequires:  cmake(Qt6Test)
%endif

Requires:       hicolor-icon-theme
# Every icon in the window is a glyph of this font.
Requires:       font(materialsymbolsrounded)

# GStreamer elements the calls and the sound import create by name, so rpm's
# generators cannot see them.
%global gst_element() gstreamer1(element-%1)()(%{__isa_bits}bit)
Requires:       %{gst_element webrtcbin}
Requires:       %{gst_element nicesrc}
Requires:       %{gst_element opusenc}
Requires:       %{gst_element vp8enc}
Requires:       %{gst_element autoaudiosrc}
Requires:       %{gst_element pipewiresrc}
Requires:       %{gst_element decodebin}
Requires:       %{gst_element audioconvert}
Requires:       %{gst_element audioresample}
Requires:       %{gst_element appsink}
Requires:       %{gst_element wavparse}
Requires:       %{gst_element wavenc}
Requires:       %{gst_element mpg123audiodec}
Requires:       %{gst_element flacdec}
Requires:       %{gst_element oggdemux}
Requires:       %{gst_element vorbisdec}
Requires:       %{gst_element opusdec}
Requires:       %{gst_element qtdemux}
Requires:       %{gst_element faad}
Requires:       %{gst_element aiffparse}

# QML modules the interface imports; rpm generates no dependency from the QML
# compiled into the binary.
Requires:       qt6qml(QtMultimedia)
Requires:       qt6qml(QtQuick)
Requires:       qt6qml(QtQuick.Controls)
Requires:       qt6qml(QtQuick.Controls.Basic)
Requires:       qt6qml(QtQuick.Controls.impl)
Requires:       qt6qml(QtQuick.Dialogs)
Requires:       qt6qml(QtQuick.Effects)
Requires:       qt6qml(QtQuick.Layouts)
Requires:       qt6qml(QtQuick.Shapes)
Requires:       qt6qml(QtQuick.Window)
# WebP, which most Matrix clients send, is a Qt image plugin loaded at run time.
Requires:       qt6-qtimageformats

Recommends:     kf6-kimageformats
# The default interface and code fonts; another installed font is used without.
Recommends:     font(inter)
Recommends:     font(jetbrainsmono)
Recommends:     font(notocoloremoji)
# Spell checking, loaded with dlopen.
Recommends:     libenchant-2.so.2()(%{__isa_bits}bit)
Recommends:     libhunspell-1.7.so.0()(%{__isa_bits}bit)
Recommends:     hunspell-en-US
# Further choices in the font settings.
Suggests:       font(ibmplexsans)
Suggests:       font(sourcesans3)

# Provides: bundled(crate(...)) is generated from cargo-vendor.txt.
# C code inside vendored crates, whose build scripts cannot use a system copy:
Provides:       bundled(aws-lc) = 5.12.0
Provides:       bundled(blake3) = 1.8.8
%if %{without system_sqlcipher}
Provides:       bundled(sqlcipher) = 4.19.0
Provides:       bundled(sqlite) = 3.53.4
%endif

%description
Lightning is a desktop client for Matrix, the open network for secure,
decentralized communication. It signs in to any homeserver, or to several
accounts at once, and organizes conversations into Spaces, rooms and threads.

Private rooms are end-to-end encrypted through the Matrix Rust SDK, and even
their history can be searched locally. Voice calls and screen sharing run in
the room itself. The interface is written with Qt Quick, not a web view.

%prep
%autosetup -n lightning-%{version} -p1 -a1
%cargo_prep -v vendor

# Fonts and RNNoise come from their own packages.
rm -r data/fonts third_party/rnnoise
# DeepFilterNet is not built. Its files are emptied rather than removed because
# Cargo.lock and CMake still name them.
find third_party/deepfilternet -type f ! -name Cargo.toml -exec truncate -s 0 {} +

# Fails when an update leaves the versions above behind.
grep -q '^#define AWSLC_VERSION_NUMBER_STRING "5\.12\.0"$' \
    vendor/aws-lc-sys-*/aws-lc/include/openssl/base.h
test -d vendor/blake3-1.8.8
%if %{without system_sqlcipher}
test -d vendor/sqlcipher-src-*+sqlcipher-4.19.0-sqlite-3.53.4-*
%endif

# Licence texts of the bundled parts, under names that do not collide.
cp -p rust/patched/matrix-sdk-0.20.0-lightning/LICENSE LICENSE.matrix-rust-sdk
cp -p vendor/aws-lc-sys-*/aws-lc/LICENSE LICENSE.aws-lc
cp -p data/README.md LICENSE.emoji-catalog
%if %{without system_sqlcipher}
cp -p vendor/sqlcipher-src-*/sqlcipher/LICENSE-sqlcipher LICENSE.sqlcipher
%endif

%build
export CARGO_HOME="$PWD/.cargo"
export CARGO_BUILD_JOBS=%{_smp_build_ncpus}
# CMake runs cargo with the release profile, which strips; keep the symbols for
# the debuginfo package.
export CARGO_PROFILE_RELEASE_STRIP=none
export CARGO_PROFILE_RELEASE_DEBUG=%{rustflags_debuginfo}
# The portable Qt ABI option keeps Qt's private symbols out of the binary, so a
# Qt update does not need a rebuild. No install RPATH: Qt's CMake code asks for
# $ORIGIN ones.
%cmake %{common_options} \
    -DBUILD_TESTING=OFF \
    -DCMAKE_SKIP_INSTALL_RPATH=ON \
    -DENABLE_RUST_SDK_BACKEND=ON \
    -DLIGHTNING_ARTIFACT_KIND=release \
    -DLIGHTNING_ENABLE_WEBRTC=ON \
    -DLIGHTNING_INSTALL_APP_ID_FILES=ON \
    -DLIGHTNING_INSTALL_TYPE=linux-rpm-repo \
    -DLIGHTNING_PORTABLE_QT_ABI=ON \
    -DLIGHTNING_REQUIRE_WEBRTC=ON \
    -DLIGHTNING_RUST_ONLY=ON \
    -DLIGHTNING_SYSTEM_OPENSSL=ON \
    -DLIGHTNING_SYSTEM_SQLCIPHER=%{?with_system_sqlcipher:ON}%{!?with_system_sqlcipher:OFF}
# Rust first: beside the C++ compile it runs out of memory.
%cmake_build --target matrix-client-rust-build
%cmake_build

pushd rust
%cargo_license_summary -n -f %{rust_features}
%{cargo_license -n -f %{rust_features}} >../LICENSE.dependencies
%cargo_vendor_manifest
# The macros list crates of every platform and of features that are off, and the
# provides generator cannot parse path dependencies. Reduce both files to what
# this build used and name the patched crates.
cargo tree --offline --locked --no-default-features --features %{rust_features} \
    --edges normal,build --prefix none --format '{p}' |
    %{python3} ../packaging-ci/scripts/fedora-vendor-manifest.py \
        cargo-vendor.txt ../LICENSE.dependencies
popd
%if %{without system_sqlcipher}
echo 'BSD-3-Clause AND blessing: SQLCipher 4.19.0 with SQLite 3.53.4' >>LICENSE.dependencies
%endif

%install
%cmake_install

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/%{app_id}.desktop
appstream-util validate-relax --nonet \
    %{buildroot}%{_metainfodir}/%{app_id}.metainfo.xml

# The installed binary, without a display or a network.
export QT_QPA_PLATFORM=offscreen
%{buildroot}%{_bindir}/lightning-matrix --version | grep -F '%{version}'
%{buildroot}%{_bindir}/lightning-matrix --build-info | tee build-info.txt
grep -qx 'matrix_backend: rust' build-info.txt
grep -qx 'http_backend_compiled: false' build-info.txt
grep -qx 'mock_backend_compiled: false' build-info.txt
timeout 60s %{buildroot}%{_bindir}/lightning-matrix --call-media-status \
    >call-media.txt 2>&1 || :
grep -qx 'call media engine built in: yes' call-media.txt

%if %{with check}
# Only tests of plain C++ code. The rest of the suite needs the bundled fonts, a
# sound server, a session bus or timing a shared builder cannot give, and
# %%cargo_test would compile all crates a second time. Upstream runs all of them
# before a release.
%global _vpath_builddir check-build
%cmake %{common_options} \
    -DBUILD_TESTING=ON \
    -DENABLE_RUST_SDK_BACKEND=OFF
for name in app-data-paths event-preview gif-response-parser markdown-format \
        mention-tokenizer slash-commands store-migration-journal \
        store-ownership-registry text-diff; do
    %cmake_build --target "$name-test"
    %ctest --no-tests=error -R "^$name$"
done
%endif

%files
%license LICENSE LICENSE.aws-lc LICENSE.dependencies LICENSE.emoji-catalog
%license LICENSE.matrix-rust-sdk rust/cargo-vendor.txt
%if %{without system_sqlcipher}
%license LICENSE.sqlcipher
%endif
%doc README.md
%{_bindir}/lightning-matrix
%{_libexecdir}/lightning-matrix/
%{_datadir}/applications/%{app_id}.desktop
%{_datadir}/icons/hicolor/*/apps/%{app_id}.png
%{_datadir}/icons/hicolor/scalable/apps/%{app_id}.svg
%{_mandir}/man1/lightning-matrix.1*
%{_metainfodir}/%{app_id}.metainfo.xml

%changelog
%autochangelog
