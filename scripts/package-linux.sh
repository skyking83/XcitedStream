#!/usr/bin/env bash
# Package XcitedStream Linux (x86_64 / aarch64) build into a portable SteamOS-compatible tarball
# for Steam Deck, Steam Frame, Bazzite, and general Linux desktops.
#
# Bundles non-system runtime shared libraries (FFmpeg, SDL2, etc.) into lib/ while
# explicitly EXCLUDING core glibc, C++ runtime, Mesa/OpenGL/Vulkan/Turnip/Zink,
# VA-API, DRM, X11/Wayland, and PipeWire/PulseAudio libraries so SteamOS's native
# GPU & audio drivers are always used.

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

BUILD_DIR="$PROJECT_ROOT/build-linux"
OUT_DIR="$PROJECT_ROOT/dist"
ARCH="$(normalize_arch "$(uname -m)")"
ARCHIVE_NAME=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir)
            BUILD_DIR="$2"; shift 2 ;;
        --out-dir)
            OUT_DIR="$2"; shift 2 ;;
        --arch)
            ARCH="$(normalize_arch "$2")"; shift 2 ;;
        --archive-name)
            ARCHIVE_NAME="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $0 [--build-dir <dir>] [--out-dir <dir>] [--arch x86_64|aarch64] [--archive-name <name.tar.gz>]"
            exit 0 ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1 ;;
    esac
done

if [[ -z "$ARCHIVE_NAME" ]]; then
    ARCHIVE_NAME="XcitedStream-linux-${ARCH}.tar.gz"
fi

BIN_PATH="$BUILD_DIR/XcitedStream"
if [[ ! -f "$BIN_PATH" ]]; then
    echo "[package-linux] ERROR: Binary not found at '$BIN_PATH'" >&2
    exit 1
fi

STAGE_DIR="$(mktemp -d -t xcitedstream-pkg.XXXXXX)"
trap 'rm -rf "$STAGE_DIR"' EXIT

PKG_ROOT="$STAGE_DIR/XcitedStream"
mkdir -p "$PKG_ROOT/lib" "$PKG_ROOT/scripts" "$PKG_ROOT/resources/steamgrid"

echo "[package-linux] Staging XcitedStream binary and assets..."
cp -f "$BIN_PATH" "$PKG_ROOT/XcitedStream"
chmod +x "$PKG_ROOT/XcitedStream"

# Copy scripts
cp -f "$PROJECT_ROOT/scripts/add_to_steam.py" "$PKG_ROOT/scripts/add_to_steam.py"
chmod +x "$PKG_ROOT/scripts/add_to_steam.py"
if [[ -f "$PROJECT_ROOT/scripts/install-steamos.sh" ]]; then
    cp -f "$PROJECT_ROOT/scripts/install-steamos.sh" "$PKG_ROOT/scripts/install-steamos.sh"
    chmod +x "$PKG_ROOT/scripts/install-steamos.sh"
fi

# Copy icon & Steam Grid artwork
if [[ -f "$PROJECT_ROOT/resources/xcitedstream_icon.png" ]]; then
    cp -f "$PROJECT_ROOT/resources/xcitedstream_icon.png" "$PKG_ROOT/resources/xcitedstream_icon.png"
fi
if [[ -d "$PROJECT_ROOT/resources/steamgrid" ]]; then
    cp -f "$PROJECT_ROOT/resources/steamgrid/"*.png "$PKG_ROOT/resources/steamgrid/" 2>/dev/null || true
fi

# System & graphics/audio driver libraries that MUST NOT be bundled
# (must resolve from SteamOS / host Linux so AMD Mesa, VA-API, glibc, PipeWire work natively)
is_excluded_lib() {
    local base="$1"
    case "$base" in
        linux-vdso.so*|ld-linux*.so*) return 0 ;;
        # Core C / POSIX / glibc
        libc.so*|libm.so*|libmvec.so*|libpthread.so*|libdl.so*|librt.so*|libresolv.so*|libutil.so*|libcrypt.so*|libnsl.so*|libanl.so*|libnss*.so*|libBrokenLocale.so*|libthread_db.so*) return 0 ;;
        # C++ / GCC runtime (SteamOS Arch has newer ABI-compatible libstdc++/libgcc_s)
        libstdc++.so*|libgcc_s.so*|libgomp.so*) return 0 ;;
        # GPU / OpenGL / EGL / Vulkan / VA-API / DRM / GBM (always use host Mesa/GPU drivers; bundle libvdpau stub for minimal distros)
        libGL.so*|libGLX*.so*|libGLdispatch.so*|libOpenGL.so*|libEGL*.so*|libGLES*.so*|libvulkan.so*) return 0 ;;
        libva.so*|libva-*.so*|libdrm.so*|libdrm_*.so*|libgbm.so*) return 0 ;;
        # Display servers (X11 / Wayland / XCB / XKB; bundle libXss so Steam Frame / minimal Wayland distros without libxss work)
        libX11*.so*|libXext.so*|libXcursor.so*|libXi.so*|libXfixes.so*|libXrandr.so*|libXxf86vm.so*|libXrender.so*|libXinerama.so*|libXau.so*|libXdmcp.so*|libXdamage.so*|libXcomposite.so*|libXtst.so*) return 0 ;;
        libxcb*.so*|libxkbcommon*.so*|libwayland-*.so*) return 0 ;;
        # Host Audio / IPC / System services
        libasound.so*|libpulse*.so*|libpipewire*.so*|libjack*.so*|libdbus-*.so*|libudev.so*|libsystemd.so*|libcap.so*|libgcrypt.so*|libgpg-error.so*|liblz4.so*|libzstd.so*|liblzma.so*) return 0 ;;
        # Host GLib / Fonts / Security / NSS (bundle libbz2 so Fedora/Bazzite which uses libbz2.so.1 works seamlessly!)
        libglib-*.so*|libgobject-*.so*|libgio-*.so*|libgmodule-*.so*|libgthread-*.so*|libpcre*.so*|libffi.so*|libselinux.so*|libmount.so*|libblkid.so*|libuuid.so*|libexpat.so*|libfontconfig.so*|libfreetype.so*|libz.so*) return 0 ;;
        *) return 1 ;;
    esac
}

echo "[package-linux] Collecting non-system runtime shared libraries..."
declare -A VISITED=()
QUEUE=("$PKG_ROOT/XcitedStream")

while [[ ${#QUEUE[@]} -gt 0 ]]; do
    current="${QUEUE[0]}"
    QUEUE=("${QUEUE[@]:1}")

    while IFS= read -r line; do
        # Parse ldd lines like: "libfoo.so.1 => /lib/x86_64-linux-gnu/libfoo.so.1 (0x...)"
        if [[ "$line" =~ ^[[:space:]]*([^[:space:]]+)[[:space:]]*=\>[[:space:]]*([^[:space:]]+) ]]; then
            soname="${BASH_REMATCH[1]}"
            libpath="${BASH_REMATCH[2]}"
            [[ "$libpath" == "not" || ! -f "$libpath" ]] && continue
            if is_excluded_lib "$soname"; then
                continue
            fi
            if [[ -z "${VISITED[$soname]:-}" ]]; then
                VISITED["$soname"]=1
                real_lib="$(readlink -f "$libpath")"
                cp -L "$real_lib" "$PKG_ROOT/lib/$soname"
                QUEUE+=("$PKG_ROOT/lib/$soname")
            fi
        fi
    done < <(ldd "$current" 2>/dev/null || true)
done

# Set RPATH to $ORIGIN/lib if patchelf is available (belt-and-suspenders alongside XcitedStream.sh)
if command -v patchelf >/dev/null 2>&1; then
    patchelf --set-rpath '$ORIGIN/lib' "$PKG_ROOT/XcitedStream" || true
fi

# Generate clean SteamOS/Linux launcher wrapper
cat > "$PKG_ROOT/XcitedStream.sh" <<'EOF'
#!/usr/bin/env bash
# XcitedStream SteamOS / Linux Launcher Wrapper
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [[ -d "$SCRIPT_DIR/lib" ]]; then
    export LD_LIBRARY_PATH="$SCRIPT_DIR/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi

# Clean SDL2 video/audio driver defaults (respects user & Gamescope overrides)
if [[ -z "${SDL_VIDEODRIVER:-}" ]]; then
    if [[ -n "${GAMESCOPE_WAYLAND_DISPLAY:-}" || -n "${DISPLAY:-}" ]]; then
        export SDL_VIDEODRIVER="x11"
    elif [[ -n "${WAYLAND_DISPLAY:-}" ]]; then
        export SDL_VIDEODRIVER="wayland"
    fi
fi

if [[ -z "${SDL_AUDIODRIVER:-}" ]]; then
    if [[ -S "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/pipewire-0" ]]; then
        export SDL_AUDIODRIVER="pipewire,pulseaudio,alsa"
    else
        export SDL_AUDIODRIVER="pulseaudio,alsa"
    fi
fi

export SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD=1

# Ensure bundled libcurl resolves TLS CA certificates across Ubuntu, Arch/SteamOS, Fedora/Bazzite, and openSUSE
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

exec "$SCRIPT_DIR/XcitedStream" "$@"
EOF
chmod +x "$PKG_ROOT/XcitedStream.sh"

mkdir -p "$OUT_DIR"
ARCHIVE_PATH="$OUT_DIR/$ARCHIVE_NAME"
echo "[package-linux] Creating archive: $ARCHIVE_PATH"
tar -C "$PKG_ROOT" -czf "$ARCHIVE_PATH" .

echo "[package-linux] Bundled shared libraries ($(ls -1 "$PKG_ROOT/lib" | wc -l)):"
ls -1 "$PKG_ROOT/lib" | sed 's/^/  - /' || true
echo "[package-linux] Output archive:"
ls -lh "$ARCHIVE_PATH"
if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$ARCHIVE_PATH"
fi
