#!/usr/bin/env bash
# Package XcitedStream Linux (x86_64 / aarch64) portable tarball into a single-file Flatpak bundle
# (io.github.skyking83.XcitedStream) — the #1 native zero-root package format for Bazzite,
# Fedora Silverblue/Kinoite, SteamOS Discover, Pop!_OS, Linux Mint, and all Flatpak distros.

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
APP_ID="io.github.skyking83.XcitedStream"
RUNTIME_VER="24.08"
APP_VERSION="1.0.0"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --arch) ARCH="$(normalize_arch "$2")"; shift 2 ;;
        --tarball) TARBALL="$2"; shift 2 ;;
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --out-name) OUT_NAME="$2"; shift 2 ;;
        --version) APP_VERSION="$2"; shift 2 ;;
        --runtime-version) RUNTIME_VER="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $0 [--arch x86_64|aarch64] [--tarball <path>] [--out-dir <dir>] [--out-name <file.flatpak>] [--version <ver>]"
            exit 0 ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1 ;;
    esac
done

[[ -n "$TARBALL" ]]  || TARBALL="$PROJECT_ROOT/dist/XcitedStream-linux-${ARCH}.tar.gz"
[[ -n "$OUT_NAME" ]] || OUT_NAME="XcitedStream-linux-${ARCH}.flatpak"

if [[ ! -f "$TARBALL" ]]; then
    echo "[package-flatpak] ERROR: Linux tarball not found: $TARBALL" >&2
    exit 1
fi

if ! command -v flatpak >/dev/null 2>&1; then
    echo "[package-flatpak] ERROR: 'flatpak' is required to build .flatpak bundles." >&2
    exit 1
fi

WORK_DIR="$(mktemp -d -t xcitedstream-flatpak.XXXXXX)"
trap 'rm -rf "$WORK_DIR"' EXIT

BUILD_DIR="$WORK_DIR/build"
REPO_DIR="$WORK_DIR/repo"

echo "[package-flatpak] Initializing Flatpak build tree ($APP_ID, arch=$ARCH, Freedesktop $RUNTIME_VER)..."
flatpak build-init --arch="$ARCH" "$BUILD_DIR" "$APP_ID" \
    org.freedesktop.Sdk org.freedesktop.Platform "$RUNTIME_VER"

FILES="$BUILD_DIR/files"
mkdir -p \
    "$FILES/bin" \
    "$FILES/lib/xcitedstream" \
    "$FILES/share/applications" \
    "$FILES/share/icons/hicolor/256x256/apps" \
    "$FILES/share/metainfo"

echo "[package-flatpak] Unpacking portable Linux payload..."
tar -xzf "$TARBALL" -C "$FILES/lib/xcitedstream"
chmod +x "$FILES/lib/xcitedstream/XcitedStream"

cat > "$FILES/bin/xcitedstream" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
export LD_LIBRARY_PATH="/app/lib/xcitedstream/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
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
exec /app/lib/xcitedstream/XcitedStream "$@"
EOF
chmod +x "$FILES/bin/xcitedstream"

cat > "$FILES/share/applications/${APP_ID}.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=XcitedStream
GenericName=Xbox Remote Play Client
Comment=Low-latency native Xbox Remote Play streaming client
Exec=xcitedstream
Icon=${APP_ID}
Categories=Game;Network;
Keywords=Xbox;Remote Play;Streaming;GamePass;Controller;
Terminal=false
StartupNotify=true
EOF

ICON_SRC="$PROJECT_ROOT/resources/xcitedstream_icon.png"
if [[ -f "$ICON_SRC" ]]; then
    cp -f "$ICON_SRC" "$FILES/share/icons/hicolor/256x256/apps/${APP_ID}.png"
fi

cat > "$FILES/share/metainfo/${APP_ID}.metainfo.xml" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<component type="desktop-application">
  <id>${APP_ID}</id>
  <name>XcitedStream</name>
  <summary>Low-latency native Xbox Remote Play client</summary>
  <metadata_license>CC0-1.0</metadata_license>
  <project_license>MIT</project_license>
  <description>
    <p>XcitedStream is a fast, native C++20 Xbox Remote Play client with hardware-accelerated VA-API &amp; V4L2 M2M video decoding, AMD FidelityFX CAS upscaling, low-latency PipeWire audio, controller-first navigation, and a built-in Auto-Tune suite for Steam Deck, Steam Frame, Bazzite, and Linux desktops.</p>
  </description>
  <launchable type="desktop-id">${APP_ID}.desktop</launchable>
  <url type="homepage">https://github.com/skyking83/XcitedStream</url>
  <releases>
    <release version="${APP_VERSION}" date="$(date -u +%Y-%m-%d)"/>
  </releases>
</component>
EOF

echo "[package-flatpak] Finalizing Flatpak sandbox permissions..."
flatpak build-finish "$BUILD_DIR" \
    --command=xcitedstream \
    --share=ipc \
    --share=network \
    --socket=wayland \
    --socket=fallback-x11 \
    --socket=pulseaudio \
    --device=all \
    --filesystem=xdg-pictures/XcitedStream:create \
    --env=SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD=1

echo "[package-flatpak] Exporting OSTree repo and generating single-file .flatpak bundle..."
flatpak build-export "$REPO_DIR" "$BUILD_DIR"

mkdir -p "$OUT_DIR"
OUT_PATH="$OUT_DIR/$OUT_NAME"
flatpak build-bundle --arch="$ARCH" "$REPO_DIR" "$OUT_PATH" "$APP_ID" \
    --runtime-repo=https://flathub.org/repo/flathub.flatpakrepo

ls -lh "$OUT_PATH"
sha256sum "$OUT_PATH"
