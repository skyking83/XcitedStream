#!/usr/bin/env bash
# XcitedStream Universal 1-Command Installer (macOS, Steam Deck, Bazzite, & All Linux)
#
# Auto-detects OS, CPU architecture (arm64 / x86_64), and Linux environment:
#   - macOS (Apple Silicon arm64 or Intel x86_64): installs XcitedStream.app to /Applications
#   - Steam Deck (SteamOS) & Bazzite-Deck / Game Mode: installs portable bundle, adds to Steam
#     Library with 5 custom Game Mode artworks, and enables in-place auto-updates (zero sudo)
#   - Bazzite Desktop / Fedora Atomic (immutable OSTree): installs single-file Flatpak (zero sudo)
#   - All other Linux desktops (Ubuntu, Debian, Fedora, Arch, Mint, Pop!_OS, openSUSE, etc.):
#     installs universal AppImage to ~/Applications with desktop entry + in-place auto-updates
#
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.sh | bash
#
# Optional flags (when invoked with `bash -s -- <flags>`):
#   --steam       Force Steam Game Mode / Steam Deck install (portable bundle + Steam Library)
#   --flatpak     Force Flatpak install on Linux (zero sudo)
#   --appimage    Force AppImage install on Linux (zero sudo + auto-updates)
#   --deb         Force system .deb install (Debian/Ubuntu/Mint/Pop!_OS, uses sudo)
#   --rpm         Force system .rpm install (Fedora/Nobara/openSUSE/RHEL, uses sudo)
#   --uninstall   Uninstall XcitedStream for the detected platform
#   -h, --help    Show help

set -euo pipefail

REPO="${XCITED_REPO:-skyking83/XcitedStream}"
RELEASE_BASE="https://github.com/${REPO}/releases/latest/download"
RAW_BASE="https://raw.githubusercontent.com/${REPO}/main"
APP_ID="io.github.skyking83.XcitedStream"

FORCE_METHOD=""
UNINSTALL=0

if [[ -t 1 && -z "${NO_COLOR:-}" ]]; then
    C_RESET='\033[0m'; C_BOLD='\033[1m'; C_GREEN='\033[1;32m'
    C_CYAN='\033[1;36m'; C_YELLOW='\033[1;33m'; C_RED='\033[1;31m'
else
    C_RESET=''; C_BOLD=''; C_GREEN=''; C_CYAN=''; C_YELLOW=''; C_RED=''
fi

info() { printf "${C_CYAN}[XcitedStream]${C_RESET} %s\n" "$*"; }
ok()   { printf "${C_GREEN}[  OK  ]${C_RESET} %s\n" "$*"; }
warn() { printf "${C_YELLOW}[ WARN ]${C_RESET} %s\n" "$*" >&2; }
err()  { printf "${C_RED}[ FAIL ]${C_RESET} %s\n" "$*" >&2; }

usage() {
    cat <<'EOF'
XcitedStream Universal Installer (macOS, Steam Deck, Bazzite, & Linux)

Usage:
  curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.sh | bash
  curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.sh | bash -s -- [options]

Options:
  --steam       Install portable bundle + add to Steam Library with custom artwork
  --flatpak     Install Flatpak bundle (recommended on Bazzite / immutable distros)
  --appimage    Install AppImage to ~/Applications with desktop launcher + auto-updates
  --deb         Install system .deb package (Ubuntu/Debian/Mint/Pop!_OS)
  --rpm         Install system .rpm package (Fedora/Nobara/openSUSE/RHEL)
  --uninstall   Remove XcitedStream
  -h, --help    Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --steam|--steamos|--deck) FORCE_METHOD="steam"; shift ;;
        --flatpak)                FORCE_METHOD="flatpak"; shift ;;
        --appimage)               FORCE_METHOD="appimage"; shift ;;
        --deb)                    FORCE_METHOD="deb"; shift ;;
        --rpm)                    FORCE_METHOD="rpm"; shift ;;
        --uninstall)              UNINSTALL=1; shift ;;
        -h|--help)                usage; exit 0 ;;
        *)                        err "Unknown option: $1"; usage; exit 1 ;;
    esac
done

printf "\n${C_GREEN}${C_BOLD}========================================================${C_RESET}\n"
printf "${C_BOLD}  XCITED ${C_GREEN}STREAM${C_RESET} — Universal Installer\n"
printf "${C_GREEN}${C_BOLD}========================================================${C_RESET}\n\n"

OS="$(uname -s)"
ARCH="$(uname -m)"

# ==============================================================================
# macOS (Apple Silicon arm64 & Intel x86_64)
# ==============================================================================
if [[ "$OS" == "Darwin" ]]; then
    case "$ARCH" in
        arm64|aarch64) MAC_ARCH="arm64"; ARCH_LABEL="Apple Silicon (arm64)" ;;
        x86_64)        MAC_ARCH="x86_64"; ARCH_LABEL="Intel (x86_64)" ;;
        *)             err "Unsupported macOS architecture: $ARCH"; exit 1 ;;
    esac

    if [[ -w "/Applications" ]]; then
        TARGET_APPS="/Applications"
    else
        TARGET_APPS="$HOME/Applications"
        mkdir -p "$TARGET_APPS"
    fi
    APP_DEST="$TARGET_APPS/XcitedStream.app"

    if [[ "$UNINSTALL" -eq 1 ]]; then
        info "Removing $APP_DEST..."
        rm -rf "$APP_DEST"
        ok "Uninstalled XcitedStream from $TARGET_APPS."
        exit 0
    fi

    ASSET="XcitedStream-macos-${MAC_ARCH}.tar.gz"
    TMP_DIR="$(mktemp -d -t xcitedstream-mac.XXXXXX)"
    trap 'rm -rf "$TMP_DIR"' EXIT

    info "Detected macOS $ARCH_LABEL"
    info "Downloading $ASSET from GitHub Releases..."
    curl -fSL --retry 3 --retry-delay 2 --progress-bar "${RELEASE_BASE}/${ASSET}" -o "$TMP_DIR/$ASSET"
    ok "Download complete."

    info "Installing XcitedStream.app to $TARGET_APPS..."
    tar -xzf "$TMP_DIR/$ASSET" -C "$TMP_DIR"
    if [[ ! -d "$TMP_DIR/XcitedStream.app" ]]; then
        err "XcitedStream.app not found in downloaded archive."
        exit 1
    fi

    rm -rf "$APP_DEST"
    mv "$TMP_DIR/XcitedStream.app" "$APP_DEST"
    xattr -cr "$APP_DEST" 2>/dev/null || true

    ok "Installed XcitedStream to: $APP_DEST"
    printf "\n${C_GREEN}${C_BOLD}XcitedStream is ready!${C_RESET}\n"
    printf "  • Launch from Spotlight / Applications -> XcitedStream\n"
    printf "  • Or run: open \"%s\"\n\n" "$APP_DEST"
    exit 0
fi

# ==============================================================================
# Linux (Steam Deck, Bazzite, Fedora, Ubuntu, Arch, openSUSE, etc.)
# ==============================================================================
if [[ "$OS" != "Linux" ]]; then
    err "Unsupported OS: $OS (for Windows, run install.ps1 in PowerShell)."
    exit 1
fi

if [[ "$ARCH" != "x86_64" && "$ARCH" != "amd64" ]]; then
    err "Unsupported Linux architecture: $ARCH (XcitedStream Linux releases currently target x86_64)."
    exit 1
fi

DISTRO_ID=""
DISTRO_LIKE=""
DISTRO_VARIANT=""
if [[ -r /etc/os-release ]]; then
    # shellcheck disable=SC1091
    source /etc/os-release || true
    DISTRO_ID="${ID:-}"
    DISTRO_LIKE="${ID_LIKE:-}"
    DISTRO_VARIANT="${VARIANT_ID:-}"
fi
DMI_PROD="$(cat /sys/class/dmi/id/product_name 2>/dev/null | tr '[:upper:]' '[:lower:]' || true)"

IS_STEAM_DECK_HW=0
if [[ "$DMI_PROD" == *jupiter* || "$DMI_PROD" == *galileo* || "$DMI_PROD" == *"rog ally"* || "$DMI_PROD" == *"legion go"* || "$DMI_PROD" == *ayaneo* ]]; then
    IS_STEAM_DECK_HW=1
fi

IS_GAME_MODE_DISTRO=0
if [[ "$DISTRO_ID" == "steamos" || "$DISTRO_ID" == "chimeraos" || -n "${GAMESCOPE_WAYLAND_DISPLAY:-}" || -n "${SteamGamepadUI:-}" ]]; then
    IS_GAME_MODE_DISTRO=1
elif [[ "$DISTRO_ID" == "bazzite" && ( "$DISTRO_VARIANT" == *deck* || "$IS_STEAM_DECK_HW" -eq 1 || -x /usr/bin/gamescope-session ) ]]; then
    IS_GAME_MODE_DISTRO=1
fi

IS_IMMUTABLE=0
if [[ -f /run/ostree-booted || "$DISTRO_ID" == "bazzite" || "$DISTRO_ID" == "silverblue" || "$DISTRO_ID" == "kinoite" || "$DISTRO_ID" == "aurora" || "$DISTRO_ID" == "bluefin" ]]; then
    IS_IMMUTABLE=1
fi

# Choose best install method if not explicitly forced
METHOD="$FORCE_METHOD"
if [[ -z "$METHOD" ]]; then
    if [[ "$IS_GAME_MODE_DISTRO" -eq 1 ]]; then
        METHOD="steam"
    elif [[ "$IS_IMMUTABLE" -eq 1 ]] && command -v flatpak >/dev/null 2>&1; then
        METHOD="flatpak"
    else
        METHOD="appimage"
    fi
fi

info "Detected Linux x86_64 (distro=${DISTRO_ID:-unknown}${DISTRO_VARIANT:+/$DISTRO_VARIANT}, method=${METHOD})"

case "$METHOD" in
    steam)
        if [[ "$UNINSTALL" -eq 1 ]]; then
            curl -fsSL "${RAW_BASE}/scripts/install-steamos.sh" | bash -s -- --uninstall
        else
            curl -fsSL "${RAW_BASE}/scripts/install-steamos.sh" | bash
        fi
        ;;

    flatpak)
        if ! command -v flatpak >/dev/null 2>&1; then
            err "flatpak is not installed on this system. Try --appimage instead."
            exit 1
        fi
        if [[ "$UNINSTALL" -eq 1 ]]; then
            flatpak uninstall --user -y "$APP_ID" || true
            ok "Uninstalled XcitedStream Flatpak."
            exit 0
        fi
        TMP_DIR="$(mktemp -d -t xcitedstream-fp.XXXXXX)"
        trap 'rm -rf "$TMP_DIR"' EXIT
        ASSET="XcitedStream-linux-x86_64.flatpak"
        info "Ensuring Flathub runtime remote is configured..."
        flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo >/dev/null 2>&1 || true
        info "Downloading $ASSET..."
        curl -fSL --retry 3 --retry-delay 2 --progress-bar "${RELEASE_BASE}/${ASSET}" -o "$TMP_DIR/$ASSET"
        ok "Download complete."
        info "Installing Flatpak bundle (user-level, zero sudo)..."
        flatpak install --user -y --reinstall "$TMP_DIR/$ASSET"
        ok "Installed XcitedStream Flatpak ($APP_ID)!"
        printf "\n${C_GREEN}${C_BOLD}XcitedStream is ready!${C_RESET}\n"
        printf "  • Launch from your Application Menu -> XcitedStream\n"
        printf "  • Or run: flatpak run %s\n\n" "$APP_ID"
        ;;

    appimage)
        INSTALL_DIR="$HOME/Applications"
        APPIMAGE_PATH="$INSTALL_DIR/XcitedStream-linux-x86_64.AppImage"
        ICON_PATH="$HOME/.local/share/icons/hicolor/256x256/apps/xcitedstream.png"
        DESKTOP_PATH="$HOME/.local/share/applications/XcitedStream.desktop"

        if [[ "$UNINSTALL" -eq 1 ]]; then
            rm -f "$APPIMAGE_PATH" "$ICON_PATH" "$DESKTOP_PATH"
            update-desktop-database "$HOME/.local/share/applications" 2>/dev/null || true
            ok "Uninstalled XcitedStream AppImage."
            exit 0
        fi

        mkdir -p "$INSTALL_DIR" "$(dirname "$ICON_PATH")" "$(dirname "$DESKTOP_PATH")"
        ASSET="XcitedStream-linux-x86_64.AppImage"
        info "Downloading $ASSET to $APPIMAGE_PATH..."
        curl -fSL --retry 3 --retry-delay 2 --progress-bar "${RELEASE_BASE}/${ASSET}" -o "${APPIMAGE_PATH}.tmp"
        chmod +x "${APPIMAGE_PATH}.tmp"
        mv -f "${APPIMAGE_PATH}.tmp" "$APPIMAGE_PATH"
        ok "Download complete."

        curl -fsSL "${RAW_BASE}/resources/xcitedstream_icon.png" -o "$ICON_PATH" 2>/dev/null || true
        cat > "$DESKTOP_PATH" <<EOF
[Desktop Entry]
Type=Application
Name=XcitedStream
GenericName=Xbox Remote Play Client
Comment=Low-latency native Xbox Remote Play streaming client
Exec=${APPIMAGE_PATH}
Icon=xcitedstream
Categories=Game;Network;
Terminal=false
StartupNotify=true
EOF
        update-desktop-database "$HOME/.local/share/applications" 2>/dev/null || true
        ok "Installed XcitedStream AppImage (with automatic in-place updates)!"
        printf "\n${C_GREEN}${C_BOLD}XcitedStream is ready!${C_RESET}\n"
        printf "  • Launch from your Application Menu -> XcitedStream\n"
        printf "  • Or run: %s\n\n" "$APPIMAGE_PATH"
        ;;

    deb)
        if [[ "$UNINSTALL" -eq 1 ]]; then
            sudo apt-get remove -y xcitedstream
            ok "Uninstalled xcitedstream .deb package."
            exit 0
        fi
        TMP_DIR="$(mktemp -d -t xcitedstream-deb.XXXXXX)"
        trap 'rm -rf "$TMP_DIR"' EXIT
        ASSET="XcitedStream-linux-x86_64.deb"
        info "Downloading $ASSET..."
        curl -fSL --retry 3 --retry-delay 2 --progress-bar "${RELEASE_BASE}/${ASSET}" -o "$TMP_DIR/$ASSET"
        info "Installing .deb package (requires sudo)..."
        sudo apt-get install -y "$TMP_DIR/$ASSET"
        ok "Installed XcitedStream (.deb)!"
        ;;

    rpm)
        if [[ "$UNINSTALL" -eq 1 ]]; then
            if command -v dnf >/dev/null 2>&1; then
                sudo dnf remove -y xcitedstream
            else
                sudo rpm -e xcitedstream
            fi
            ok "Uninstalled xcitedstream .rpm package."
            exit 0
        fi
        TMP_DIR="$(mktemp -d -t xcitedstream-rpm.XXXXXX)"
        trap 'rm -rf "$TMP_DIR"' EXIT
        ASSET="XcitedStream-linux-x86_64.rpm"
        info "Downloading $ASSET..."
        curl -fSL --retry 3 --retry-delay 2 --progress-bar "${RELEASE_BASE}/${ASSET}" -o "$TMP_DIR/$ASSET"
        info "Installing .rpm package (requires sudo)..."
        if command -v dnf >/dev/null 2>&1; then
            sudo dnf install -y "$TMP_DIR/$ASSET"
        elif command -v zypper >/dev/null 2>&1; then
            sudo zypper --non-interactive install --allow-unsigned-rpm "$TMP_DIR/$ASSET"
        else
            sudo rpm -Uvh "$TMP_DIR/$ASSET"
        fi
        ok "Installed XcitedStream (.rpm)!"
        ;;
esac
