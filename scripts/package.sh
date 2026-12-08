#!/bin/bash
# scripts/package.sh — Builds .xbps, .deb, and .rpm packages for crossfeed
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd -- "$SCRIPT_DIR/.." && pwd)"

# The Makefile is the single version source; the literal is only a fallback
# when packaging outside a checkout.
if [ -z "${VERSION:-}" ] && [ -f "$ROOT_DIR/Makefile" ]; then
    VERSION="$(sed -nE 's/^VERSION[[:space:]]*[:?]+=[[:space:]]*([0-9.]+).*/\1/p' "$ROOT_DIR/Makefile" | head -n 1 || true)"
fi
VERSION="${VERSION:-3.0.0}"
if [[ ! "$VERSION" =~ ^[0-9]+(\.[0-9]+)*$ ]]; then
    echo "error: Invalid package VERSION '$VERSION'." >&2
    exit 1
fi

PKG_RELEASE="1"
PKG_NAME="crossfeed"
DIST_DIR="$ROOT_DIR/dist"
BIN="$ROOT_DIR/bin/crossfeed"

ARCH="$(uname -m)"
case "$ARCH" in
    x86_64)
        DEB_ARCH="amd64"
        RPM_ARCH="x86_64"
        XBPS_ARCH="x86_64"
        ;;
    aarch64|arm64)
        DEB_ARCH="arm64"
        RPM_ARCH="aarch64"
        XBPS_ARCH="aarch64"
        ;;
    *)
        DEB_ARCH="$ARCH"
        RPM_ARCH="$ARCH"
        XBPS_ARCH="$ARCH"
        ;;
esac

cleanup_staging() {
    rm -rf "$ROOT_DIR/build/pkg-xbps" "$ROOT_DIR/build/pkg-deb" "$ROOT_DIR/build/pkg-rpm"
}
trap 'cleanup_staging' EXIT

ensure_bin() {
    if [ ! -f "$BIN" ]; then
        echo "==> Building binary $BIN first..."
        make -C "$ROOT_DIR"
    fi
    local asset
    for asset in "$BIN" "$ROOT_DIR/data/crossfeed.desktop" "$ROOT_DIR/data/crossfeed.svg" "$ROOT_DIR/LICENSE"; do
        if [ ! -f "$asset" ]; then
            echo "error: Required package asset not found: $asset" >&2
            exit 1
        fi
    done
}

setup_destdir() {
    local target_dir="$1"
    rm -rf "$target_dir"
    mkdir -p "$target_dir/usr/bin"
    mkdir -p "$target_dir/usr/share/applications"
    mkdir -p "$target_dir/usr/share/icons/hicolor/scalable/apps"
    mkdir -p "$target_dir/usr/share/licenses/crossfeed"

    install -m 755 "$BIN" "$target_dir/usr/bin/crossfeed"
    install -m 644 "$ROOT_DIR/data/crossfeed.desktop" "$target_dir/usr/share/applications/crossfeed.desktop"
    install -m 644 "$ROOT_DIR/data/crossfeed.svg" "$target_dir/usr/share/icons/hicolor/scalable/apps/crossfeed.svg"
    install -m 644 "$ROOT_DIR/LICENSE" "$target_dir/usr/share/licenses/crossfeed/LICENSE"
}

build_xbps() {
    echo "========================================"
    echo "  Building XBPS package (.xbps)...      "
    echo "========================================"
    if ! command -v xbps-create >/dev/null 2>&1; then
        echo "error: xbps-create command not found." >&2
        return 1
    fi

    local build_dir="$ROOT_DIR/build/pkg-xbps"
    setup_destdir "$build_dir"
    mkdir -p "$DIST_DIR"

    local pkgver="${PKG_NAME}-${VERSION}_${PKG_RELEASE}"
    local outfile="${pkgver}.${XBPS_ARCH}.xbps"
    rm -f "$DIST_DIR/$outfile"

    echo "Running xbps-create..."
    (
        cd -- "$DIST_DIR"
        xbps-create -A "$XBPS_ARCH" \
                    -n "$pkgver" \
                    -s "Standalone headphone crossfeed audio processor" \
                    -S "High-performance crossfeed DSP with native GTK3 GUI, system tray, and universal sound server support." \
                    -l "MIT" \
                    -m "crossfeed maintainers" \
                    -H "https://github.com/cecep-91/linux-crossfeed" \
                    -D "libpipewire>=0.3.0 libpulseaudio>=15.0 alsa-lib>=1.2.0 gtk+3>=3.24.0 libayatana-appindicator>=0.5.0" \
                    "$build_dir"
    )

    if [ ! -f "$DIST_DIR/$outfile" ]; then
        echo "error: xbps-create did not produce expected package $DIST_DIR/$outfile" >&2
        return 1
    fi
    echo "==> XBPS package created: $DIST_DIR/$outfile"
    rm -rf "$build_dir"
}

build_deb() {
    echo "========================================"
    echo "  Building Debian package (.deb)...     "
    echo "========================================"
    if ! command -v dpkg-deb >/dev/null 2>&1; then
        echo "error: dpkg-deb command not found." >&2
        return 1
    fi

    local build_dir="$ROOT_DIR/build/pkg-deb"
    setup_destdir "$build_dir"
    mkdir -p "$build_dir/DEBIAN"
    mkdir -p "$DIST_DIR"

    local installed_size
    installed_size="$(du -sk "$build_dir/usr" | cut -f1)"

    cat > "$build_dir/DEBIAN/control" <<EOF
Package: ${PKG_NAME}
Version: ${VERSION}-${PKG_RELEASE}
Architecture: ${DEB_ARCH}
Maintainer: pipewire-crossfeed <https://github.com/cecep-91/linux-crossfeed>
Section: sound
Priority: optional
Installed-Size: ${installed_size}
Depends: libc6, libpipewire-0.3-0 | libpipewire-0.3-0t64, libpulse0, libasound2 | libasound2t64, libgtk-3-0 | libgtk-3-0t64, libayatana-appindicator3-1
Suggests: pipewire, pulseaudio
Description: Standalone ultra-low-latency headphone crossfeed audio processor
 High-performance crossfeed filter with native GTK3 GUI, system tray,
 and support for PipeWire, PulseAudio, and ALSA without configuration files.
EOF

    local deb_name="${PKG_NAME}_${VERSION}-${PKG_RELEASE}_${DEB_ARCH}.deb"
    dpkg-deb --build --root-owner-group "$build_dir" "$DIST_DIR/$deb_name"
    echo "==> Debian package created: $DIST_DIR/$deb_name"
    rm -rf "$build_dir"
}

build_rpm() {
    echo "========================================"
    echo "  Building RPM package (.rpm)...        "
    echo "========================================"
    if ! command -v rpmbuild >/dev/null 2>&1; then
        echo "error: rpmbuild command not found." >&2
        return 1
    fi

    local build_dir="$ROOT_DIR/build/pkg-rpm"
    rm -rf "$build_dir"
    mkdir -p "$build_dir/BUILD" "$build_dir/RPMS" "$build_dir/SOURCES" "$build_dir/SPECS" "$build_dir/SRPMS" "$build_dir/rpmdb"
    setup_destdir "$build_dir/stage"
    mkdir -p "$DIST_DIR"

    local date_str
    date_str="$(LC_ALL=C date +"%a %b %d %Y")"
    local spec_file="$build_dir/SPECS/${PKG_NAME}.spec"
    cat > "$spec_file" <<EOF
Name:           ${PKG_NAME}
Version:        ${VERSION}
Release:        ${PKG_RELEASE}%{?dist}
Summary:        Standalone ultra-low-latency headphone crossfeed audio processor
License:        MIT
URL:            https://github.com/cecep-91/linux-crossfeed
BuildArch:      ${RPM_ARCH}
AutoReqProv:    yes

%description
High-performance crossfeed filter with native GTK3 GUI, system tray,
and support for PipeWire, PulseAudio, and ALSA without configuration files.

%install
mkdir -p "%{buildroot}"
cp -a "%{_topdir}/stage/." "%{buildroot}/"

%files
/usr/bin/crossfeed
/usr/share/applications/crossfeed.desktop
/usr/share/icons/hicolor/scalable/apps/crossfeed.svg
/usr/share/licenses/crossfeed/LICENSE

%changelog
* ${date_str} Maintainers <noreply@github.com> - ${VERSION}-${PKG_RELEASE}
- Standalone release with native GTK3 GUI and system tray
EOF

    rpmbuild --define "_topdir $build_dir" \
             --define "_dbpath $build_dir/rpmdb" \
             --define "%__os_install_post %{nil}" \
             --define "_build_id_links none" \
             -bb "$spec_file"

    local copied=0
    local rpm_file
    while IFS= read -r -d '' rpm_file; do
        cp -f "$rpm_file" "$DIST_DIR/"
        echo "==> RPM package created: $DIST_DIR/$(basename "$rpm_file")"
        copied=1
    done < <(find "$build_dir/RPMS" -type f -name "*.rpm" -print0)

    if [ "$copied" -eq 0 ]; then
        echo "error: rpmbuild did not produce any .rpm artifacts." >&2
        return 1
    fi
    rm -rf "$build_dir"
}

main() {
    if [ "$#" -gt 1 ]; then
        echo "Usage: $0 [xbps|deb|rpm|all]" >&2
        exit 1
    fi

    local target="${1:-all}"
    case "$target" in
        -h|--help)
            echo "Usage: $0 [xbps|deb|rpm|all]"
            exit 0
            ;;
        xbps|deb|rpm|all|pkg)
            ;;
        *)
            echo "Usage: $0 [xbps|deb|rpm|all]" >&2
            exit 1
            ;;
    esac

    ensure_bin
    mkdir -p "$DIST_DIR"

    case "$target" in
        xbps)
            build_xbps
            ;;
        deb)
            build_deb
            ;;
        rpm)
            build_rpm
            ;;
        all|pkg)
            build_xbps
            build_deb
            build_rpm
            echo "========================================"
            echo "All packages generated successfully in $DIST_DIR:"
            ls -la "$DIST_DIR"
            echo "========================================"
            ;;
    esac
}

main "$@"
