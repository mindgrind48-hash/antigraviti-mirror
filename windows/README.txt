ScreenShare Pro v2.0 — Windows 11 x64 Receiver
================================================
All-in-One iPhone -> Windows 11 + OBS Studio Suite
(Tuned for iPhone 17 Pro Max + RTX 5070 + Ryzen 9 9900X3D)

WHAT EACH MIRRORING ENGINE DOES (Press S / Right-Click -> Settings)
------------------------------------------------------------------
1. Engine 1: ScreenShare App (USB-C usbmuxd + Wi-Fi/LAN)
   - Uses our ScreenSharePro-v2-unsigned.ipa (sideload with Sideloadly/AltStore/SideStore).
   - Zero driver replacement! Works alongside Apple Devices / iTunes & charges your phone.
   - Enables Apple's official Ultra-Low-Latency VideoToolbox rate control + synced toggles.
   - Apple OS limit: ReplayKit daemon (replayd) caps output at ~1920px, 60 fps, 50 MB RAM.

2. Engine 2: AirPlay 2 Receiver (UxPlay 4K HEVC — NO IPA needed!)
   - Click "Download AirPlay 2" once, then "Start AirPlay" (check "4K" for H.265 3840x2160).
   - Swipe down Control Center on iPhone -> Screen Mirroring -> ScreenShare-PC.
   - Zero app install, zero 7-day IPA expiry, sharper up to 4K HEVC (60 fps max on iPhones).

3. Engine 3: QuickTime USB Wired Mode (No-App — bypasses ReplayKit cap!)
   - Pulls raw USB bulk H.264/HEVC + PCM directly (no IPA, no 50 MB cap, no 1920px downscale).
   - Trade-off: requires WinUSB/libusb driver replacing Apple's USB driver (disables iTunes /
     Apple Devices until restored). Click the QuickTime USB Guide button in Settings to set up.

WHAT EACH OBS IMPORT MODE DOES (Use whichever you prefer!)
----------------------------------------------------------
1. Spout2 GPU Output ("ScreenShare Pro") — BEST PERFORMANCE
   - Zero-copy VRAM texture sharing straight into OBS (0% CPU, <0.05 ms latency).
   - Works even when the preview window is minimized!
   - One-time setup: install the free OBS-Spout2-Plugin -> Add Source -> Spout2 Capture ->
     choose "ScreenShare Pro". (Button to download plugin is inside Settings.)

2. DirectShow Virtual Camera ("ScreenShare Virtual Camera") — EASIEST / MOST COMPATIBLE
   - Works natively in OBS (Add Source -> Video Capture Device), Discord, Zoom, and Teams!
   - One-time setup: keep ScreenShareVCam.dll next to ScreenShareReceiver.exe, click
     "Register VCam (Admin)" in Settings (or right-click register-vcam.bat -> Run as admin),
     then check "Virtual Camera" in Settings.

3. OBS Window Capture (Zero Plugins Needed)
   - Press F8 to enable "OBS Clean Capture Mode" (locks title to "ScreenShare OBS", hides HUD).
   - Default "D3D11 Flip (no tearing)": use Capture Method = "Windows 10 (1903 and up)" (WGC).
   - Switch to "BitBlt-Safe GDI Mode" if you want "Automatic" or legacy BitBlt Window Capture
     with ZERO black screens in any OBS version!

4. HTTP MJPEG Stream (http://127.0.0.1:5008/stream) — BACKUP
   - Enable in Settings, then add as Browser Source, Media Source, or VLC source in OBS.

AUDIO IN OBS
------------
- Add Source -> "Application Audio Capture (BETA)" -> select ScreenShareReceiver.exe.
- Use "App %", "Mic %", and "Delay ms" (0-250 ms) in Settings to nail lip-sync!

CONTROLS (also on Right-Click Menu)
-----------------------------------
  S / Tab        Open Full Settings (Engines, OBS, Resolution, FPS, Latency, Bitrate, Audio)
  F8             OBS Clean Mode (title="ScreenShare OBS", hide HUD)
  F9             Start / Stop crash-safe MKV recording (Videos\ScreenShare)
  F10            Toggle Stats HUD (shows raw in WxH -> win WxH, rx/disp FPS, ori=1..8, rot)
  F11 / Enter    Fullscreen (double-click window also toggles; Esc exits)
  F12            Full-resolution PNG screenshot (Pictures\ScreenShare)
  R              Manual rotate +90 deg (Auto mode fixes the v1.0 landscape 180 deg bug!)
  F              Mirror / Flip horizontally
  M              Cycle scale mode (Fit / Stretch / Fill-Crop / 1:1 Original)
  Wheel / Drag   Zoom & Pan
  1-4 / Click    Focus one device when mirroring multiple iPhones (up to 4)
  G              Return to Grid View
  0              Reset view & rotation to Auto
  T              Always on Top
  A              Mute / Unmute Audio
  K              Force Video Keyframe

HONEST APPLE OFFICIAL RESTRICTIONS
----------------------------------
- ALL iPhones (including iPhone 17 Pro Max) hard-cap ReplayKit, AirPlay 2, AND even physical
  USB-C HDMI DisplayPort adapters at 60 fps max (120 fps output is iPad Pro only).
- The "120 Exp" FPS toggle requests 120 fps in VideoToolbox and removes all app-side throttling
  so if a future iOS update ever lifts the 60 fps cap, every frame passes straight through.
- Apple blocks synthetic touch injection and Win 11 blocks BT HID peripheral UUID 0x1812.
