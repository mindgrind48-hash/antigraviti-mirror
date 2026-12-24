# ScreenShare Pro v1.0 (`antigraviti-mirror`)

Ultra-low-latency iPhone → Windows 11 screen & audio mirroring designed for **iPhone 17 Pro Max**, **Windows 11 Pro (RTX 5070 / Ryzen 9 9900X3D)**, and **OBS Studio**.

## Features
- **Zero-copy D3D11VA hardware decode** (HEVC / H.264) directly into a D3D11 shader renderer (`ALLOW_TEARING` low-latency swapchain, BT.709/BT.601/BT.2020 + Full/Limited range) with seamless software fallback.
- **Wired USB-C plug-and-play** via Apple's official `usbmuxd` (`127.0.0.1:27015` — Apple Devices / iTunes). Charges phone simultaneously, zero Wi-Fi/hotspot needed, automatic USB-C preference over LAN.
- **Wi-Fi / LAN auto-discovery** via Bonjour (`_screenshare._tcp`) + UDP beacon (`5006`).
- **Low-latency stereo audio** (Game/App Audio + optional Microphone, normalized to 48 kHz PCM S16LE) rendered via WASAPI with volume & mute controls.
- **Multi-device mirroring** (up to 4 simultaneous iPhones in Grid or single Focus view).
- **OBS Clean Capture Mode (`F8`)** — locks window title to `"ScreenShare OBS"` and hides HUD overlay for zero-overhead WGC Window Capture.
- **Crash-safe MKV recording (`F9`)** — stream-copy H.264/HEVC video + PCM audio into `Videos\ScreenShare`.
- **Full-res PNG screenshots (`F12`)** — saved via Windows Imaging Component to `Pictures\ScreenShare`.
- **Live PC-to-iPhone Settings (`S` / `Tab` / Right-Click)** — switch HEVC/H.264, resolution preset (`Native` / `2560p` / `1920p` / `1280p`), bitrate (`5–80 Mbps`), FPS (`30`/`60`), color range, audio toggles, optional LAN approval prompt, and optional HMAC-SHA256 Pairing PIN.
- **Free Apple ID friendly unsigned `.ipa`** — install via **Sideloadly**, **AltStore**, or **SideStore**.

## Downloads
Check the latest [GitHub Releases](../../releases) for:
- `ScreenShareReceiver-windows-x64.zip` (portable `.exe` + FFmpeg DLLs)
- `ScreenShare-unsigned.ipa` (iOS app + ReplayKit Broadcast Extension)

See [`windows/README.txt`](windows/README.txt) for setup, OBS configuration, and keyboard shortcuts, and [`docs/03-protocol-draft.md`](docs/03-protocol-draft.md) for the wire protocol.
