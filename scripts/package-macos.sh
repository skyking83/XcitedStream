#!/usr/bin/env bash
# Package XcitedStream macOS build into a self-contained, relocatable, ad-hoc signed
# XcitedStream.app bundle, plus both a .tar.gz (for auto-updates) and drag-and-drop .dmg!

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

BUILD_DIR="$PROJECT_ROOT/build-macos"
OUT_DIR="$PROJECT_ROOT/dist"
ARCH="$(uname -m)"
APP_VERSION="1.0.0"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir)
            BUILD_DIR="$2"; shift 2 ;;
        --out-dir)
            OUT_DIR="$2"; shift 2 ;;
        --arch)
            ARCH="$2"; shift 2 ;;
        --version)
            APP_VERSION="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $0 [--build-dir <dir>] [--out-dir <dir>] [--arch arm64|x86_64] [--version 1.0.0]"
            exit 0 ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1 ;;
    esac
done

BIN_PATH="$BUILD_DIR/XcitedStream"
if [[ ! -f "$BIN_PATH" ]]; then
    echo "[package-macos] ERROR: Binary not found at '$BIN_PATH'" >&2
    exit 1
fi

STAGE_DIR="$(mktemp -d -t xcitedstream-macpkg.XXXXXX)"
trap 'rm -rf "$STAGE_DIR"' EXIT

APP_DIR="$STAGE_DIR/XcitedStream.app"
CONTENTS="$APP_DIR/Contents"
MACOS_DIR="$CONTENTS/MacOS"
FRAMEWORKS_DIR="$CONTENTS/Frameworks"
RESOURCES_DIR="$CONTENTS/Resources"

mkdir -p "$MACOS_DIR" "$FRAMEWORKS_DIR" "$RESOURCES_DIR"

echo "[package-macos] Staging XcitedStream.app for macOS ($ARCH)..."
cp -f "$BIN_PATH" "$MACOS_DIR/XcitedStream"
chmod +x "$MACOS_DIR/XcitedStream"

# Generate native macOS .icns icon from resources/xcitedstream_icon.png
ICON_SRC="$PROJECT_ROOT/resources/xcitedstream_icon.png"
if [[ -f "$ICON_SRC" ]] && command -v sips >/dev/null 2>&1 && command -v iconutil >/dev/null 2>&1; then
    ICONSET="$STAGE_DIR/AppIcon.iconset"
    mkdir -p "$ICONSET"
    for sz in 16 32 128 256 512; do
        sips -z "$sz" "$sz" "$ICON_SRC" --out "$ICONSET/icon_${sz}x${sz}.png" >/dev/null 2>&1 || true
        sz2=$((sz * 2))
        sips -z "$sz2" "$sz2" "$ICON_SRC" --out "$ICONSET/icon_${sz}x${sz}@2x.png" >/dev/null 2>&1 || true
    done
    iconutil -c icns "$ICONSET" -o "$RESOURCES_DIR/AppIcon.icns" || true
fi

cat > "$CONTENTS/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleDisplayName</key>
    <string>XcitedStream</string>
    <key>CFBundleExecutable</key>
    <string>XcitedStream</string>
    <key>CFBundleIconFile</key>
    <string>AppIcon</string>
    <key>CFBundleIdentifier</key>
    <string>com.skyking83.xcitedstream</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>XcitedStream</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>${APP_VERSION}</string>
    <key>CFBundleVersion</key>
    <string>${APP_VERSION}</string>
    <key>LSMinimumSystemVersion</key>
    <string>13.0</string>
    <key>NSHighResolutionCapable</key>
    <true/>
    <key>NSMicrophoneUsageDescription</key>
    <string>XcitedStream uses your microphone for Xbox party and in-game voice chat.</string>
</dict>
</plist>
EOF

# Recursively bundle non-system dylibs (Homebrew SDL2, FFmpeg, etc.) and rewrite rpaths/install names
echo "[package-macos] Bundling non-system Homebrew dylibs into Contents/Frameworks/..."
python3 - "$MACOS_DIR/XcitedStream" "$FRAMEWORKS_DIR" <<'PYEOF'
import os
import shutil
import subprocess
import sys

exe_path = sys.argv[1]
frameworks_dir = sys.argv[2]

def otool_deps(binary):
    out = subprocess.check_output(["otool", "-L", binary], text=True)
    deps = []
    for line in out.splitlines()[1:]:
        line = line.strip()
        if not line:
            continue
        dep = line.split(" (", 1)[0].strip()
        if dep.startswith("/System/") or dep.startswith("/usr/lib/"):
            continue
        deps.append(dep)
    return deps

def otool_rpaths(binary):
    out = subprocess.check_output(["otool", "-l", binary], text=True)
    rpaths = []
    lines = out.splitlines()
    for i, line in enumerate(lines):
        if "cmd LC_RPATH" in line:
            for j in range(i + 1, min(i + 5, len(lines))):
                if "path " in lines[j]:
                    rp = lines[j].strip().split("path ", 1)[1].split(" (offset", 1)[0].strip()
                    rpaths.append(rp)
                    break
    return rpaths

def resolve_dep(dep, parent_bin):
    if dep.startswith("@executable_path/"):
        cand = os.path.join(os.path.dirname(exe_path), dep[len("@executable_path/"):])
        if os.path.exists(cand):
            return os.path.realpath(cand)
    elif dep.startswith("@loader_path/"):
        cand = os.path.join(os.path.dirname(parent_bin), dep[len("@loader_path/"):])
        if os.path.exists(cand):
            return os.path.realpath(cand)
    elif dep.startswith("@rpath/"):
        rel = dep[len("@rpath/"):]
        search_dirs = []
        for rp in otool_rpaths(parent_bin) + otool_rpaths(exe_path):
            rp = rp.replace("@loader_path", os.path.dirname(parent_bin))
            rp = rp.replace("@executable_path", os.path.dirname(exe_path))
            search_dirs.append(rp)
        search_dirs.extend(["/opt/homebrew/lib", "/usr/local/lib"])
        for d in search_dirs:
            cand = os.path.join(d, rel)
            if os.path.exists(cand):
                return os.path.realpath(cand)
    elif os.path.exists(dep):
        return os.path.realpath(dep)
    return None

# Map: real_source_path -> bundled_basename
bundled = {}
# Map: original_source_path -> bundled_path (for scanning transitive deps with original loader_path)
queue = [(exe_path, exe_path)]
seen_targets = {exe_path}

while queue:
    target_bin, orig_path = queue.pop(0)
    deps = otool_deps(target_bin)
    for dep in deps:
        if target_bin != exe_path and dep == f"@rpath/{os.path.basename(target_bin)}":
            continue
        if dep.startswith("@executable_path/../Frameworks/") or dep.startswith("@loader_path/"):
            if os.path.dirname(target_bin) == frameworks_dir and dep.startswith("@loader_path/"):
                continue
        real_src = resolve_dep(dep, orig_path)
        if not real_src or real_src.startswith("/System/") or real_src.startswith("/usr/lib/"):
            continue
        if real_src == os.path.realpath(orig_path):
            continue
        base = os.path.basename(dep)
        if not base.endswith(".dylib"):
            base = os.path.basename(real_src)
        dest = os.path.join(frameworks_dir, base)
        if base not in bundled:
            shutil.copy2(real_src, dest)
            os.chmod(dest, 0o755)
            subprocess.check_call(["install_name_tool", "-id", f"@rpath/{base}", dest])
            bundled[base] = real_src
            if dest not in seen_targets:
                seen_targets.add(dest)
                queue.append((dest, real_src))
        new_ref = f"@executable_path/../Frameworks/{base}" if target_bin == exe_path else f"@loader_path/{base}"
        if dep != new_ref:
            subprocess.check_call(["install_name_tool", "-change", dep, new_ref, target_bin])

# Ensure executable has @executable_path/../Frameworks in LC_RPATH
if "@executable_path/../Frameworks" not in otool_rpaths(exe_path):
    subprocess.check_call(["install_name_tool", "-add_rpath", "@executable_path/../Frameworks", exe_path])

print(f"[package-macos] Bundled {len(bundled)} dylibs into Contents/Frameworks/")
PYEOF

# Ad-hoc code sign every dylib and the .app bundle (required on Apple Silicon)
echo "[package-macos] Ad-hoc signing XcitedStream.app..."
for lib in "$FRAMEWORKS_DIR"/*.dylib; do
    [[ -f "$lib" ]] && codesign --force --sign - "$lib"
done
codesign --force --deep --sign - "$APP_DIR"
codesign --verify --deep --strict "$APP_DIR"

mkdir -p "$OUT_DIR"
TAR_PATH="$OUT_DIR/XcitedStream-macos-${ARCH}.tar.gz"
DMG_PATH="$OUT_DIR/XcitedStream-macos-${ARCH}.dmg"

echo "[package-macos] Creating auto-update tarball: $TAR_PATH"
tar -C "$STAGE_DIR" -czf "$TAR_PATH" "XcitedStream.app"

echo "[package-macos] Creating drag-and-drop DMG: $DMG_PATH"
DMG_STAGE="$STAGE_DIR/dmg"
mkdir -p "$DMG_STAGE"
cp -R "$APP_DIR" "$DMG_STAGE/"
ln -s /Applications "$DMG_STAGE/Applications"
rm -f "$DMG_PATH"
hdiutil create -volname "XcitedStream" -srcfolder "$DMG_STAGE" -ov -format UDZO "$DMG_PATH" >/dev/null

ls -lh "$TAR_PATH" "$DMG_PATH"
shasum -a 256 "$TAR_PATH" "$DMG_PATH"
