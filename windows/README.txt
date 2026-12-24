ScreenShare Pro v1.0 — Windows 11 x64 Receiver
================================================
Optimized for RTX 5070 + Ryzen 9 9900X3D + iPhone 17 Pro Max + OBS Studio.

QUICK START
-----------
1. Extract ALL files from this zip into one folder (keep every .dll next to ScreenShareReceiver.exe).
2. Run ScreenShareReceiver.exe and allow it through Windows Firewall (Private networks).
3. Install ScreenShare-unsigned.ipa on your iPhone using Sideloadly, AltStore, or SideStore (free Apple ID).

CONNECTING (USB-C OR WI-FI)
---------------------------
A) Wired USB-C (Lowest Latency + Simultaneous Charging, Zero Wi-Fi needed):
   - Install "Apple Devices" (or iTunes) from the Microsoft Store on Windows 11.
   - Plug your iPhone into the PC with a USB-C cable and tap "Trust This Computer" on the iPhone.
   - On the iPhone, open ScreenShare -> tap Start Mirroring -> pick ScreenShare -> Start Broadcast.
   - The PC receiver detects the iPhone automatically over Apple usbmuxd!

B) Wi-Fi / LAN (Same router/network):
   - Receiver listens on TCP 5005, advertises via Bonjour (_screenshare._tcp) and UDP beacon (5006).
   - Just start mirroring on the iPhone; if USB-C is plugged in later, it switches to USB-C automatically.

OBS STUDIO SETUP (BEST QUALITY & LOWEST LATENCY)
------------------------------------------------
1. Right-click inside the receiver window (or press F8) to enable "OBS Clean Capture Mode".
   - This locks the window title to "ScreenShare OBS" and hides the stats HUD overlay.
2. In OBS Studio: Add Source -> Window Capture -> choose "[ScreenShareReceiver.exe]: ScreenShare OBS".
   - Capture Method: "Windows 10 (1903 and up)" (WGC — near-zero GPU overhead on RTX 5070).
3. For audio in OBS: Add Source -> "Application Audio Capture (BETA)" -> choose ScreenShareReceiver.exe
   (or capture Desktop Audio normally).

CONTROLS (also available via Right-Click menu)
----------------------------------------------
  S / Tab        Open Settings dialog (HEVC/H.264, Resolution, Bitrate 5-80 Mbps, FPS, Color, Audio, PIN)
  F8             Toggle OBS Clean Capture Mode
  F9             Start / Stop crash-safe MKV recording (video + audio -> Videos\ScreenShare)
  F10            Toggle floating Stats Overlay HUD
  F11 / Enter    Toggle Borderless Fullscreen (or double-click window; Esc exits)
  F12            Save full-resolution PNG screenshot (-> Pictures\ScreenShare)
  M              Cycle scale mode (Fit / Stretch / Fill-Crop / 1:1 Original)
  R              Rotate 90 degrees
  F              Mirror / Flip horizontally
  Mouse Wheel    Zoom in / out (Left-drag to pan while zoomed)
  1 - 4 / Click  Focus a device when mirroring multiple iPhones (up to 4)
  G              Return to Multi-Device Grid View
  0              Reset zoom, pan, rotation, scale, and grid
  T              Toggle Always on Top
  A              Mute / Unmute PC audio output
  K              Force video keyframe

HONEST PLATFORM NOTES (iOS LIMITS)
----------------------------------
- ReplayKit Broadcast Extensions are limited by iOS to 60 fps and ~50 MB RAM.
- Apple blocks synthetic touch/pointer injection from iOS apps and blocks third-party Bluetooth HID
  peripheral UUID (0x1812) on Windows 11, so PC mouse/keyboard touch control requires dedicated
  hardware/kernel drivers and is intentionally not faked here.
- Free Apple ID unsigned IPAs must be re-signed every 7 days by AltStore/SideStore/Sideloadly.
  (Optional manual IP/PIN inside the iOS app requires an App Group entitlement when sideloading;
   all normal quality/audio/codec settings are pushed live from the Windows PC instead.)
