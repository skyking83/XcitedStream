#!/usr/bin/env python3
"""
XcitedStream PS Vita 1-Command Wireless Installer (Zero external dependencies)

Usage:
  python3 push-to-vita.py 192.168.1.42
  python3 push-to-vita.py 192.168.1.42 --port 1337
  python3 push-to-vita.py 192.168.1.42 --vpk ./build/XcitedStream-vita.vpk

Instructions:
  1. Open VitaShell on your PS Vita and press SELECT to start the FTP server.
  2. Run this script with the IP address shown on your PS Vita screen.
  3. On your PS Vita, navigate to ux0:/ and press X on XcitedStream-vita.vpk to install!
"""

import argparse
import ftplib
import os
import sys
import tempfile
import urllib.request

DEFAULT_VPK_URL = (
    "https://github.com/skyking83/XcitedStream/releases/download/vita-latest/XcitedStream-vita.vpk"
)
REMOTE_FILENAME = "XcitedStream-vita.vpk"


def download_vpk(url: str, dest_path: str) -> None:
    print(f"Downloading latest PS Vita VPK from:\n  {url}")
    req = urllib.request.Request(url, headers={"User-Agent": "XcitedStream-Vita-Pusher/1.0"})
    with urllib.request.urlopen(req, timeout=60) as resp:
        total = int(resp.headers.get("Content-Length", "0") or "0")
        downloaded = 0
        with open(dest_path, "wb") as out:
            while True:
                chunk = resp.read(65536)
                if not chunk:
                    break
                out.write(chunk)
                downloaded += len(chunk)
                if total > 0:
                    pct = (downloaded * 100.0) / total
                    sys.stdout.write(f"\r  Downloaded: {downloaded / (1024*1024):.2f} / {total / (1024*1024):.2f} MB ({pct:5.1f}%)")
                else:
                    sys.stdout.write(f"\r  Downloaded: {downloaded / (1024*1024):.2f} MB")
                sys.stdout.flush()
    print("\nDownload complete!")


def upload_to_vita(ip: str, port: int, vpk_path: str) -> None:
    size = os.path.getsize(vpk_path)
    print(f"\nConnecting to VitaShell FTP at ftp://{ip}:{port} ...")
    ftp = ftplib.FTP()
    ftp.connect(ip, port, timeout=15)
    ftp.login()  # VitaShell uses anonymous FTP

    try:
        ftp.cwd("/ux0:")
    except Exception:
        try:
            ftp.cwd("ux0:")
        except Exception:
            pass

    sent = 0

    def on_block(buf: bytes) -> None:
        nonlocal sent
        sent += len(buf)
        pct = (sent * 100.0) / max(size, 1)
        sys.stdout.write(f"\r  Uploading to ux0:/{REMOTE_FILENAME}: {sent / (1024*1024):.2f} / {size / (1024*1024):.2f} MB ({pct:5.1f}%)")
        sys.stdout.flush()

    with open(vpk_path, "rb") as fp:
        ftp.storbinary(f"STOR {REMOTE_FILENAME}", fp, blocksize=32768, callback=on_block)

    ftp.quit()
    print(f"\n\nSuccess! {REMOTE_FILENAME} is now on your PS Vita at ux0:/{REMOTE_FILENAME}.")
    print("Next step on PS Vita:")
    print("  1. Press CIRCLE in VitaShell to close the FTP popup.")
    print(f"  2. Open ux0:/ and press X on {REMOTE_FILENAME} to install!")
    print("  3. Launch the XcitedStream bubble from your LiveArea!")


def main() -> int:
    parser = argparse.ArgumentParser(description="Push XcitedStream-vita.vpk wirelessly to a PS Vita via VitaShell FTP.")
    parser.add_argument("ip", help="PS Vita IP address shown by VitaShell FTP (e.g. 192.168.1.42)")
    parser.add_argument("--port", type=int, default=1337, help="VitaShell FTP port (default: 1337)")
    parser.add_argument("--vpk", help="Optional local path to XcitedStream-vita.vpk (skips GitHub download)")
    parser.add_argument("--url", default=DEFAULT_VPK_URL, help="Override VPK download URL")
    args = parser.parse_args()

    tmp_file = None
    try:
        if args.vpk:
            vpk_path = args.vpk
            if not os.path.isfile(vpk_path):
                print(f"Error: VPK file not found: {vpk_path}", file=sys.stderr)
                return 1
        else:
            fd, tmp_file = tempfile.mkstemp(prefix="XcitedStream-vita-", suffix=".vpk")
            os.close(fd)
            download_vpk(args.url, tmp_file)
            vpk_path = tmp_file

        upload_to_vita(args.ip, args.port, vpk_path)
        return 0
    except Exception as exc:
        print(f"\nFailed: {exc}", file=sys.stderr)
        print("Check that VitaShell is open on your PS Vita and SELECT (FTP mode) is active.", file=sys.stderr)
        return 1
    finally:
        if tmp_file and os.path.exists(tmp_file):
            try:
                os.remove(tmp_file)
            except OSError:
                pass


if __name__ == "__main__":
    raise SystemExit(main())
