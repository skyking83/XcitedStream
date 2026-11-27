# XcitedStream

A fast, portable, native C++20 **Xbox Remote Play** client for **Windows**, **macOS (Apple Silicon & Intel)**, **Linux**, and **Steam Deck (SteamOS)** — zero WebView2, zero Electron, hardware-accelerated video, and full Auto-Tuning.

## Highlights

- **Direct Native Performance**:
  - **Windows x64**: Direct3D 11 Flip Model (`ALLOW_TEARING` / VRR, max 1-frame queue), zero-copy Media Foundation D3D11VA/NVDEC, NVIDIA RTX VSR + AMD FidelityFX CAS / Lanczos3 HLSL shaders, low-latency WASAPI (`IAudioClient3`), XInput + GameInput impulse triggers, standalone `/MT` portable `.exe`.
  - **macOS (Apple Silicon `arm64` & Intel `x86_64`)**: Native SDL2 + OpenGL 3.3 Core, **Apple VideoToolbox** hardware H.264 decode, GPU BT.709 NV12→RGB + AMD FidelityFX CAS / Lanczos3 GLSL shaders, CoreAudio/SDL2 low-latency Opus audio, self-contained `.app` / `.dmg` with automatic in-place updates.
  - **Linux Desktop & Steam Deck / SteamOS (`x86_64`)**: Native SDL2 + OpenGL 3.3 Core, **VA-API** hardware H.264 decode, GPU BT.709 NV12→RGB + AMD FidelityFX CAS / Lanczos3 GLSL shaders, PipeWire/SDL2 low-latency Opus audio, native SDL2 GameController + Steam Deck chords — released as both a universal single-file **`.AppImage`** and a portable SteamOS **`.tar.gz`** (zero `sudo` required).
- **Moonlight-Grade WebRTC Tuning**:
  - Custom `XboxRtcpSession`: accurate RFC 3550 Receiver Reports, active **RTCP REMB** high-bitrate feedback (up to 40–50 Mbps on LAN), **RFC 4585 Generic NACK** 1–2 ms LAN packet loss recovery, and **unordered low-latency SCTP input** (`zero head-of-line blocking`).
- **Built-In Host + Client + Network Auto-Tune Suite**:
  - Live hardware & network probes automatically detect **Steam Deck OLED (90 Hz)** vs **LCD (60 Hz)**, **Handheld (1280×800)** vs **Docked External Monitor**, **Wired Ethernet** vs **Wi-Fi**, **VA-API / NVDEC**, **VRR**, and Xbox GSSV RTT/jitter — configuring optimal settings in one click.
- **Game Mode First Experience**:
  - Full Gamepad UI navigation (`D-pad` / stick / `A` / `B`), **scannable QR code on the Sign-In screen** for 5-second phone auth, animated `F8` / `View+Menu` glass overlay, and `F9` / `View+RB` Perf Pill HUD with live bitrate sparkline.
- **Automatic GitHub Self-Updates (Windows & Steam Deck)**:
  - Every push to `main` builds, tests, and publishes a rolling `latest` GitHub Release with `update-manifest.json` and SHA-256 checksums.
  - Both Windows and SteamOS clients check automatically on launch & every 15 minutes when idle, verify SHA-256 via MbedTLS, atomically replace the binary (preserving `data/` and `captures/`), and relaunch seamlessly (using in-place `execv` on Steam Deck Game Mode so Gamescope never drops you back to the Library). Never interrupts an active stream.

---

## Steam Deck (SteamOS) 1-Command Install

Open **Konsole** in Steam Deck Desktop Mode (or SSH into your Deck) and run:

```bash
curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install-steamos.sh | bash
```

*(If the repository is **private**, pass a GitHub fine-grained Personal Access Token with `Contents: Read`):*

```bash
GITHUB_TOKEN=ghp_YOUR_TOKEN bash -c 'curl -fsSL -H "Authorization: Bearer $GITHUB_TOKEN" https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install-steamos.sh | bash'
```

*(Or, if you copied `XcitedStream-linux-x86_64.tar.gz` over LAN to your Deck, run:)*

```bash
bash install-steamos.sh --local ./XcitedStream-linux-x86_64.tar.gz
```

What the installer automatically does (no `sudo` required):
1. Installs the self-contained bundle to `~/Applications/XcitedStream/`
2. Adds **XcitedStream** as a **Non-Steam Game** in your Steam Library (`shortcuts.vdf`, with `.bak` backup)
3. Installs custom Steam Grid artwork (Vertical Capsule, Wide Header, Hero Banner, Logo, and App Icon)
4. Creates a Desktop Mode launcher and restarts Steam so it appears immediately in **Game Mode**

Update or uninstall anytime using the same script:
```bash
bash ~/Applications/XcitedStream/scripts/install-steamos.sh --update
bash ~/Applications/XcitedStream/scripts/install-steamos.sh --uninstall
```

---

## Controls & Shortcuts

| Action | Steam Deck Chord (Game Mode) | Windows / Keyboard |
|---|---|---|
| Toggle Overlay Drawer | `View + Menu` | `F8` / `Ctrl+Shift+O` (`Esc` to close) |
| Xbox Guide Button | `View + LB` | `Home` |
| Toggle Performance HUD | `View + RB` | `F9` |
| Take PNG Screenshot | `View + Y` | `F12` |
| Request Keyframe (IDR) | `View + X` | Overlay button |
| Record MP4 Clip | — | `F10` (Windows) |
| Toggle Fullscreen | Auto in Game Mode | `F11` |
| Mute Microphone | Overlay drawer | `F7` |
| Disconnect | Overlay drawer | `F6` |

---

## Publishing Releases via GitHub Actions

Push this repo to GitHub and tag a release (e.g. `v1.0.0`):

```bash
git remote add origin https://github.com/skyking83/XcitedStream.git
git push -u origin main
git tag v1.0.0
git push origin v1.0.0
```

[release.yml](.github/workflows/release.yml) automatically builds and tests **Windows x64 (`windows-2022`)**, **macOS Apple Silicon (`macos-15`)**, **macOS Intel (`macos-15-intel`)**, and **Linux / SteamOS (`ubuntu-22.04`, glibc 2.35)** on every push to `main` and `v*` tag, publishing `.exe`, `.dmg`, `.tar.gz`, `.AppImage`, `SHA256SUMS.txt`, and `update-manifest.json` directly to GitHub Releases.
