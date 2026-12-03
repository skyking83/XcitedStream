#!/usr/bin/env bash
# Package XcitedStream Linux (x86_64 / aarch64) portable tarball into a universal single-file AppImage
# compatible with Ubuntu, Fedora, Debian, Arch, Pop!_OS, Bazzite, and SteamOS Desktop.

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
APPIMAGETOOL=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --arch)
            ARCH="$(normalize_arch "$2")"; shift 2 ;;
        --tarball)
            TARBALL="$2"; shift 2 ;;
        --out-dir)
            OUT_DIR="$2"; shift 2 ;;
        --out-name)
            OUT_NAME="$2"; shift 2 ;;
        --appimagetool)
            APPIMAGETOOL="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $0 [--arch x86_64|aarch64] [--tarball <path>] [--out-dir <dir>] [--out-name <file.AppImage>] [--appimagetool <bin>]"
            exit 0 ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1 ;;
    esac
done

[[ -n "$TARBALL" ]]  || TARBALL="$PROJECT_ROOT/dist/XcitedStream-linux-${ARCH}.tar.gz"
[[ -n "$OUT_NAME" ]] || OUT_NAME="XcitedStream-linux-${ARCH}.AppImage"

if [[ ! -f "$TARBALL" ]]; then
    echo "[package-appimage] ERROR: Linux tarball not found: $TARBALL" >&2
    exit 1
fi

STAGE_DIR="$(mktemp -d -t xcitedstream-appimage.XXXXXX)"
trap 'rm -rf "$STAGE_DIR"' EXIT

APPDIR="$STAGE_DIR/XcitedStream.AppDir"
mkdir -p "$APPDIR/usr/bin" "$APPDIR/usr/lib" "$APPDIR/usr/share/applications" "$APPDIR/usr/share/icons/hicolor/256x256/apps"

echo "[package-appimage] Unpacking portable Linux bundle into AppDir..."
tar -xzf "$TARBALL" -C "$APPDIR/usr/bin"

if [[ -d "$APPDIR/usr/bin/lib" ]]; then
    cp -a "$APPDIR/usr/bin/lib/." "$APPDIR/usr/lib/"
fi

# AppRun entry point
cat > "$APPDIR/AppRun" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
HERE="$(dirname "$(readlink -f "${0}")")"
export LD_LIBRARY_PATH="$HERE/usr/lib:$HERE/usr/bin/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD=1
if [[ -z "${SSL_CERT_FILE:-}" ]]; then
    for ca in \
        /etc/ssl/certs/ca-certificates.crt \
        /etc/pki/tls/certs/ca-bundle.crt \
        /etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem \
        /etc/ssl/ca-bundle.pem; do
        if [[ -f "$ca" ]]; then
            export SSL_CERT_FILE="$ca"
            break
        fi
    done
fi
exec "$HERE/usr/bin/XcitedStream" "$@"
EOF
chmod +x "$APPDIR/AppRun"

# Desktop entry & icon required by AppImage spec
cat > "$APPDIR/XcitedStream.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=XcitedStream
GenericName=Xbox Remote Play Client
Comment=Low-latency native Xbox Remote Play streaming client
Exec=XcitedStream
Icon=xcitedstream
Categories=Game;Network;
Terminal=false
EOF
cp -f "$APPDIR/XcitedStream.desktop" "$APPDIR/usr/share/applications/XcitedStream.desktop"

ICON_SRC="$PROJECT_ROOT/resources/xcitedstream_icon.png"
if [[ -f "$ICON_SRC" ]]; then
    cp -f "$ICON_SRC" "$APPDIR/xcitedstream.png"
    cp -f "$ICON_SRC" "$APPDIR/.DirIcon"
    cp -f "$ICON_SRC" "$APPDIR/usr/share/icons/hicolor/256x256/apps/xcitedstream.png"
fi

if [[ -z "$APPIMAGETOOL" ]]; then
    if command -v appimagetool >/dev/null 2>&1; then
        APPIMAGETOOL="$(command -v appimagetool)"
    else
        APPIMAGETOOL="$STAGE_DIR/appimagetool-${ARCH}.AppImage"
        echo "[package-appimage] Downloading appimagetool-${ARCH}.AppImage..."
        curl -fsSL "https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-${ARCH}.AppImage" \
            -o "$APPIMAGETOOL"
        chmod +x "$APPIMAGETOOL"
    fi
fi

mkdir -p "$OUT_DIR"
OUT_PATH="$OUT_DIR/$OUT_NAME"
echo "[package-appimage] Building $OUT_PATH (ARCH=${ARCH})..."
ARCH="${ARCH}" APPIMAGE_EXTRACT_AND_RUN=1 "$APPIMAGETOOL" --no-appstream "$APPDIR" "$OUT_PATH"
chmod +x "$OUT_PATH"

ls -lh "$OUT_PATH"
sha256sum "$OUT_PATH"
