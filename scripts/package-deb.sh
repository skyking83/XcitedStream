#!/usr/bin/env bash
# Package XcitedStream Linux (x86_64 / aarch64) portable tarball into a native .deb package
# for Ubuntu, Debian, Linux Mint, Pop!_OS, and Zorin OS.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

normalize_arch() {
    case "$1" in
        x86_64|amd64)  echo "x86_64" ;;
        aarch64|arm64) echo "aarch64" ;;
        *)             echo "$1" ;;
    esac
}

ARCH="$(normalize_arch "$(uname -m)")"
TARBALL=""
OUT_DIR="$PROJECT_ROOT/dist"
OUT_NAME=""
APP_VERSION="1.0.0"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --arch) ARCH="$(normalize_arch "$2")"; shift 2 ;;
        --tarball) TARBALL="$2"; shift 2 ;;
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --out-name) OUT_NAME="$2"; shift 2 ;;
        --version) APP_VERSION="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $0 [--arch x86_64|aarch64] [--tarball <path>] [--out-dir <dir>] [--out-name <file.deb>] [--version <ver>]"
            exit 0 ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1 ;;
    esac
done

[[ -n "$TARBALL" ]]  || TARBALL="$PROJECT_ROOT/dist/XcitedStream-linux-${ARCH}.tar.gz"
[[ -n "$OUT_NAME" ]] || OUT_NAME="XcitedStream-linux-${ARCH}.deb"

case "$ARCH" in
    aarch64)
        DEB_ARCH="arm64"
        DEB_DEPENDS="libc6 (>= 2.35), libstdc++6, libgl1, libasound2 | libpulse0"
        ;;
    *)
        DEB_ARCH="amd64"
        DEB_DEPENDS="libc6 (>= 2.35), libstdc++6, libgl1, libva2, libva-drm2, libva-x11-2, libasound2 | libpulse0"
        ;;
esac

if [[ ! -f "$TARBALL" ]]; then
    echo "[package-deb] ERROR: Linux tarball not found: $TARBALL" >&2
    exit 1
fi

WORK_DIR="$(mktemp -d -t xcitedstream-deb.XXXXXX)"
trap 'rm -rf "$WORK_DIR"' EXIT

PKG="$WORK_DIR/pkg"
mkdir -p \
    "$PKG/DEBIAN" \
    "$PKG/opt/XcitedStream" \
    "$PKG/usr/bin" \
    "$PKG/usr/share/applications" \
    "$PKG/usr/share/icons/hicolor/256x256/apps"

echo "[package-deb] Unpacking portable Linux bundle into /opt/XcitedStream..."
tar -xzf "$TARBALL" -C "$PKG/opt/XcitedStream"
chmod +x "$PKG/opt/XcitedStream/XcitedStream" "$PKG/opt/XcitedStream/XcitedStream.sh"

ln -sf /opt/XcitedStream/XcitedStream.sh "$PKG/usr/bin/xcitedstream"

cat > "$PKG/usr/share/applications/xcitedstream.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=XcitedStream
GenericName=Xbox Remote Play Client
Comment=Low-latency native Xbox Remote Play streaming client
Exec=/usr/bin/xcitedstream
Icon=xcitedstream
Categories=Game;Network;
Terminal=false
StartupNotify=true
EOF

ICON_SRC="$PROJECT_ROOT/resources/xcitedstream_icon.png"
if [[ -f "$ICON_SRC" ]]; then
    cp -f "$ICON_SRC" "$PKG/usr/share/icons/hicolor/256x256/apps/xcitedstream.png"
fi

INSTALLED_KB="$(du -sk "$PKG/opt" | awk '{print $1}')"

cat > "$PKG/DEBIAN/control" <<EOF
Package: xcitedstream
Version: ${APP_VERSION}
Section: games
Priority: optional
Architecture: ${DEB_ARCH}
Installed-Size: ${INSTALLED_KB}
Maintainer: skyking83 <https://github.com/skyking83/XcitedStream>
Homepage: https://github.com/skyking83/XcitedStream
Depends: ${DEB_DEPENDS}
Description: Native C++20 Xbox Remote Play streaming client
 Fast, low-latency Xbox Remote Play client with hardware VA-API / V4L2 M2M H.264 decoding,
 AMD FidelityFX CAS / Lanczos3 GPU shaders, PipeWire/SDL2 audio, controller-first
 UI navigation, and automatic hardware/network Auto-Tuning.
EOF

chmod 0755 "$PKG/DEBIAN"

mkdir -p "$OUT_DIR"
OUT_PATH="$OUT_DIR/$OUT_NAME"
echo "[package-deb] Building $OUT_PATH..."
dpkg-deb --root-owner-group --build "$PKG" "$OUT_PATH"

ls -lh "$OUT_PATH"
sha256sum "$OUT_PATH"
