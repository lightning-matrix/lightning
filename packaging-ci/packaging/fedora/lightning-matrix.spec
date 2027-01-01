# Fedora's sqlcipher is too old and has no FTS5, which the search needs
%bcond system_sqlcipher 0
%bcond check 1

%global app_id org.lightning_matrix.Lightning

%if %{with system_sqlcipher}
%global rust_features system-sqlcipher
%else
%global rust_features bundled-sqlcipher
%endif

%global rustflags_debuginfo 1

%constrain_build -m 4096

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

# Breakdown in LICENSE.dependencies. CC0 is only the sign-in logos and metainfo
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
# Made from Source0 with packaging-ci/scripts/make-fedora-vendor-tarball.sh
Source1:        %{name}-%{version}-vendor.tar.xz
# Source of the generated sqlcipher.c, not used in the build
Source2:        https://github.com/sqlcipher/sqlcipher/archive/v4.19.0/sqlcipher-4.19.0.tar.gz

ExcludeArch:    %{ix86}

# Crates are vendored, the Matrix SDK and many others are not in Fedora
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
BuildRequires:  desktop-file-utils
BuildRequires:  libappstream-glib
%if %{with check}
BuildRequires:  cmake(Qt6Test)
%endif

Requires:       hicolor-icon-theme
Requires:       font(materialsymbolsrounded)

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
Requires:       qt6-qtimageformats

Recommends:     kf6-kimageformats
Recommends:     font(inter)
Recommends:     font(jetbrainsmono)
Recommends:     font(notocoloremoji)
Recommends:     libenchant-2.so.2()(%{__isa_bits}bit)
Recommends:     libhunspell-1.7.so.0()(%{__isa_bits}bit)
Recommends:     hunspell-en-US
Suggests:       font(ibmplexsans)
Suggests:       font(sourcesans3)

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
the room itself. The interface is written in Qt Quick.

%prep
%autosetup -n lightning-%{version} -p1 -a1
%cargo_prep -v vendor

rm -r data/fonts third_party/rnnoise
find third_party/deepfilternet -type f ! -name Cargo.toml -exec truncate -s 0 {} +

grep -q '^#define AWSLC_VERSION_NUMBER_STRING "5\.12\.0"$' \
    vendor/aws-lc-sys-*/aws-lc/include/openssl/base.h
test -d vendor/blake3-1.8.8
%if %{without system_sqlcipher}
test -d vendor/sqlcipher-src-*+sqlcipher-4.19.0-sqlite-3.53.4-*
%endif

cp -p rust/patched/matrix-sdk-0.20.0-lightning/LICENSE LICENSE.matrix-rust-sdk
cp -p vendor/aws-lc-sys-*/aws-lc/LICENSE LICENSE.aws-lc
cp -p data/README.md LICENSE.emoji-catalog
%if %{without system_sqlcipher}
cp -p vendor/sqlcipher-src-*/sqlcipher/LICENSE-sqlcipher LICENSE.sqlcipher
%endif

%build
export CARGO_HOME="$PWD/.cargo"
export CARGO_BUILD_JOBS=%{_smp_build_ncpus}
export CARGO_PROFILE_RELEASE_STRIP=none
export CARGO_PROFILE_RELEASE_DEBUG=%{rustflags_debuginfo}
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
%cmake_build --target matrix-client-rust-build
%cmake_build

pushd rust
%cargo_license_summary -n -f %{rust_features}
%{cargo_license -n -f %{rust_features}} >../LICENSE.dependencies
%cargo_vendor_manifest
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
