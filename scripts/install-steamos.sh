#!/usr/bin/env bash
# XcitedStream 1-Command SteamOS Installer (Steam Deck & Steam Frame)
#
# Zero sudo required — leaves SteamOS's read-only root filesystem untouched.
# Supports both x86_64 (Steam Deck / Bazzite-Deck) and aarch64 (Steam Frame).
#
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install-steamos.sh | bash
#
# Options:
#   --repo <owner/repo>         GitHub repository (default: skyking83/XcitedStream or $XCITED_REPO)
#   --version <tag>             Install a specific release tag (default: latest)
#   --local <tar.gz|dir>        Install from a local tarball or extracted directory
#   --install-dir <dir>         Target directory (default: ~/Applications/XcitedStream)
#   --app-name <name>           Custom Steam Library shortcut name (e.g. "XcitedStream Deck")
#   --update                    Update an existing installation (preserves user data)
#   --uninstall                 Remove XcitedStream, desktop entry, and Steam shortcut
#   --no-restart-steam          Do not stop/restart Steam around shortcut registration
#   -h, --help                  Show this help message

set -euo pipefail

# Defaults
REPO="${XCITED_REPO:-skyking83/XcitedStream}"
VERSION="${XCITED_VERSION:-latest}"
INSTALL_DIR="${XCITED_INSTALL_DIR:-$HOME/Applications/XcitedStream}"
APP_NAME="${XCITED_APP_NAME:-}"
LOCAL_SOURCE=""
MODE="install"
RESTART_STEAM=1
STEAM_WAS_RUNNING=0
RAW_ARCH="$(uname -m)"
case "$RAW_ARCH" in
    x86_64|amd64)  LINUX_ARCH="x86_64" ;;
    aarch64|arm64) LINUX_ARCH="aarch64" ;;
    *)             LINUX_ARCH="$RAW_ARCH" ;;
esac
ASSET_NAME="XcitedStream-linux-${LINUX_ARCH}.tar.gz"
DESKTOP_FILE="$HOME/.local/share/applications/XcitedStream.desktop"
DESKTOP_SHORTCUT="$HOME/Desktop/XcitedStream.desktop"

# Color helpers (disabled when NO_COLOR is set or stdout is not a terminal)
if [[ -t 1 && -z "${NO_COLOR:-}" ]]; then
    C_RESET='\033[0m'
    C_BOLD='\033[1m'
    C_GREEN='\033[1;32m'
    C_CYAN='\033[1;36m'
    C_YELLOW='\033[1;33m'
    C_RED='\033[1;31m'
    C_DIM='\033[2m'
else
    C_RESET='' C_BOLD='' C_GREEN='' C_CYAN='' C_YELLOW='' C_RED='' C_DIM=''
fi

info()    { printf "${C_CYAN}[XcitedStream]${C_RESET} %s\n" "$*"; }
ok()      { printf "${C_GREEN}[  OK  ]${C_RESET} %s\n" "$*"; }
warn()    { printf "${C_YELLOW}[ WARN ]${C_RESET} %s\n" "$*" >&2; }
err()     { printf "${C_RED}[ FAIL ]${C_RESET} %s\n" "$*" >&2; }
banner()  {
    printf "\n${C_GREEN}${C_BOLD}========================================================${C_RESET}\n"
    printf "${C_BOLD}  XCITED ${C_GREEN}STREAM${C_RESET} ${C_DIM}— SteamOS Installer (Steam Deck & Steam Frame)${C_RESET}\n"
    printf "${C_GREEN}${C_BOLD}========================================================${C_RESET}\n\n"
}

usage() {
    cat <<'EOF'
XcitedStream SteamOS / Steam Deck Installer (zero sudo)

Usage:
  install-steamos.sh [options]

Options:
  --repo <owner/repo>         GitHub repository (default: $XCITED_REPO or skyking83/XcitedStream)
  --version <tag>             Release tag to install, e.g. v1.0.0 (default: latest)
  --local <path>              Install from a local .tar.gz archive or unpacked directory
  --install-dir <dir>         Install location (default: ~/Applications/XcitedStream)
  --app-name <name>           Custom Steam Library shortcut name (avoids Remote Play collisions)
  --update                    Update existing installation while preserving user data
  --uninstall                 Uninstall XcitedStream, desktop files, and Steam shortcut
  --no-restart-steam          Skip automatic Steam stop/restart around registration
  -h, --help                  Show this help text
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --repo)
            [[ $# -ge 2 ]] || { err "--repo requires a value"; exit 1; }
            REPO="$2"; shift 2 ;;
        --version)
            [[ $# -ge 2 ]] || { err "--version requires a value"; exit 1; }
            VERSION="$2"; shift 2 ;;
        --local)
            [[ $# -ge 2 ]] || { err "--local requires a path"; exit 1; }
            LOCAL_SOURCE="$2"; shift 2 ;;
        --install-dir)
            [[ $# -ge 2 ]] || { err "--install-dir requires a path"; exit 1; }
            INSTALL_DIR="$2"; shift 2 ;;
        --app-name)
            [[ $# -ge 2 ]] || { err "--app-name requires a value"; exit 1; }
            APP_NAME="$2"; shift 2 ;;
        --update)
            MODE="update"; shift ;;
        --uninstall)
            MODE="uninstall"; shift ;;
        --no-restart-steam)
            RESTART_STEAM=0; shift ;;
        -h|--help)
            usage; exit 0 ;;
        *)
            err "Unknown option: $1"
            usage
            exit 1 ;;
    esac
done

# Expand leading ~ in INSTALL_DIR / LOCAL_SOURCE if present
INSTALL_DIR="${INSTALL_DIR/#\~/$HOME}"
LOCAL_SOURCE="${LOCAL_SOURCE/#\~/$HOME}"

is_gamemode() {
    [[ -n "${GAMESCOPE_WAYLAND_DISPLAY:-}" ]] && return 0
    [[ "${XDG_CURRENT_DESKTOP:-}" == "gamescope" ]] && return 0
    if command -v pgrep >/dev/null 2>&1 && pgrep -x gamescope-session >/dev/null 2>&1; then
        return 0
    fi
    return 1
}

stop_steam_before_shortcut_edit() {
    STEAM_WAS_RUNNING=0

    if is_gamemode; then
        warn "Steam Deck Game Mode detected — cannot stop Steam without exiting Game Mode."
        warn "For cleanest shortcuts.vdf registration, run this installer from Desktop Mode."
        return 0
    fi

    if ! command -v pgrep >/dev/null 2>&1 || ! pgrep -x steam >/dev/null 2>&1; then
        return 0
    fi

    if [[ "$RESTART_STEAM" -eq 0 ]]; then
        warn "Steam is currently running (--no-restart-steam set). Steam may overwrite shortcuts.vdf when it exits."
        return 0
    fi

    if ! command -v steam >/dev/null 2>&1; then
        warn "Steam is running, but 'steam' CLI is not in PATH. Close Steam before updating shortcuts.vdf."
        return 0
    fi

    # Steam flushes its in-memory shortcuts.vdf on shutdown, so stop it BEFORE editing shortcuts.vdf
    # to prevent clobbered/duplicate shortcuts and Remote Play collisions.
    info "Stopping Steam cleanly before updating shortcuts.vdf..."
    STEAM_WAS_RUNNING=1
    steam -shutdown >/dev/null 2>&1 || true
    local waited=0
    while pgrep -x steam >/dev/null 2>&1 && [[ $waited -lt 20 ]]; do
        sleep 1
        waited=$((waited + 1))
    done
    if pgrep -x steam >/dev/null 2>&1; then
        warn "Steam is still shutting down after 20s — shortcuts.vdf may be overwritten when it exits."
        STEAM_WAS_RUNNING=0
        return 0
    fi
    # Allow Steam's final disk flush to settle before modifying shortcuts.vdf
    sleep 1
    ok "Steam stopped cleanly."
}

restart_steam_after_shortcut_edit() {
    if [[ "$RESTART_STEAM" -eq 0 ]]; then
        info "Skipping Steam restart (--no-restart-steam). Restart Steam to see XcitedStream in your Library."
        return 0
    fi

    if is_gamemode; then
        info "Restart Steam (Power -> Restart Steam) or switch Desktop/Game Mode to reload your Library."
        return 0
    fi

    if [[ "$STEAM_WAS_RUNNING" -eq 1 ]]; then
        nohup steam >/dev/null 2>&1 &
        disown || true
        ok "Steam relaunched in the background."
    else
        info "Steam is not currently running. Launch Steam to see XcitedStream in your Library."
    fi
}

do_uninstall() {
    banner
    info "Uninstalling XcitedStream from: $INSTALL_DIR"

    stop_steam_before_shortcut_edit

    if [[ -f "$INSTALL_DIR/scripts/add_to_steam.py" ]] && command -v python3 >/dev/null 2>&1; then
        local remove_args=("--install-dir" "$INSTALL_DIR" "--remove")
        if [[ -n "$APP_NAME" ]]; then
            remove_args+=("--app-name" "$APP_NAME")
        fi
        python3 "$INSTALL_DIR/scripts/add_to_steam.py" "${remove_args[@]}" || \
            warn "Steam shortcut removal reported a warning; continuing uninstall."
    else
        warn "Could not run add_to_steam.py --remove (script or python3 missing)."
    fi

    if [[ -f "$DESKTOP_FILE" ]]; then
        rm -f "$DESKTOP_FILE"
        ok "Removed desktop entry: $DESKTOP_FILE"
    fi
    if [[ -f "$DESKTOP_SHORTCUT" ]]; then
        rm -f "$DESKTOP_SHORTCUT"
        ok "Removed desktop shortcut: $DESKTOP_SHORTCUT"
    fi
    if command -v update-desktop-database >/dev/null 2>&1; then
        update-desktop-database "$HOME/.local/share/applications" >/dev/null 2>&1 || true
    fi

    if [[ -d "$INSTALL_DIR" ]]; then
        rm -rf "$INSTALL_DIR"
        ok "Removed installation directory: $INSTALL_DIR"
    else
        info "Installation directory not found (already removed)."
    fi

    restart_steam_after_shortcut_edit
    ok "XcitedStream uninstall complete."
}

write_launcher_wrapper() {
    local target="$1/XcitedStream.sh"
    cat > "$target" <<'EOF'
#!/usr/bin/env bash
# XcitedStream SteamOS / Linux Launcher Wrapper
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Prepend bundled non-system runtime libraries while keeping native SteamOS Mesa/VA-API/PipeWire drivers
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

exec "$SCRIPT_DIR/XcitedStream" "$@"
EOF
    chmod +x "$target"
}

write_desktop_entry() {
    local icon_path="$INSTALL_DIR/resources/steamgrid/icon.png"
    if [[ ! -f "$icon_path" && -f "$INSTALL_DIR/resources/xcitedstream_icon.png" ]]; then
        icon_path="$INSTALL_DIR/resources/xcitedstream_icon.png"
    fi

    mkdir -p "$(dirname "$DESKTOP_FILE")"
    cat > "$DESKTOP_FILE" <<EOF
[Desktop Entry]
Type=Application
Name=XcitedStream
GenericName=Xbox Remote Play Client
Comment=Low-latency native Xbox Remote Play streaming client
Exec="$INSTALL_DIR/XcitedStream.sh"
Path=$INSTALL_DIR
Icon=$icon_path
Terminal=false
Categories=Game;Network;
Keywords=Xbox;RemotePlay;Streaming;
StartupNotify=true
EOF
    chmod +x "$DESKTOP_FILE"
    ok "Created Desktop Mode app entry: $DESKTOP_FILE"

    if [[ -d "$HOME/Desktop" ]]; then
        cp -f "$DESKTOP_FILE" "$DESKTOP_SHORTCUT"
        chmod +x "$DESKTOP_SHORTCUT"
        ok "Created Desktop shortcut: $DESKTOP_SHORTCUT"
    fi

    if command -v update-desktop-database >/dev/null 2>&1; then
        update-desktop-database "$HOME/.local/share/applications" >/dev/null 2>&1 || true
    fi
}

if [[ "$MODE" == "uninstall" ]]; then
    do_uninstall
    exit 0
fi

banner

if [[ "$LINUX_ARCH" != "x86_64" && "$LINUX_ARCH" != "aarch64" ]]; then
    warn "Detected architecture '$RAW_ARCH'; XcitedStream SteamOS release packages target x86_64 and aarch64."
fi
info "Detected SteamOS / Linux architecture: ${LINUX_ARCH} (asset: ${ASSET_NAME})"

TMP_DIR="$(mktemp -d -t xcitedstream-install.XXXXXX)"
trap 'rm -rf "$TMP_DIR"' EXIT

STAGE_DIR="$TMP_DIR/stage"
mkdir -p "$STAGE_DIR"

if [[ -n "$LOCAL_SOURCE" ]]; then
    if [[ -d "$LOCAL_SOURCE" ]]; then
        info "Installing from local directory: $LOCAL_SOURCE"
        cp -a "$LOCAL_SOURCE/." "$STAGE_DIR/"
    elif [[ -f "$LOCAL_SOURCE" ]]; then
        info "Extracting local archive: $LOCAL_SOURCE"
        tar -xzf "$LOCAL_SOURCE" -C "$STAGE_DIR"
    else
        err "Local source not found: $LOCAL_SOURCE"
        exit 1
    fi
else
    if ! command -v curl >/dev/null 2>&1; then
        err "curl is required to download XcitedStream from GitHub Releases."
        exit 1
    fi
    ARCHIVE_PATH="$TMP_DIR/$ASSET_NAME"
    if [[ "$VERSION" == "latest" ]]; then
        DOWNLOAD_URL="https://github.com/${REPO}/releases/latest/download/${ASSET_NAME}"
    else
        DOWNLOAD_URL="https://github.com/${REPO}/releases/download/${VERSION}/${ASSET_NAME}"
    fi
    info "Downloading $ASSET_NAME from github.com/${REPO} (${VERSION})..."
    if ! curl -fSL --retry 3 --retry-delay 2 --progress-bar "$DOWNLOAD_URL" -o "$ARCHIVE_PATH"; then
        err "Download failed from: $DOWNLOAD_URL"
        err "Verify the repository (--repo <owner/repo>) and that a release with $ASSET_NAME exists."
        exit 1
    fi
    ok "Download complete."
    info "Extracting archive..."
    tar -xzf "$ARCHIVE_PATH" -C "$STAGE_DIR"
fi

# Handle tarballs that wrap files inside a single top-level directory
if [[ ! -f "$STAGE_DIR/XcitedStream" ]]; then
    NESTED_BIN="$(find "$STAGE_DIR" -maxdepth 2 -type f -name 'XcitedStream' | head -n 1 || true)"
    if [[ -n "$NESTED_BIN" ]]; then
        STAGE_DIR="$(dirname "$NESTED_BIN")"
    fi
fi

if [[ ! -f "$STAGE_DIR/XcitedStream" ]]; then
    err "XcitedStream executable not found in extracted package!"
    exit 1
fi

# Preserve user data/config on update
USER_DATA_BACKUP="$TMP_DIR/user_data_backup"
if [[ -d "$INSTALL_DIR/data" ]]; then
    info "Preserving existing user data directory..."
    mkdir -p "$USER_DATA_BACKUP"
    cp -a "$INSTALL_DIR/data" "$USER_DATA_BACKUP/"
fi

info "Installing files to: $INSTALL_DIR"
mkdir -p "$INSTALL_DIR"
# Clean old binaries/libs on update while keeping unknown user files safe
rm -rf "$INSTALL_DIR/lib" "$INSTALL_DIR/resources" "$INSTALL_DIR/scripts"
cp -a "$STAGE_DIR/." "$INSTALL_DIR/"

if [[ -d "$USER_DATA_BACKUP/data" ]]; then
    cp -a "$USER_DATA_BACKUP/data" "$INSTALL_DIR/"
fi

chmod +x "$INSTALL_DIR/XcitedStream"
if [[ -f "$INSTALL_DIR/XcitedStream.sh" ]]; then
    chmod +x "$INSTALL_DIR/XcitedStream.sh"
else
    write_launcher_wrapper "$INSTALL_DIR"
fi
if [[ -f "$INSTALL_DIR/scripts/add_to_steam.py" ]]; then
    chmod +x "$INSTALL_DIR/scripts/add_to_steam.py"
fi
ok "Installed XcitedStream to $INSTALL_DIR"

# Create Desktop Mode menu entry & desktop shortcut
write_desktop_entry

# Register in Steam Library with custom Steam Deck Grid artwork
# Always stop Steam BEFORE modifying shortcuts.vdf so Steam cannot overwrite it on shutdown.
if [[ -f "$INSTALL_DIR/scripts/add_to_steam.py" ]] && command -v python3 >/dev/null 2>&1; then
    stop_steam_before_shortcut_edit
    info "Registering XcitedStream in Steam Library & installing Steam Deck Grid artwork..."
    ADD_ARGS=("--install-dir" "$INSTALL_DIR" "--grid-dir" "$INSTALL_DIR/resources/steamgrid")
    if [[ -n "$APP_NAME" ]]; then
        ADD_ARGS+=("--app-name" "$APP_NAME")
    fi
    if python3 "$INSTALL_DIR/scripts/add_to_steam.py" "${ADD_ARGS[@]}"; then
        ok "Added XcitedStream to Steam Library with custom artwork!"
    else
        warn "Could not auto-register with Steam (is Steam installed and logged in?)."
        warn "You can re-run registration anytime via:"
        warn "  python3 \"$INSTALL_DIR/scripts/add_to_steam.py\" --install-dir \"$INSTALL_DIR\""
    fi
    restart_steam_after_shortcut_edit
else
    warn "python3 or add_to_steam.py not available; skipped automatic Steam Library registration."
fi

printf "\n${C_GREEN}${C_BOLD}XcitedStream is ready!${C_RESET}\n"
printf "  • Launch from ${C_BOLD}Steam Game Mode${C_RESET} -> Library -> Non-Steam -> ${C_GREEN}XcitedStream${C_RESET}\n"
printf "  • Or run directly: ${C_CYAN}%s/XcitedStream.sh${C_RESET}\n" "$INSTALL_DIR"
printf "  • To uninstall later: ${C_DIM}%s/scripts/install-steamos.sh --uninstall${C_RESET}\n\n" "$INSTALL_DIR"
