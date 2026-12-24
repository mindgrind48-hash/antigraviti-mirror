# ScreenShare Pro v2.0 (`antigraviti-mirror`)

All-in-one **iPhone -> Windows 11 & OBS Studio** screen + audio mirroring suite featuring **3 switchable engines**, **all OBS import modes**, **fixed landscape rotation**, and **live-synced toggles in both `.ipa` and `.exe`**.

## 3 Switchable Engines
1. **ScreenShare App (`.ipa` + `.exe`)** — ReplayKit + Apple `usbmuxd` USB-C + Wi-Fi/LAN, Apple Ultra-Low-Latency VideoToolbox (`EnableLowLatencyRateControl`), zero driver conflicts, charges phone while streaming.
2. **AirPlay 2 (`UxPlay` 4K HEVC)** — Zero IPA needed! 1-click download & launch straight from Settings; cast from Control Center up to **4K HEVC**.
3. **QuickTime USB Wired (no-app)** — Bypasses ReplayKit's 50 MB / 1920px cap using raw USB bulk streaming (WinUSB/libusb guide built in).

## All OBS Studio Import Modes
- **Spout2 Zero-Copy GPU Output (`"ScreenShare Pro"`)** — 0% CPU, `<0.05 ms` latency, works even when minimized!
- **DirectShow Virtual Camera (`"ScreenShare Virtual Camera"`)** — Built-in `ScreenShareVCam.dll` for OBS Video Capture Device, Discord, Zoom, Teams.
- **Fixed Window Capture** — `ALLOW_TEARING` disabled by default (WGC-safe), **BitBlt-Safe GDI Mode** toggle (works on ALL OBS capture modes!), and **OBS Clean Mode (`F8`)**.
- **HTTP MJPEG Stream (`http://127.0.0.1:5008/stream`)** — Backup Browser / Media Source feed.

## Extra Pro Features
- **Fixed 180° landscape rotation** + live `Auto / Invert Landscape 180° / 0° / 90° / 180° / 270°` override + raw `RPVideoSampleOrientationKey` HUD readout
- **Live-synced toggles in BOTH `.ipa` and `.exe`** (no App Groups needed for free Apple IDs!): Resolution (`Max / 1440p / 1080p / 720p`), FPS (`30 / 60 / 120 Exp`), Latency (`Ultra-Low / Balanced / Smooth`), Bitrate (`5–100 Mbps`), Codec (`HEVC / H.264`), Color Range, App/Mic Audio
- **CAS-style GPU sharpening**, **Chroma Key Green/Magenta backgrounds**, **Reflector-style rounded bezel**, **independent App/Mic volumes + 0–250 ms lip-sync delay**, **crash-safe MKV recording**, **full-res PNG screenshots**, **multi-device grid (up to 4 iPhones)**, and **optional LAN Approval / Pairing PIN**.

## Downloads
Grab the latest builds from [GitHub Releases](../../releases):
- `ScreenSharePro-v2-windows-x64.zip`
- `ScreenSharePro-v2-unsigned.ipa` (install with Sideloadly / AltStore / SideStore)
