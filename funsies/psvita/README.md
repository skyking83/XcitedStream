<p align="center">
  <img src="sce_sys/icon0.png" alt="XcitedStream PS Vita Icon" width="112" height="112" />
</p>

<h1 align="center">XcitedStream for PlayStation Vita <em>(Funsies Edition)</em></h1>

<p align="center">
  <strong>Experimental 720p Hardware-Decoded Xbox Remote Play on a 2011 PlayStation Vita!</strong><br />
  <em>Zero extra Vita plugins required — no ShaRKBR33D / libshacccg.suprx and no iTLS-Enso needed.</em>
</p>

---

> **Funsies Disclaimer:** This port lives in `funsies/psvita/` because streaming an Xbox Series X|S onto Sony's 2011 handheld is a ridiculously fun experiment! It uses a custom, self-contained C++20 WebRTC stack (`SceNet` + OpenSSL DTLS-SRTP + RFC 5389 ICE/STUN + RFC 4960 SCTP/DCEP) paired with Sony's hardware H.264 decoder (`SceVideodec`) and `libvita2d`. Expect rough edges — and check the built-in **Logs** tab (`[R]` twice) if anything quirky happens!

---

## Easiest Ways to Install on Your PS Vita

Requires a PS Vita (1000 OLED, 2000 Slim, or PSTV) running **HENkaku / Ensō** with **VitaShell** installed.

### Option 1: Instant 1-Scan QR Install *(No PC Required!)*

1. Open **VitaShell** on your PS Vita and press **`O`** until you are on the **root drive list screen** (`ux0:`, `ur0:`, etc.).
2. Press **`L + R`** together to open VitaShell's built-in QR Code camera scanner.
3. Point your Vita camera at the QR code below and press **`X`** to confirm download & install!

<p align="center">
  <img src="install_qr.png" alt="Scan in VitaShell (L+R) to install XcitedStream-vita.vpk" width="260" height="260" /><br />
  <sub>Direct link: <a href="https://github.com/skyking83/XcitedStream/releases/download/vita-latest/XcitedStream-vita.vpk">XcitedStream-vita.vpk (vita-latest)</a></sub>
</p>

> **Note:** On older Vita firmware without `iTLS-Enso`, VitaShell's built-in QR downloader may fail to connect to GitHub HTTPS. If VitaShell shows a download error, use **Option 2** (takes 10 seconds!) — once installed, **XcitedStream itself bundles Mozilla CA certs (`app0:cacert.pem`)** so Xbox Live sign-in works without `iTLS-Enso`!

---

### Option 2: 1-Command Wireless FTP Push *(Windows / macOS / Linux)*

1. Open **VitaShell** on your PS Vita and press **`SELECT`** to start FTP mode (note the IP shown on screen, e.g. `192.168.1.42`).
2. On your computer, run:

```bash
python3 funsies/psvita/push-to-vita.py 192.168.1.42
```

*(Or download and run directly without cloning the repo:)*

```bash
curl -fsSL https://raw.githubusercontent.com/skyking83/XcitedStream/main/funsies/psvita/push-to-vita.py | python3 - 192.168.1.42
```

3. Press **`O`** on your PS Vita, scroll to **`ux0:/XcitedStream-vita.vpk`**, and press **`X`** to install!

---

### Option 3: Manual USB / SD2Vita Install

1. Download **`XcitedStream-vita.vpk`** from the [**`vita-latest` GitHub Release**](https://github.com/skyking83/XcitedStream/releases/tag/vita-latest).
2. Copy it to `ux0:/XcitedStream-vita.vpk` via VitaShell USB (`SELECT`) or your SD2Vita card.
3. Open **VitaShell**, select **`XcitedStream-vita.vpk`**, and press **`X`** to install.

---

## First Launch & Sign-In

1. Tap the **XcitedStream** bubble on your Vita LiveArea!
2. Press **`X`** on **"Sign in with Xbox"**.
3. A scannable **QR code** and short **device code** appear right on your Vita screen — scan with your phone camera, sign in to your Microsoft account, and your Vita logs in automatically!
4. Your login is encrypted with your Vita's hardware `OpenPsId` (`AES-256-GCM`) into `ux0:data/XcitedStream/tokens.vault` for instant launch next time.
5. Select your Xbox console and press **`X`** to wake & stream!

---

## PS Vita Controls & Missing Button Mapping

Since the PS Vita has `L` and `R` bumpers (no physical `L2`/`R2`/`L3`/`R3`), XcitedStream maps them cleanly to your **Rear Touchpad** (or **Front Screen Corners** — toggleable in Settings or the In-Stream Overlay!):

| PS Vita Control | Xbox Button |
| :--- | :--- |
| **`X` / `O` / `[]` / `/\`** | **A / B / X / Y** |
| **D-Pad** | **D-Pad** |
| **Left / Right Sticks** | **Left / Right Sticks** |
| **`L` / `R`** | **LB / RB** |
| **`START` / `SELECT`** | **Menu / View** |
| **Rear Touch Top-Left / Top-Right** | **LT (L2) / RT (R2)** |
| **Rear Touch Bottom-Left / Bottom-Right** | **LS Click (L3) / RS Click (R3)** |

### In-Stream Hotkeys

| Combo | Action |
| :--- | :--- |
| **`SELECT + START`** | Open / Close **In-Stream Quick Overlay** (Guide, Force Keyframe, Touchpad Mode, Mute, Perf HUD, Disconnect) |
| **`SELECT + L`** | Press **Xbox Guide (Nexus)** button |
| **`SELECT + R`** | Toggle **Performance HUD** (`720p \| FPS \| Mbps \| Decode ms \| ICE`) |

---

## Technical Highlights (How It Works)

- **Shared Protocol Core:** Reuses XcitedStream's exact `XboxAuth`, `GssvClient`, `SdpUtils` (including Xbox Teredo IPv6 → direct IPv4 LAN expansion), `InputPacketBuilder`, `H264RtpDepacketizer`, and `QrCode` C++20 modules.
- **Custom Vita WebRTC Engine (`src/vita_webrtc.cpp`):** Built directly over `SceNet` non-blocking UDP (1 MB receive buffer) + OpenSSL DTLS 1.2 (`SRTP_AES128_CM_SHA1_80`) + RFC 5389 STUN/ICE + RFC 3711 SRTP/SRTCP (with **RTCP REMB**, **PLI**, **RFC 4585 NACK**, and adaptive 2.4 GHz Wi-Fi bitrate recovery) + RFC 4960 SCTP + RFC 8832 DCEP.
- **Async Hardware H.264 Video (`src/vita_decoder.cpp`):** Runs Sony's `SceVideodec` / `SceAvcdec` hardware decoder on its own dedicated `sceKernelCreateThread` worker (so UDP packets never stall during decode!) outputting hardware-scaled `960×544` `RGBA8888` directly into double-buffered `vita2d_texture` GPU memory.
- **Built-In PS Vita Auto-Tuner (`src/vita_autotuner.cpp`):** Samples Sony's native live Wi-Fi RSSI % (`SceNetCtl`) + network RTT to automatically tune bitrate (3–8 Mbps) and jitter buffer depth, saving preferences to `ux0:data/XcitedStream/config.json`.
- **1-Button In-App OTA Self-Updater (`src/vita_updater.cpp`):** Checks `vita-latest` on GitHub Releases automatically, displays a top update banner, verifies the `.vpk` SHA-256 checksum, atomically extracts the new `eboot.bin` to `ux0:app/XCIT00001/`, and hot-reboots straight into the new build via `sceAppMgrLoadExec` — no PC or FTP needed after initial install!
- **Hardware Clock Boost:** Automatically sets Vita clocks to `444 MHz CPU / 222 MHz GPU` while running for smooth 720p streaming.
- **Zero Plugin Hassle:** Uses `libvita2d` + built-in Sony PGF font (no `vitaGL` / `libshacccg.suprx` needed) and bundles Mozilla `cacert.pem` inside `app0:cacert.pem` (no `iTLS-Enso` needed).
- **Wi-Fi Tip:** The PS Vita only has 2.4 GHz 802.11n Wi-Fi — for best results, wire your Xbox via Ethernet and keep bitrate at **6–10 Mbps** in Settings.

---

## Building From Source (VitaSDK / Docker)

```bash
docker run --rm -v "$(pwd):/work" -w /work/funsies/psvita vitasdk/vitasdk:latest bash -c '
  curl -fsSL https://curl.se/ca/cacert.pem -o cacert.pem
  cmake -B build -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake
  cmake --build build -j$(nproc)
'
# Output: funsies/psvita/build/XcitedStream-vita.vpk
```
