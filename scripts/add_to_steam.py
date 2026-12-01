#!/usr/bin/env python3
"""
XcitedStream Steam Library Auto-Registration Tool.

Registers (or removes) XcitedStream as a Non-Steam game shortcut in Steam's
binary `shortcuts.vdf` across all discovered Steam user profiles, and installs
the 5 custom Steam Deck Game Mode grid artwork PNGs into `config/grid/`.

Pure Python 3 standard library only (zero external dependencies).
"""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import sys
import tempfile
import zlib
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


# Binary VDF type markers
VDF_TYPE_MAP = 0x00
VDF_TYPE_STRING = 0x01
VDF_TYPE_INT32 = 0x02
VDF_TYPE_FLOAT32 = 0x03
VDF_TYPE_POINTER = 0x04
VDF_TYPE_WSTRING = 0x05
VDF_TYPE_COLOR = 0x06
VDF_TYPE_UINT64 = 0x07
VDF_TYPE_END = 0x08

APP_NAME = "XcitedStream"
DEFAULT_TAG = "Xbox Remote Play"
BACKUP_SUFFIX = ".xcited.bak"


class VDFParseError(ValueError):
    """Raised when binary VDF data is malformed or truncated."""


def _read_cstring(data: bytes, pos: int) -> Tuple[str, int]:
    end = data.find(b"\x00", pos)
    if end == -1:
        raise VDFParseError(f"Unterminated C-string starting at offset {pos}")
    raw = data[pos:end]
    return raw.decode("utf-8", errors="replace"), end + 1


def _parse_map(data: bytes, pos: int) -> Tuple[Dict[str, Any], int]:
    result: Dict[str, Any] = {}
    length = len(data)
    while pos < length:
        marker = data[pos]
        pos += 1
        if marker == VDF_TYPE_END:
            return result, pos

        key, pos = _read_cstring(data, pos)
        if marker == VDF_TYPE_MAP:
            value, pos = _parse_map(data, pos)
            result[key] = value
        elif marker == VDF_TYPE_STRING:
            value, pos = _read_cstring(data, pos)
            result[key] = value
        elif marker == VDF_TYPE_INT32:
            if pos + 4 > length:
                raise VDFParseError(f"Truncated int32 for key '{key}' at offset {pos}")
            (value,) = struct.unpack_from("<i", data, pos)
            pos += 4
            result[key] = value
        elif marker == VDF_TYPE_FLOAT32:
            if pos + 4 > length:
                raise VDFParseError(f"Truncated float32 for key '{key}' at offset {pos}")
            (value,) = struct.unpack_from("<f", data, pos)
            pos += 4
            result[key] = value
        elif marker in (VDF_TYPE_POINTER, VDF_TYPE_COLOR):
            if pos + 4 > length:
                raise VDFParseError(f"Truncated 4-byte field for key '{key}' at offset {pos}")
            (value,) = struct.unpack_from("<i", data, pos)
            pos += 4
            result[key] = value
        elif marker == VDF_TYPE_UINT64:
            if pos + 8 > length:
                raise VDFParseError(f"Truncated uint64 for key '{key}' at offset {pos}")
            (value,) = struct.unpack_from("<Q", data, pos)
            pos += 8
            result[key] = value
        elif marker == VDF_TYPE_WSTRING:
            # UTF-16LE null-terminated string
            end = pos
            while end + 1 < length and data[end : end + 2] != b"\x00\x00":
                end += 2
            if end + 1 >= length:
                raise VDFParseError(f"Unterminated wstring for key '{key}' at offset {pos}")
            result[key] = data[pos:end].decode("utf-16-le", errors="replace")
            pos = end + 2
        else:
            raise VDFParseError(f"Unknown binary VDF type marker 0x{marker:02x} at offset {pos - 1}")

    return result, pos


def parse_binary_vdf(data: bytes) -> Dict[str, Any]:
    """Parse Steam binary VDF bytes into nested Python dicts."""
    if not data:
        return {"shortcuts": {}}
    parsed, _ = _parse_map(data, 0)
    return parsed


def _write_map(buf: bytearray, mapping: Dict[str, Any]) -> None:
    for key, value in mapping.items():
        key_bytes = str(key).encode("utf-8") + b"\x00"
        if isinstance(value, dict):
            buf.append(VDF_TYPE_MAP)
            buf.extend(key_bytes)
            _write_map(buf, value)
        elif isinstance(value, bool):
            buf.append(VDF_TYPE_INT32)
            buf.extend(key_bytes)
            buf.extend(struct.pack("<i", 1 if value else 0))
        elif isinstance(value, int):
            # Pack signed 32-bit int (or unsigned 32-bit bit-cast to signed int32)
            if -0x80000000 <= value <= 0x7FFFFFFF:
                buf.append(VDF_TYPE_INT32)
                buf.extend(key_bytes)
                buf.extend(struct.pack("<i", value))
            elif 0x80000000 <= value <= 0xFFFFFFFF:
                buf.append(VDF_TYPE_INT32)
                buf.extend(key_bytes)
                buf.extend(struct.pack("<I", value))
            else:
                buf.append(VDF_TYPE_UINT64)
                buf.extend(key_bytes)
                buf.extend(struct.pack("<Q", value & 0xFFFFFFFFFFFFFFFF))
        elif isinstance(value, float):
            buf.append(VDF_TYPE_FLOAT32)
            buf.extend(key_bytes)
            buf.extend(struct.pack("<f", value))
        else:
            buf.append(VDF_TYPE_STRING)
            buf.extend(key_bytes)
            buf.extend(str(value).encode("utf-8") + b"\x00")
    buf.append(VDF_TYPE_END)


def serialize_binary_vdf(root: Dict[str, Any]) -> bytes:
    """Serialize a nested Python dict into Steam binary VDF bytes."""
    buf = bytearray()
    _write_map(buf, root)
    return bytes(buf)


def compute_shortcut_appid(exe_quoted: str, app_name: str) -> Tuple[int, int]:
    """
    Compute Steam's non-Steam shortcut AppID.

    Steam calculates:
        crc = crc32((exe_quoted + app_name).encode('utf-8')) & 0xffffffff
        appid_u32 = crc | 0x80000000

    Returns:
        (appid_u32, appid_i32) where:
          - appid_u32 is the unsigned 32-bit ID used for grid filenames.
          - appid_i32 is the signed 32-bit int stored in shortcuts.vdf.
    """
    payload = (exe_quoted + app_name).encode("utf-8")
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    appid_u32 = crc | 0x80000000
    (appid_i32,) = struct.unpack("<i", struct.pack("<I", appid_u32))
    return appid_u32, appid_i32


def int32_to_u32(val: int) -> int:
    return val & 0xFFFFFFFF


def _get_ci(d: Dict[str, Any], key: str, default: Any = None) -> Any:
    """Case-insensitive dict lookup (Steam VDF keys occasionally vary in casing)."""
    if key in d:
        return d[key]
    low = key.lower()
    for k, v in d.items():
        if k.lower() == low:
            return v
    return default


def _get_shortcuts_map(vdf: Dict[str, Any]) -> Tuple[str, Dict[str, Any]]:
    for k, v in vdf.items():
        if k.lower() == "shortcuts" and isinstance(v, dict):
            return k, v
    vdf["shortcuts"] = {}
    return "shortcuts", vdf["shortcuts"]


def discover_steam_userdata_dirs(steam_root: Optional[Path] = None) -> List[Path]:
    """
    Discover all unique Steam user directories (`.../userdata/<uid>`).

    Checks ~/.local/share/Steam, ~/.local/share/steam, ~/.steam/steam,
    ~/.steam/root, and Flatpak Steam by default, or the provided --steam-root.
    Deduplicates symlinks via os.path.realpath.
    """
    candidate_userdata_roots: List[Path] = []
    if steam_root is not None:
        root = steam_root.expanduser()
        if (root / "userdata").is_dir():
            candidate_userdata_roots.append(root / "userdata")
        elif root.name == "userdata" and root.is_dir():
            candidate_userdata_roots.append(root)
        elif root.is_dir():
            # Allow passing a userdata dir or a steam root whose userdata dir will be checked
            candidate_userdata_roots.append(root / "userdata")
            candidate_userdata_roots.append(root)
    else:
        home = Path.home()
        candidate_userdata_roots.extend(
            [
                home / ".local" / "share" / "Steam" / "userdata",
                home / ".local" / "share" / "steam" / "userdata",
                home / ".steam" / "steam" / "userdata",
                home / ".steam" / "root" / "userdata",
                home / ".var" / "app" / "com.valvesoftware.Steam" / ".local" / "share" / "Steam" / "userdata",
            ]
        )

    seen_realpaths = set()
    user_dirs: List[Path] = []

    for ud_root in candidate_userdata_roots:
        if not ud_root.is_dir():
            continue
        try:
            entries = sorted(ud_root.iterdir(), key=lambda p: p.name)
        except OSError:
            continue
        for entry in entries:
            if not entry.is_dir():
                continue
            # Steam account IDs are positive decimal integers (skip "0" / "anonymous" / "ac")
            if not entry.name.isdigit() or entry.name == "0":
                continue
            real = os.path.realpath(str(entry))
            if real not in seen_realpaths:
                seen_realpaths.add(real)
                user_dirs.append(Path(real))

    return user_dirs


def build_shortcut_entry(
    install_dir: str,
    grid_dir: Optional[str],
    existing: Optional[Dict[str, Any]] = None,
    app_name: Optional[str] = None,
) -> Tuple[Dict[str, Any], int]:
    """Create or update the XcitedStream shortcut dictionary."""
    # Normalize trailing slashes while keeping POSIX separators clean
    clean_install = install_dir.rstrip("/\\")
    sep = "/" if "/" in clean_install or os.name != "nt" else "\\"
    exe_path = f"{clean_install}{sep}XcitedStream.sh"
    exe_quoted = f'"{exe_path}"'
    # Match native SteamOS/Linux shortcuts.vdf convention (trailing separator on StartDir)
    start_dir_quoted = f'"{clean_install}{sep}"'

    if grid_dir:
        clean_grid = grid_dir.rstrip("/\\")
        icon_path = f"{clean_grid}{sep}icon.png"
    else:
        icon_path = f"{clean_install}{sep}resources{sep}steamgrid{sep}icon.png"

    # Respect an explicit --app-name override; otherwise preserve any user rename
    # (e.g., "XcitedStream Deck") on updates to avoid breaking Remote Play disambiguation.
    if app_name is not None and app_name.strip():
        resolved_name = app_name.strip()
    elif existing is not None and str(_get_ci(existing, "AppName", "")).strip():
        resolved_name = str(_get_ci(existing, "AppName", "")).strip()
    else:
        resolved_name = APP_NAME

    appid_u32, appid_i32 = compute_shortcut_appid(exe_quoted, resolved_name)

    last_play_time = 0
    sortas = ""
    tags: Dict[str, Any] = {"0": DEFAULT_TAG}
    if existing is not None:
        prev_lpt = _get_ci(existing, "LastPlayTime", 0)
        if isinstance(prev_lpt, int):
            last_play_time = prev_lpt
        prev_sortas = _get_ci(existing, "sortas", "")
        if isinstance(prev_sortas, str):
            sortas = prev_sortas
        prev_tags = _get_ci(existing, "tags", None)
        if isinstance(prev_tags, dict) and prev_tags:
            tags = prev_tags
        # Preserve an existing Steam-assigned AppID if Exe and AppName haven't changed,
        # preventing duplicate/colliding shortcut IDs in Steam's local cache & Remote Play.
        prev_exe = str(_get_ci(existing, "Exe", "")).strip()
        prev_name = str(_get_ci(existing, "AppName", "")).strip()
        prev_id = _get_ci(existing, "appid", None)
        if (
            isinstance(prev_id, int)
            and prev_id != 0
            and prev_exe == exe_quoted
            and prev_name == resolved_name
        ):
            appid_i32 = prev_id
            appid_u32 = int32_to_u32(prev_id)

    entry: Dict[str, Any] = {
        "appid": appid_i32,
        "AppName": resolved_name,
        "Exe": exe_quoted,
        "StartDir": start_dir_quoted,
        "icon": icon_path,
        "ShortcutPath": "",
        "LaunchOptions": "--fullscreen",
        "IsHidden": 0,
        "AllowDesktopConfig": 1,
        "AllowOverlay": 1,
        "OpenVR": 0,
        "Devkit": 0,
        "DevkitGameID": "",
        "DevkitOverrideAppID": 0,
        "LastPlayTime": last_play_time,
        "FlatpakAppID": "",
        "sortas": sortas,
        "tags": tags,
    }
    return entry, appid_u32


def _is_xcitedstream_entry(
    entry: Any,
    target_appid_u32: Optional[int] = None,
    app_name: Optional[str] = None,
) -> bool:
    if not isinstance(entry, dict):
        return False
    name = str(_get_ci(entry, "AppName", "")).strip()
    if name.lower() == APP_NAME.lower():
        return True
    if app_name and name.lower() == app_name.strip().lower():
        return True
    exe = str(_get_ci(entry, "Exe", "")).strip().strip('"').replace("\\", "/")
    if exe.lower().endswith("/xcitedstream.sh") or exe.lower().endswith("/xcitedstream"):
        return True
    if target_appid_u32 is not None:
        raw_id = _get_ci(entry, "appid", None)
        if isinstance(raw_id, int) and int32_to_u32(raw_id) == target_appid_u32:
            return True
    return False


def grid_artwork_mapping(appid_u32: int) -> List[Tuple[str, str]]:
    """Return list of (source_filename, steam_grid_filename) pairs."""
    sid = str(appid_u32)
    return [
        ("capsule_600x900.png", f"{sid}p.png"),
        ("header_920x430.png", f"{sid}.png"),
        ("hero_1920x620.png", f"{sid}_hero.png"),
        ("logo.png", f"{sid}_logo.png"),
        ("icon.png", f"{sid}_icon.png"),
    ]


def _backup_file(path: Path) -> Optional[Path]:
    if not path.is_file():
        return None
    backup_path = path.with_name(path.name + BACKUP_SUFFIX)
    shutil.copy2(path, backup_path)
    return backup_path


def _atomic_write_bytes(path: Path, payload: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    existing_mode: Optional[int] = None
    if os.name != "nt" and path.is_file():
        try:
            existing_mode = path.stat().st_mode & 0o777
        except OSError:
            existing_mode = None
    fd, tmp_name = tempfile.mkstemp(prefix=".shortcuts_", suffix=".tmp", dir=str(path.parent))
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(payload)
            f.flush()
            os.fsync(f.fileno())
        if os.name != "nt":
            try:
                os.chmod(tmp_name, existing_mode if existing_mode is not None else 0o644)
            except OSError:
                pass
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def _remove_grid_files(grid_dest: Path, appid_u32: int) -> int:
    removed = 0
    for _, dest_name in grid_artwork_mapping(appid_u32):
        target = grid_dest / dest_name
        if target.is_file():
            target.unlink()
            removed += 1
    return removed


def register_for_user(
    user_dir: Path,
    install_dir: str,
    grid_src_dir: Optional[Path],
    app_name: Optional[str] = None,
) -> Tuple[int, str, int]:
    """
    Add or update XcitedStream in a single Steam user profile.

    Returns (appid_u32, action_taken, grid_files_copied).
    """
    config_dir = user_dir / "config"
    config_dir.mkdir(parents=True, exist_ok=True)
    vdf_path = config_dir / "shortcuts.vdf"
    grid_dest = config_dir / "grid"

    if vdf_path.is_file():
        raw = vdf_path.read_bytes()
        vdf = parse_binary_vdf(raw)
        _backup_file(vdf_path)
    else:
        vdf = {"shortcuts": {}}

    root_key, shortcuts = _get_shortcuts_map(vdf)

    # Sort existing numeric entries stably
    def _sort_key(item: Tuple[str, Any]) -> Tuple[int, str]:
        k = item[0]
        return (0, f"{int(k):010d}") if k.isdigit() else (1, k)

    ordered_entries: List[Dict[str, Any]] = [
        v for _, v in sorted(shortcuts.items(), key=_sort_key) if isinstance(v, dict)
    ]

    # Build target entry first to know target AppID
    provisional_entry, appid_u32 = build_shortcut_entry(
        install_dir,
        str(grid_src_dir) if grid_src_dir else None,
        app_name=app_name,
    )

    existing_idx: Optional[int] = None
    old_appids: List[int] = []
    for idx, entry in enumerate(ordered_entries):
        if _is_xcitedstream_entry(entry, appid_u32, app_name=app_name):
            if existing_idx is None:
                existing_idx = idx
            raw_id = _get_ci(entry, "appid", None)
            if isinstance(raw_id, int):
                old_appids.append(int32_to_u32(raw_id))

    if existing_idx is not None:
        updated_entry, appid_u32 = build_shortcut_entry(
            install_dir,
            str(grid_src_dir) if grid_src_dir else None,
            existing=ordered_entries[existing_idx],
            app_name=app_name,
        )
        # Keep only one XcitedStream entry (deduplicate if multiple somehow existed)
        new_entries: List[Dict[str, Any]] = []
        for idx, entry in enumerate(ordered_entries):
            if idx == existing_idx:
                new_entries.append(updated_entry)
            elif not _is_xcitedstream_entry(entry, appid_u32, app_name=app_name):
                new_entries.append(entry)
        ordered_entries = new_entries
        action = "updated"
    else:
        ordered_entries.append(provisional_entry)
        action = "added"

    # Re-index cleanly as "0", "1", ...
    vdf[root_key] = {str(i): entry for i, entry in enumerate(ordered_entries)}
    _atomic_write_bytes(vdf_path, serialize_binary_vdf(vdf))

    # Clean up stale grid files if AppID changed due to install path relocation or rename
    if grid_dest.is_dir():
        for old_id in old_appids:
            if old_id != appid_u32:
                _remove_grid_files(grid_dest, old_id)

    copied = 0
    if grid_src_dir is not None and grid_src_dir.is_dir():
        grid_dest.mkdir(parents=True, exist_ok=True)
        for src_name, dest_name in grid_artwork_mapping(appid_u32):
            src_file = grid_src_dir / src_name
            if src_file.is_file():
                shutil.copy2(src_file, grid_dest / dest_name)
                copied += 1

    return appid_u32, action, copied


def remove_for_user(
    user_dir: Path,
    install_dir: Optional[str],
    app_name: Optional[str] = None,
) -> Tuple[int, int]:
    """
    Remove XcitedStream shortcut and grid artwork from a single Steam user profile.

    Returns (shortcuts_removed, grid_files_removed).
    """
    config_dir = user_dir / "config"
    vdf_path = config_dir / "shortcuts.vdf"
    grid_dest = config_dir / "grid"

    appids_to_clean = set()
    if install_dir:
        _, computed_u32 = build_shortcut_entry(install_dir, None, app_name=app_name)
        appids_to_clean.add(computed_u32)

    removed_shortcuts = 0
    if vdf_path.is_file():
        vdf = parse_binary_vdf(vdf_path.read_bytes())
        root_key, shortcuts = _get_shortcuts_map(vdf)

        def _sort_key(item: Tuple[str, Any]) -> Tuple[int, str]:
            k = item[0]
            return (0, f"{int(k):010d}") if k.isdigit() else (1, k)

        kept: List[Dict[str, Any]] = []
        for _, entry in sorted(shortcuts.items(), key=_sort_key):
            if not isinstance(entry, dict):
                continue
            if _is_xcitedstream_entry(entry, app_name=app_name):
                removed_shortcuts += 1
                raw_id = _get_ci(entry, "appid", None)
                if isinstance(raw_id, int):
                    appids_to_clean.add(int32_to_u32(raw_id))
            else:
                kept.append(entry)

        if removed_shortcuts > 0:
            _backup_file(vdf_path)
            vdf[root_key] = {str(i): entry for i, entry in enumerate(kept)}
            _atomic_write_bytes(vdf_path, serialize_binary_vdf(vdf))

    removed_grid = 0
    if grid_dest.is_dir():
        for aid in appids_to_clean:
            removed_grid += _remove_grid_files(grid_dest, aid)

    return removed_shortcuts, removed_grid


def run_self_test() -> int:
    """Run automated binary VDF round-trip & Steam registration self-tests."""
    print("[self-test] Starting binary VDF & Steam shortcut registration self-test...")
    with tempfile.TemporaryDirectory(prefix="xcited_steam_test_") as tmp:
        tmp_path = Path(tmp)
        steam_root = tmp_path / "steam"
        user_dir = steam_root / "userdata" / "123456789"
        config_dir = user_dir / "config"
        config_dir.mkdir(parents=True, exist_ok=True)

        # Create dummy grid artwork source files
        grid_src = tmp_path / "grid_src"
        grid_src.mkdir(parents=True, exist_ok=True)
        for src_name, _ in grid_artwork_mapping(0):
            (grid_src / src_name).write_bytes(b"\x89PNG\r\n\x1a\n" + src_name.encode("utf-8"))

        install_dir = "/home/deck/Applications/XcitedStream"

        # 1. Verify exact CRC32 | 0x80000000 AppID calculation
        exe_quoted = f'"{install_dir}/XcitedStream.sh"'
        expected_crc = zlib.crc32((exe_quoted + APP_NAME).encode("utf-8")) & 0xFFFFFFFF
        expected_u32 = expected_crc | 0x80000000
        got_u32, got_i32 = compute_shortcut_appid(exe_quoted, APP_NAME)
        assert got_u32 == expected_u32, f"AppID u32 mismatch: {got_u32} != {expected_u32}"
        assert got_i32 < 0, f"Expected negative signed int32, got {got_i32}"
        assert int32_to_u32(got_i32) == expected_u32

        # 2. Seed an existing shortcuts.vdf and test binary VDF round-trip
        existing_vdf = {
            "shortcuts": {
                "0": {
                    "appid": -123456789,
                    "AppName": "Existing App",
                    "Exe": '"/usr/bin/existing"',
                    "StartDir": '"/usr/bin"',
                    "icon": "",
                    "ShortcutPath": "",
                    "LaunchOptions": "",
                    "IsHidden": 0,
                    "AllowDesktopConfig": 1,
                    "AllowOverlay": 1,
                    "OpenVR": 0,
                    "LastPlayTime": 1700000000,
                    "tags": {"0": "Favorites"},
                }
            }
        }
        raw_vdf = serialize_binary_vdf(existing_vdf)
        parsed_back = parse_binary_vdf(raw_vdf)
        assert parsed_back == existing_vdf, "Binary VDF round-trip structure mismatch!"
        assert serialize_binary_vdf(parsed_back) == raw_vdf, "Binary VDF round-trip bytes mismatch!"
        vdf_path = config_dir / "shortcuts.vdf"
        vdf_path.write_bytes(raw_vdf)

        # 3. Discover Steam user directory
        found_users = discover_steam_userdata_dirs(steam_root)
        assert len(found_users) == 1 and found_users[0].name == "123456789", f"Unexpected users: {found_users}"

        # 4. Register XcitedStream
        appid_u32, action, copied = register_for_user(found_users[0], install_dir, grid_src)
        assert appid_u32 == expected_u32
        assert action == "added"
        assert copied == 5, f"Expected 5 grid files copied, got {copied}"
        assert (config_dir / ("shortcuts.vdf" + BACKUP_SUFFIX)).is_file(), "Backup file missing!"

        after_add = parse_binary_vdf(vdf_path.read_bytes())
        assert len(after_add["shortcuts"]) == 2
        assert after_add["shortcuts"]["0"]["AppName"] == "Existing App"
        xs = after_add["shortcuts"]["1"]
        assert xs["AppName"] == APP_NAME
        assert xs["Exe"] == exe_quoted
        assert xs["StartDir"] == f'"{install_dir}/"'
        assert xs["LaunchOptions"] == "--fullscreen"
        assert xs["AllowDesktopConfig"] == 1
        assert xs["AllowOverlay"] == 1
        assert xs["IsHidden"] == 0
        assert xs["OpenVR"] == 0
        assert xs["sortas"] == ""
        assert xs["tags"] == {"0": DEFAULT_TAG}
        assert int32_to_u32(xs["appid"]) == expected_u32

        grid_dest = config_dir / "grid"
        for _, dest_name in grid_artwork_mapping(expected_u32):
            assert (grid_dest / dest_name).is_file(), f"Missing grid artwork: {dest_name}"

        # 5. Idempotent re-run (should update in place, no duplicate)
        appid_u32_2, action_2, copied_2 = register_for_user(found_users[0], install_dir, grid_src)
        assert appid_u32_2 == expected_u32
        assert action_2 == "updated"
        assert copied_2 == 5
        after_update = parse_binary_vdf(vdf_path.read_bytes())
        assert len(after_update["shortcuts"]) == 2, "Idempotency failed: duplicate entry created!"

        # 5b. Custom --app-name override & preservation on subsequent update (avoids Remote Play collisions)
        custom_name = "XcitedStream Deck"
        custom_u32, custom_action, custom_copied = register_for_user(
            found_users[0], install_dir, grid_src, app_name=custom_name
        )
        expected_custom_u32, _ = compute_shortcut_appid(exe_quoted, custom_name)
        assert custom_u32 == expected_custom_u32
        assert custom_action == "updated"
        assert custom_copied == 5
        after_rename = parse_binary_vdf(vdf_path.read_bytes())
        assert after_rename["shortcuts"]["1"]["AppName"] == custom_name
        # Old grid files should have been cleaned up and new ones installed
        for _, dest_name in grid_artwork_mapping(expected_u32):
            assert not (grid_dest / dest_name).exists(), f"Stale grid file remained: {dest_name}"
        for _, dest_name in grid_artwork_mapping(expected_custom_u32):
            assert (grid_dest / dest_name).is_file(), f"Missing renamed grid file: {dest_name}"
        # Updating without --app-name should preserve the custom name & AppID
        kept_u32, kept_action, _ = register_for_user(found_users[0], install_dir, grid_src)
        assert kept_u32 == expected_custom_u32
        assert kept_action == "updated"
        assert parse_binary_vdf(vdf_path.read_bytes())["shortcuts"]["1"]["AppName"] == custom_name

        # 5c. Deduplicate colliding duplicate shortcuts cleanly
        dup_vdf = parse_binary_vdf(vdf_path.read_bytes())
        dup_vdf["shortcuts"]["2"] = dict(dup_vdf["shortcuts"]["1"])
        dup_vdf["shortcuts"]["2"]["AppName"] = APP_NAME
        vdf_path.write_bytes(serialize_binary_vdf(dup_vdf))
        dedup_u32, dedup_action, _ = register_for_user(found_users[0], install_dir, grid_src)
        assert dedup_action == "updated"
        assert len(parse_binary_vdf(vdf_path.read_bytes())["shortcuts"]) == 2

        # 6. Remove XcitedStream & verify cleanup
        rem_sc, rem_grid = remove_for_user(found_users[0], install_dir)
        assert rem_sc == 1, f"Expected 1 shortcut removed, got {rem_sc}"
        assert rem_grid == 5, f"Expected 5 grid files removed, got {rem_grid}"
        after_remove = parse_binary_vdf(vdf_path.read_bytes())
        assert len(after_remove["shortcuts"]) == 1
        assert after_remove["shortcuts"]["0"]["AppName"] == "Existing App"
        for _, dest_name in grid_artwork_mapping(dedup_u32):
            assert not (grid_dest / dest_name).exists(), f"Grid file was not removed: {dest_name}"

        # 7. Fresh shortcuts.vdf creation when none exists
        vdf_path.unlink()
        appid_u32_3, action_3, copied_3 = register_for_user(found_users[0], install_dir, grid_src)
        assert appid_u32_3 == expected_u32
        assert action_3 == "added"
        assert copied_3 == 5
        fresh = parse_binary_vdf(vdf_path.read_bytes())
        assert list(fresh["shortcuts"].keys()) == ["0"]
        assert fresh["shortcuts"]["0"]["AppName"] == APP_NAME

    print(f"[self-test] ALL PASSED (computed AppID: {expected_u32} / signed {got_i32})")
    return 0


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Register or remove XcitedStream in Steam's shortcuts.vdf and copy Steam Grid artwork."
    )
    parser.add_argument(
        "--install-dir",
        default=str(Path.home() / "Applications" / "XcitedStream"),
        help="Path to the XcitedStream installation directory (default: ~/Applications/XcitedStream)",
    )
    parser.add_argument(
        "--grid-dir",
        default=None,
        help="Path to directory containing Steam Grid PNGs (default: <install-dir>/resources/steamgrid)",
    )
    parser.add_argument(
        "--steam-root",
        default=None,
        help="Override Steam root directory (useful for testing or custom Steam installs)",
    )
    parser.add_argument(
        "--app-name",
        default=None,
        help="Override the Steam Library shortcut name (default: preserve existing name or 'XcitedStream')",
    )
    parser.add_argument(
        "--remove",
        action="store_true",
        help="Remove XcitedStream shortcut and grid artwork from all discovered Steam profiles",
    )
    parser.add_argument(
        "--self-test",
        action="store_true",
        help="Run automated binary VDF and shortcut registration self-test in a temporary directory",
    )
    return parser.parse_args(argv)


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)

    if args.self_test:
        return run_self_test()

    steam_root = Path(args.steam_root) if args.steam_root else None
    user_dirs = discover_steam_userdata_dirs(steam_root)
    if not user_dirs:
        print(
            "[XcitedStream] No Steam user profiles found. "
            "Launch Steam at least once or pass --steam-root <path>.",
            file=sys.stderr,
        )
        return 1

    install_dir = os.path.expanduser(args.install_dir)
    if args.remove:
        total_sc = 0
        total_grid = 0
        for udir in user_dirs:
            sc, gr = remove_for_user(udir, install_dir, app_name=args.app_name)
            total_sc += sc
            total_grid += gr
            print(
                f"[XcitedStream] Profile {udir.name}: removed {sc} shortcut(s) and {gr} grid artwork file(s)."
            )
        if total_sc == 0 and total_grid == 0:
            print("[XcitedStream] No existing XcitedStream Steam shortcut found to remove.")
        return 0

    grid_src = (
        Path(os.path.expanduser(args.grid_dir))
        if args.grid_dir
        else Path(install_dir) / "resources" / "steamgrid"
    )
    if not grid_src.is_dir():
        print(
            f"[XcitedStream] Warning: Steam Grid directory not found at '{grid_src}'; "
            "registering shortcut without grid artwork.",
            file=sys.stderr,
        )
        grid_src_opt: Optional[Path] = None
    else:
        grid_src_opt = grid_src

    for udir in user_dirs:
        appid_u32, action, copied = register_for_user(
            udir, install_dir, grid_src_opt, app_name=args.app_name
        )
        print(
            f"[XcitedStream] Profile {udir.name}: {action} Non-Steam shortcut "
            f"(AppID={appid_u32}), installed {copied}/5 grid artwork files."
        )

    return 0


if __name__ == "__main__":
    sys.exit(main())
