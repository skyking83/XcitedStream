<p align="center">
  <img src="resources/xcitedstream_icon.png" width="128" height="128" alt="XcitedStream Icon" />
</p>

<h1 align="center">XcitedStream</h1>

<p align="center">
  <strong>Fast, native Xbox Remote Play for Windows, macOS, Steam Deck, Steam Frame, Bazzite, and Linux</strong><br/>
  Zero Electron · Hardware Video Decode · Low-Latency WebRTC · Controller-First UI · Built-In Auto-Tune
</p>

---

## Quick 1-Line Install (Auto-Detects OS & Architecture)

No `sudo` or Administrator privileges required. Each installer automatically detects your operating system, CPU architecture (`arm64` / `x86_64`), and Linux environment:

### macOS (Apple Silicon & Intel), Steam Deck, Steam Frame, Bazzite & Linux
```bash
curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.sh | bash
```

### Windows 10 / 11 (PowerShell)
```powershell
irm https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.ps1 | iex
```

<details>
<summary><strong>What the universal installer automatically picks for your system (and optional flags)</strong></summary>

- **macOS (Apple Silicon `arm64` or Intel `x86_64`):** Downloads the matching native `.app`, installs it into `/Applications/XcitedStream.app`, and clears quarantine automatically.
- **Steam Deck (SteamOS `x86_64`), Steam Frame (SteamOS `aarch64`) & Bazzite-Deck / Game Mode:** Installs the native portable bundle to `~/Applications/XcitedStream`, adds **XcitedStream** to your Steam Library with 5 custom Game Mode artworks, restarts Steam, and enables automatic in-place updates.
- **Bazzite Desktop / Fedora Atomic (Immutable Linux):** Installs the zero-root single-file **Flatpak** (`io.github.skyking83.XcitedStream`) natively.
- **Ubuntu, Debian, Fedora, Arch, Mint, Pop!_OS, openSUSE, etc.:** Installs the universal **AppImage** to `~/Applications/` with an Application Menu shortcut and automatic in-place updates.
- **Windows 10/11 (x64):** Downloads `XcitedStream-windows-x64.exe`, verifies SHA-256, installs to `%LOCALAPPDATA%\XcitedStream`, and creates Start Menu + Desktop shortcuts with built-in auto-updates.

Optional Linux installer overrides:
```bash
# Force Steam Library + Game Mode artwork on any Linux distro:
curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.sh | bash -s -- --steam

# Force Flatpak, AppImage, .deb, .rpm, or Uninstall:
curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.sh | bash -s -- --flatpak
curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.sh | bash -s -- --appimage
curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.sh | bash -s -- --deb
curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.sh | bash -s -- --rpm
curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.sh | bash -s -- --uninstall
```

</details>

---

## Key Features

- **Hardware-Accelerated Video & Sharp GPU Upscaling**
  - **Windows x64:** Direct3D 11 Flip Model (`ALLOW_TEARING` / VRR), zero-copy Media Foundation D3D11VA/NVDEC, NVIDIA RTX Video Super Resolution (VSR), AMD FidelityFX CAS, and Lanczos3 HLSL shaders.
  - **Linux, SteamOS & Bazzite (`x86_64` & `aarch64`):** Native OpenGL 3.3 Core (including Mesa Turnip/Zink on Steam Frame), AMD/Intel **VA-API** & Qualcomm/ARM64 **V4L2 M2M** (`h264_v4l2m2m`) hardware H.264 decoding, GPU BT.709 NV12→RGB, AMD FidelityFX CAS, and Lanczos3 GLSL shaders.
  - **macOS (Apple Silicon & Intel):** Native OpenGL 3.3 Core, **Apple VideoToolbox** hardware H.264 decoding, and GPU CAS/Lanczos3 shaders.
- **Ultra-Low-Latency Streaming Engine**
  - High-bitrate **RTCP REMB** ceiling (up to 40–50 Mbps on LAN), **RTCP NACK** 1–2 ms UDP packet recovery, 0-frame LAN jitter flushing, and **unordered 125 Hz SCTP controller input** for zero head-of-line blocking.
- **Built-In Auto-Tune Suite**
  - Probes your console path (LAN vs WAN), GPU hardware decoder, display resolution & VRR support, active network interface (Wired Ethernet vs Wi-Fi), and live Xbox signaling RTT/jitter to configure optimal streaming settings in one click.
- **Handheld & Controller-First Interface**
  - Full gamepad navigation (`D-Pad`, `Left Stick`, `A`/`B`/`X`/`Y`, `L1`/`R1` main tabs, `L2`/`R2` sub-tabs, `D-Pad ◄►` sliders, `Right Stick` scroll), persistent button helper bars, **QR Code phone sign-in**, and a 4-tab Steam Deck Quick Access In-Stream Overlay.
- **Automatic Self-Updates**
  - Windows, macOS, SteamOS, and AppImage builds check GitHub Releases automatically, verify SHA-256 checksums, and update cleanly without interrupting an active stream.

---

## Installation Guide

Download the latest release from the **[GitHub Releases page](https://github.com/skyking83/XcitedStream/releases/latest)**, or use the 1-command installer for Steam Deck / Bazzite-Deck below.

### Steam Deck, Steam Frame (SteamOS) & Bazzite-Deck (Game Mode)

The 1-command installer requires **zero `sudo`**, auto-detects `x86_64` (Steam Deck) vs `aarch64` (Steam Frame), leaves the immutable OS untouched, installs to `~/Applications/XcitedStream/`, adds **XcitedStream** to your Steam Library with custom Game Mode artwork, and enables automatic in-place updates.

1. Switch to **Desktop Mode** and open **Konsole** (or connect over SSH / SteamOS Devkit).
2. Run:
   ```bash
   curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install-steamos.sh | bash
   ```
3. Return to **Game Mode / VR Theater** and launch **Library → Non-Steam → XcitedStream**.

> **Tip for Steam Frame (`aarch64`):**
> Set the Steam Frame refresh rate to **120 Hz** for judder-free 2:1 cadence with 60 fps Xbox streams, and run **Auto-Tune** (`X`) to automatically enable **1440p + 35 Mbps REMB + FidelityFX CAS** with V4L2 M2M hardware decoding. (Set `XCITED_HWDEC=v4l2m2m`, `vaapi`, or `sw` to override decoder selection for troubleshooting.)

> **Tip for DeckHD (`1920×1200`) or Docked External Displays:**
> In Steam Game Mode, open **XcitedStream → Gear Icon → Properties → Game Resolution** and set it to **Native** instead of Default so Steam's compositor renders at your screen's full native resolution instead of capping to `1280×800`.

To update manually or uninstall later:
```bash
bash ~/Applications/XcitedStream/scripts/install-steamos.sh --update
bash ~/Applications/XcitedStream/scripts/install-steamos.sh --uninstall
```

---

### Bazzite (Desktop, HTPC & Handhelds)

XcitedStream offers three zero-friction ways to run on **Bazzite**:

1. **Flatpak (Recommended for Bazzite Desktop / Bazaar / Discover — zero `sudo`):**
   Download `XcitedStream-linux-x86_64.flatpak` from Releases and double-click it in **Bazaar / Discover**, or run:
   ```bash
   flatpak install --user -y XcitedStream-linux-x86_64.flatpak
   flatpak run io.github.skyking83.XcitedStream
   ```
2. **AppImage (Recommended with Bazzite's built-in Gear Lever + Auto-Updates):**
   Download `XcitedStream-linux-x86_64.AppImage`, right-click → **Open with Gear Lever** (or run `chmod +x XcitedStream-linux-x86_64.AppImage && ./XcitedStream-linux-x86_64.AppImage`). AppImage builds support automatic in-place updates.
3. **Bazzite-Deck Game Mode (Auto-adds to Steam + Artwork + Auto-Updates):**
   Run the 1-command installer from the Steam Deck section above.

---

### Other Linux Distributions

| Distribution | Recommended Package | Install Command |
|---|---|---|
| **Ubuntu / Debian / Linux Mint / Pop!_OS** | `XcitedStream-linux-x86_64.deb` | `sudo apt install ./XcitedStream-linux-x86_64.deb` |
| **Fedora / Nobara / openSUSE / RHEL** | `XcitedStream-linux-x86_64.rpm` | `sudo dnf install ./XcitedStream-linux-x86_64.rpm` |
| **Any Flatpak Distro** (Silverblue, Kinoite, Arch, etc.) | `XcitedStream-linux-x86_64.flatpak` | `flatpak install --user -y XcitedStream-linux-x86_64.flatpak` |
| **Universal Single-File** (Arch, CachyOS, NixOS, etc.) | `XcitedStream-linux-x86_64.AppImage` | `chmod +x XcitedStream-linux-x86_64.AppImage && ./XcitedStream-linux-x86_64.AppImage` |
| **Portable Archive** | `XcitedStream-linux-x86_64.tar.gz` | Extract and run `./XcitedStream.sh` |

---

### Windows 10 / 11 (x64)

1. Download `XcitedStream-windows-x64.exe` from Releases.
2. Place it in any writable folder (for example, `C:\Games\XcitedStream\XcitedStream.exe`) and double-click to run — no installer or runtime dependencies required.
3. Settings, encrypted credentials, logs, and captures are stored neatly in `data\` and `captures\` beside the executable.

---

### macOS (Apple Silicon & Intel)

1. Download the `.dmg` matching your Mac:
   - **Apple Silicon (M1 / M2 / M3 / M4):** `XcitedStream-macos-arm64.dmg`
   - **Intel Mac:** `XcitedStream-macos-x86_64.dmg`
2. Open the `.dmg` and drag **XcitedStream.app** into **Applications**.
3. On first launch, if macOS shows an unidentified developer prompt, right-click **XcitedStream.app → Open** (or run `xattr -cr /Applications/XcitedStream.app` in Terminal).

---

## First-Time Setup

### 1. Enable Remote Features on Your Xbox Console
On your Xbox Series X|S or Xbox One:
1. Open **Settings → Devices & connections → Remote features**.
2. Check **Enable remote features**.
3. Set Power options to **Sleep** (formerly Standby) so XcitedStream can wake your console remotely.

### 2. Sign In to Your Xbox Account
1. Launch XcitedStream and select **Sign In with Microsoft** (press **A** on controller).
2. Either:
   - **Fastest (Handheld / Couch):** Scan the on-screen **QR Code** with your phone camera and enter the 8-character code shown on screen.
   - **Desktop:** Select **Open Browser & Copy Code**, paste the code into Microsoft's sign-in page, and approve.
3. Your tokens are stored locally in an encrypted device-bound vault (`tokens.vault`) so future launches sign in silently.

### 3. Run the Auto-Tune Suite
On the **Consoles** screen, press **X** (or click **Auto-Tune**). XcitedStream measures your console connection, hardware decoder, display refresh/resolution, and network RTT/jitter, then applies the optimal profile automatically.

### 4. Start Streaming
Highlight your Xbox console card and press **A** (**Stream Now** or **Wake & Stream**).

---

## Controls & Navigation

### Launcher & Settings Navigation (Controller)

| Button | Action |
|---|---|
| **D-Pad / Left Stick** | Move focus between controls |
| **A** | Select button / Toggle switch / Start streaming |
| **D-Pad Left / Right** *(on a slider)* | Adjust Bitrate, Volume, CAS Sharpness, Deadzones, or Rumble |
| **L1 / R1** | Switch main tabs (**Consoles ↔ Settings ↔ Logs**) |
| **L2 / R2** | Switch Settings sub-tabs (**Video ↔ Audio ↔ Input ↔ Capture & App**) or Log filter level |
| **X** | Run **Auto-Tune** (Consoles) / **Clear Logs** (Logs) |
| **Y** | **Refresh Consoles** (Consoles) / **Run Auto-Tune Suite** (Settings) |
| **B** | Cancel connecting / Dismiss Auto-Tune card / Return to Consoles |
| **Right Stick** | Smoothly scroll long pages and logs |

### In-Stream Controls & Shortcuts

| Action | Steam Deck / Gamepad Chord | Windows / macOS / Keyboard |
|---|---|---|
| **Open / Close Stream Overlay** | Hold **View (`⧉`) + Menu (`☰`)** | `F8` or `Ctrl+Shift+O` (`Esc` to close) |
| **Resume Game from Overlay** | **B** | `F8` or `Esc` |
| **Switch Overlay Tabs** *(Quick / Video / Audio / Input)* | **L1 / R1** | Click tab |
| **Xbox Guide Button** | Hold **View (`⧉`) + L1 (LB)** | `Home` |
| **Toggle Performance HUD** | Hold **View (`⧉`) + R1 (RB)** | `F9` |
| **Take PNG Screenshot** | Hold **View (`⧉`) + Y** | `F12` |
| **Request Fresh Keyframe (IDR)** | Hold **View (`⧉`) + X** | Overlay → Keyframe |
| **Toggle MP4 Clip Recording** | Steam Deck native Game Recording | `F10` (Windows) |
| **Toggle Fullscreen** | Fullscreen automatically in Game Mode | `F11` |
| **Mute / Unmute Microphone** | Overlay → Quick / Audio | `F7` |
| **End Stream & Disconnect** | Overlay → **End Stream** | `F6` or Overlay → End |

---

## Settings & Tuning Reference

### Video & Upscaling
- **Resolution Tier:** Choose `720p`, `1080p`, `1080p HQ` (high-bitrate 1080p), or `1440p` (Xbox Series X|S).
- **Max Bitrate Ceiling (RTCP REMB):** Controls the maximum target bitrate advertised to your Xbox (`5–50 Mbps`). Recommended: `25–30 Mbps` on 5 GHz/6E Wi-Fi LAN, `35–40 Mbps` on Wired Gigabit Ethernet, `15 Mbps` over remote WAN.
- **Low-Latency LAN Jitter Buffer:** Flushes complete frames immediately with minimal delay on clean local networks. Turn off if playing over unstable Wi-Fi/WAN.
- **RTCP NACK Fast Packet Recovery:** Recovers dropped UDP packets in 1–2 ms without waiting for a full keyframe stall.
- **Post-Process Upscaler:**
  - **AMD FidelityFX CAS:** Ultra-fast (<0.2 ms) contrast-adaptive sharpening ideal for Steam Deck, Bazzite, macOS, and desktop GPUs.
  - **Lanczos3:** 6×6 anti-ringing GPU scaler for soft downscaling/upscaling.
  - **NVIDIA RTX VSR** *(Windows RTX GPUs)*: Tensor Core video super resolution when displaying on a higher-resolution monitor.
- **Aspect Ratio Mode:** `16:9 Fit` (clean bars), `Stretch`, `16:10 Fill` / `21:9 Crop` (fills Steam Deck 16:10 or Ultrawide screens), or `Custom` zoom.
- **Allow Tearing (VRR) & V-Sync:** Enable **Allow Tearing** and disable **V-Sync** on FreeSync / G-SYNC / Gamescope displays for the lowest possible input latency.

### Audio & Microphone
- **48 kHz Stereo Opus Playback:** Runs via WASAPI (Windows), PipeWire/SDL2 (Linux/SteamOS/Bazzite), or CoreAudio/SDL2 (macOS).
- **Voice Chat Microphone:** Toggle **Enable Microphone Uplink** to send party/in-game voice chat to your Xbox, with live mute and gain controls.

### Input & Controller
- **Deadzones:** Independently tune Left Stick, Right Stick, and Trigger deadzones.
- **Rumble & Impulse Triggers:** Forwards 4-motor Xbox vibration feedback (with independent trigger rumble on Windows GameInput).
- **Unordered Low-Latency Input:** Sends 125 Hz stick updates without SCTP head-of-line blocking (takes effect on next stream start).
- **KBM Virtual Xbox Gamepad** *(Desktop)*: Maps WASD + Mouse look to a virtual Xbox controller when playing without a gamepad.

### Captures & Automatic Updates
- **Screenshots & Clips:** Saved to `captures/` next to portable installs or `~/Pictures/XcitedStream` (`~/Movies/XcitedStream` on macOS).
- **Automatic Updates:** Enabled by default under **Settings → Capture & App**. XcitedStream checks on launch and every 15 minutes while idle, verifies SHA-256 checksums, and never interrupts an active stream. *(Flatpak, `.deb`, and `.rpm` installs update by installing the latest package from Releases.)*

---

## Troubleshooting

- **My Xbox isn't listed after signing in:**
  Confirm **Remote features** are enabled on your Xbox and that you signed into the same Microsoft account. Press **Y** (or click **Refresh**).
- **Video looks slightly soft on a DeckHD (`1920×1200`) or docked TV:**
  In Steam Game Mode, open **XcitedStream → Gear Icon → Properties → Game Resolution → Native**, then run **Auto-Tune** inside XcitedStream.
- **How do I check diagnostic logs?**
  Open the **Logs** tab inside XcitedStream (press **R1** twice), or open the log file directly:
  - **Steam Deck / Portable Linux:** `~/Applications/XcitedStream/data/xcitedstream.log`
  - **Flatpak / `.deb` / `.rpm` / AppImage:** `~/.config/XcitedStream/xcitedstream.log` *(Flatpak: `~/.var/app/io.github.skyking83.XcitedStream/config/XcitedStream/xcitedstream.log`)*
  - **Windows:** `data\xcitedstream.log` next to `XcitedStream.exe`
  - **macOS:** `~/Library/Application Support/XcitedStream/xcitedstream.log`

---

## Funsies *(Experimental Handheld Ports)*

- **PlayStation Vita (`XCIT00001`):** Ridiculously fun experimental port featuring 720p hardware H.264 decoding (`SceVideodec`), zero-plugin `libvita2d` UI, scannable Microsoft OAuth QR sign-in, rear-touchpad `L2`/`R2`/`L3`/`R3` mapping, and **1-scan VitaShell QR installation**. See [**`funsies/psvita/README.md`**](funsies/psvita/README.md) for the QR code & setup guide!

