# Streaming protocol — v1.1 (implemented in `protocol/` and `ios/Shared/Protocol.swift`)

All integers big-endian. Single TCP byte-stream carrying length-prefixed frames. Identical framing over Wi-Fi/LAN and over Apple `usbmuxd` USB-C tunnel.

## Ports
- `TCP 5005`: Windows Receiver listener (Wi-Fi/LAN/USB tethering)
- `UDP 5006`: Windows Receiver discovery beacon (`SSBEACON1|<port>|<hostname>|<pinRequired>`)
- `TCP 5007`: iPhone BroadcastExt listener (wired USB-C via Windows `usbmuxd` on `127.0.0.1:27015`)
- Bonjour: `_screenshare._tcp`

## Frame header (16 bytes)
| Offset | Size | Field |
|---|---|---|
| 0 | 2 | magic `0x5353` ("SS") |
| 2 | 1 | version (`1`) |
| 3 | 1 | type |
| 4 | 4 | payload length (max 16 MiB) |
| 8 | 4 | sequence number (strictly increasing per type, max jump `2^20`) |
| 12 | 4 | flags (e.g. `VideoConfig` color flags, `Hello` capability/transport flags) |

## Implemented Message Types
| Type | Name | Description |
|---|---|---|
| 0x01 | `HELLO` | role, protoMin/Max, codecMask (bit0 H.264, bit1 HEVC), maxW/maxH/maxFps, device name. Flags: bit0 audioCap, bit1 usbTransport. |
| 0x02 | `HELLO_ACK` | version, chosen codec, width, height, fps, bitrateKbps. |
| 0x03 | `AUTH` | Optional HMAC-SHA256 challenge-response pairing PIN (`Challenge=0`, `Response=1`, `Result=2`). |
| 0x10 | `VIDEO_CONFIG` | codec, width, height, fps, rotation (0..3), Annex B SPS/PPS(/VPS). Flags: bit0 fullRange, bits1..2 matrix (0=BT.709, 1=BT.601, 2=BT.2020). |
| 0x11 | `VIDEO_FRAME` | capturePtsNs, sendTimeNs, keyframe, Annex B access unit (starts with AUD NAL). |
| 0x20 | `AUDIO_CONFIG` | codec (1=PCM_S16LE), sampleRate, channels, source (0=app, 1=mic). |
| 0x21 | `AUDIO_FRAME` | capturePtsNs, source, interleaved PCM S16LE bytes (normalized to 48 kHz stereo). |
| 0x30 / 0x31 | `PING` / `PONG` | NTP-style clock offset & RTT estimation. |
| 0x40 | `STATS` | encodeUs, droppedFrames, thermalState (0..3), batteryPct (0..100/255), charging (0/1). |
| 0x50 | `REQUEST_KEYFRAME` | Immediate IDR request. |
| 0x51 | `SET_QUALITY` | Live control (PC -> iPhone): bitrateKbps, maxEdge, fps, codec (0=keep,1=H264,2=HEVC), flags (appAudio, micAudio, forceKey, fullRange). |
| 0x52 | `ORIENTATION` | rotation (0..3), width, height. |
| 0x7F | `BYE` | code, UTF-8 message. |
