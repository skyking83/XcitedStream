#!/usr/bin/env bash
# Package XcitedStream Linux (x86_64 / aarch64) portable tarball into a native .rpm package
# for Fedora, Nobara, openSUSE, RHEL/Rocky/Alma, and Fedora Atomic/Bazzite.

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
            echo "Usage: $0 [--arch x86_64|aarch64] [--tarball <path>] [--out-dir <dir>] [--out-name <file.rpm>] [--version <ver>]"
            exit 0 ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1 ;;
    esac
done

[[ -n "$TARBALL" ]]  || TARBALL="$PROJECT_ROOT/dist/XcitedStream-linux-${ARCH}.tar.gz"
[[ -n "$OUT_NAME" ]] || OUT_NAME="XcitedStream-linux-${ARCH}.rpm"
TARBALL_BASENAME="XcitedStream-linux-${ARCH}.tar.gz"

if [[ ! -f "$TARBALL" ]]; then
    echo "[package-rpm] ERROR: Linux tarball not found: $TARBALL" >&2
    exit 1
fi

if ! command -v rpmbuild >/dev/null 2>&1; then
    echo "[package-rpm] ERROR: 'rpmbuild' is required (install the 'rpm' package)." >&2
    exit 1
fi

WORK_DIR="$(mktemp -d -t xcitedstream-rpm.XXXXXX)"
trap 'rm -rf "$WORK_DIR"' EXIT

TOPDIR="$WORK_DIR/rpmbuild"
mkdir -p "$TOPDIR"/{BUILD,RPMS,SOURCES,SPECS,SRPMS}

cp -f "$TARBALL" "$TOPDIR/SOURCES/${TARBALL_BASENAME}"
ICON_SRC="$PROJECT_ROOT/resources/xcitedstream_icon.png"
if [[ -f "$ICON_SRC" ]]; then
    cp -f "$ICON_SRC" "$TOPDIR/SOURCES/xcitedstream.png"
fi

cat > "$TOPDIR/SPECS/xcitedstream.spec" <<EOF
%define debug_package %{nil}
%define _build_id_links none

Name:           xcitedstream
Version:        ${APP_VERSION}
Release:        1
Summary:        Low-latency native Xbox Remote Play client
License:        MIT
URL:            https://github.com/skyking83/XcitedStream
AutoReqProv:    no

%description
XcitedStream is a fast, native C++20 Xbox Remote Play client with hardware-accelerated
VA-API H.264 decoding, AMD FidelityFX CAS / Lanczos3 GPU shaders, low-latency PipeWire
audio, controller-first handheld navigation, and a built-in Auto-Tune suite.

%prep
%build

%install
mkdir -p %{buildroot}/opt/XcitedStream
mkdir -p %{buildroot}/usr/bin
mkdir -p %{buildroot}/usr/share/applications
mkdir -p %{buildroot}/usr/share/icons/hicolor/256x256/apps

tar -xzf %{_sourcedir}/${TARBALL_BASENAME} -C %{buildroot}/opt/XcitedStream
chmod +x %{buildroot}/opt/XcitedStream/XcitedStream %{buildroot}/opt/XcitedStream/XcitedStream.sh
ln -sf /opt/XcitedStream/XcitedStream.sh %{buildroot}/usr/bin/xcitedstream

if [ -f %{_sourcedir}/xcitedstream.png ]; then
    cp -f %{_sourcedir}/xcitedstream.png %{buildroot}/usr/share/icons/hicolor/256x256/apps/xcitedstream.png
fi

cat > %{buildroot}/usr/share/applications/xcitedstream.desktop <<'DESKTOP'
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
DESKTOP

%files
/opt/XcitedStream
/usr/bin/xcitedstream
/usr/share/applications/xcitedstream.desktop
/usr/share/icons/hicolor/256x256/apps/xcitedstream.png
EOF

echo "[package-rpm] Building RPM via rpmbuild..."
rpmbuild --define "_topdir $TOPDIR" -bb "$TOPDIR/SPECS/xcitedstream.spec"

BUILT_RPM="$(find "$TOPDIR/RPMS" -name '*.rpm' | head -n 1)"
if [[ -z "$BUILT_RPM" || ! -f "$BUILT_RPM" ]]; then
    echo "[package-rpm] ERROR: rpmbuild did not produce an .rpm file." >&2
    exit 1
fi

mkdir -p "$OUT_DIR"
OUT_PATH="$OUT_DIR/$OUT_NAME"
cp -f "$BUILT_RPM" "$OUT_PATH"

ls -lh "$OUT_PATH"
sha256sum "$OUT_PATH"
