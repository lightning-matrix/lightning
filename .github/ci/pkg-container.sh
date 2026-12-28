#!/usr/bin/env bash
# Container side: the before_script and script of each gitlab.com package job.
# Keep the dependency lists in step with .gitlab/packages.yml (ci-lean).
set -Eeuo pipefail
phase="$1" format="${2:-}"
S=./packaging-ci/scripts

rustup() {
    local version=1.29.1 toolchain=1.98.1
    curl --fail --show-error --silent --location --max-redirs 3 --proto '=https' --tlsv1.2 \
        "https://static.rust-lang.org/rustup/archive/${version}/x86_64-unknown-linux-gnu/rustup-init" \
        --output /tmp/rustup-init
    printf '%s  /tmp/rustup-init\n' dda7234360b7f578ca8b0ddcb80145646fa61a67c1720a5abc7051b35c9fcb71 | sha256sum -c -
    chmod +x /tmp/rustup-init
    /tmp/rustup-init -y --profile minimal --default-toolchain "$toolchain"
    export PATH="/root/.cargo/bin:$PATH"
}

apt_install() { apt-get update; apt-get install -y --no-install-recommends "$@"; }

build_deps() {
    case "$format" in
    deb|deb-ubuntu)
        apt_install \
            build-essential ca-certificates ccache cmake curl debhelper dpkg-dev \
            fakeroot file git jq libpulse-dev libsecret-1-dev python3 libsqlite3-dev libssl-dev \
            ninja-build patchelf pkg-config qt6-base-dev qt6-base-private-dev qt6-declarative-dev \
            qt6-multimedia-dev qt6-svg-dev qt6-tools-dev zstd \
            libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
            libgstreamer-plugins-bad1.0-dev
        rustup
        ;;
    rpm)
        dnf install -y \
            appstream ca-certificates ccache cmake curl desktop-file-utils \
            gcc gcc-c++ git jq libsecret-devel pulseaudio-libs-devel \
            ninja-build openssl-devel patchelf pkgconf-pkg-config \
            qt6-qtbase-devel qt6-qtbase-private-devel qt6-qtdeclarative-devel qt6-qtmultimedia-devel \
            qt6-qtsvg-devel qt6-qttools-devel rpm-build sqlite-devel zstd \
            gstreamer1-devel gstreamer1-plugins-base-devel \
            gstreamer1-plugins-bad-free-devel
        # OpenSSL's Configure, run by openssl-src for the SQLCipher feature.
        dnf install -y perl-Carp perl-Exporter perl-Fcntl perl-File-Basename perl-File-Compare \
            perl-File-Copy perl-File-Path perl-FindBin perl-Getopt-Long perl-Getopt-Std perl-IO \
            perl-IPC-Cmd perl-POSIX perl-PathTools perl-Pod-Usage perl-Scalar-List-Utils \
            perl-Time-Piece perl-constant perl-lib
        rustup
        ;;
    appimage)
        apt_install \
            build-essential ca-certificates ccache cmake curl file git jq \
            libpulse-dev libsecret-1-dev libsqlite3-dev libssl-dev ninja-build patchelf \
            pkg-config qt6-base-dev qt6-base-private-dev qt6-declarative-dev qt6-multimedia-dev qt6-svg-dev \
            qt6-svg-plugins qt6-tools-dev qt6-wayland qml6-module-qtmultimedia \
            qml6-module-qtquick qml6-module-qtquick-controls \
            qml6-module-qtquick-dialogs qml6-module-qtquick-effects \
            qml6-module-qtquick-layouts qml6-module-qtquick-window zstd \
            libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
            libgstreamer-plugins-bad1.0-dev \
            gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
            gstreamer1.0-plugins-bad gstreamer1.0-nice gstreamer1.0-pipewire \
            gstreamer1.0-alsa gstreamer1.0-gl \
            libnss3 libspa-0.2-modules libpipewire-0.3-modules \
            qt6-image-formats-plugins libjxl0.11 \
            qt6-xdgdesktopportal-platformtheme \
            libhunspell-1.7-0 hunspell-en-us hunspell-en-gb hunspell-ar hunspell-bn \
            hunspell-de-de hunspell-es hunspell-fr-classical hunspell-hi hunspell-id \
            hunspell-lt hunspell-pt-pt hunspell-pt-br hunspell-ru
        ( cd /tmp && apt-get download pipewire-bin \
            && dpkg-deb -x pipewire-bin_*.deb /opt/pipewire-conf )
        test -f /opt/pipewire-conf/usr/share/pipewire/client.conf
        ( cd /tmp && apt-get download kimageformat6-plugins \
            && dpkg-deb -x kimageformat6-plugins_*.deb /opt/kimageformats )
        test -f "/opt/kimageformats/usr/lib/$(gcc -print-multiarch)/qt6/plugins/imageformats/kimg_jxl.so"
        rustup
        ;;
    flatpak)
        # librsvg2-common: gdk-pixbuf's SVG loader, which appstreamcli compose needs.
        apt_install ca-certificates curl elfutils flatpak flatpak-builder git jq \
            librsvg2-common python3 xz-utils zstd
        ;;
    esac
}

validate_deps() {
    case "$format" in
    deb|deb-ubuntu)
        apt_install appstream binutils ca-certificates desktop-file-utils file lintian \
            procps shared-mime-info
        ;;
    rpm)
        dnf install -y appstream binutils ca-certificates cpio desktop-file-utils file procps-ng rpmlint
        ;;
    rpm-opensuse)
        zypper --non-interactive refresh
        zypper --non-interactive install --no-recommends \
            AppStream binutils ca-certificates cpio desktop-file-utils file findutils procps
        ;;
    appimage)
        # No Qt: the bundle must be self-contained apart from the base system.
        apt_install binutils ca-certificates desktop-file-utils file libasound2t64 libcom-err2 libegl1 libfontconfig1 \
            libfreetype6 libgl1 libglib2.0-0 libgpg-error0 libharfbuzz0b \
            libopengl0 libwayland-client0 libwayland-cursor0 libwayland-egl1 \
            libx11-6 libxcb1 libxdamage1 libxext6 libxfixes3 \
            libxkbcommon0 libxtst6 python3 zstd
        ;;
    flatpak)
        apt_install binutils ca-certificates flatpak
        ;;
    esac
}

case "$phase" in
resolve)
    apt_install ca-certificates git jq
    git config --global --add safe.directory '*'
    "$S/fetch-lightning-source.sh"
    "$S/resolve-version.sh"
    ;;
build)
    # flatpak-builder needs its state on the checkout's filesystem.
    if [[ "$format" == flatpak ]]; then
        mkdir -p .ci-pkgcache
        ln -sfnT "$PWD/.ci-pkgcache" /cache
    fi
    build_deps
    git config --global --add safe.directory '*'
    "$S/prepare-pinned-source.sh"
    case "$format" in
    deb|deb-ubuntu)
        "$S/build-deb.sh"
        "$S/write-build-info.sh" deb
        python3 -I packaging-ci/scripts/check-advisories.py --build-info dist/build-info.json \
            --cargo-lock work/lightning/rust/Cargo.lock --flake-lock work/lightning/flake.lock \
            > dist/advisory-report.json
        ;;
    rpm)
        "$S/build-rpm.sh"
        "$S/write-build-info.sh" rpm
        ;;
    appimage) "$S/build-appimage.sh" ;;
    flatpak) "$S/build-flatpak.sh" ;;
    esac
    ;;
validate)
    test ! -e work/lightning
    validate_deps
    case "$format" in
    deb|deb-ubuntu) "$S/validate-deb.sh" ;;
    rpm|rpm-opensuse) "$S/validate-rpm.sh" ;;
    appimage)
        rm -f dist/lightning-appdir-*.tar.zst
        "$S/validate-appimage.sh"
        ;;
    flatpak) "$S/validate-flatpak.sh" ;;
    esac
    ;;
esac
