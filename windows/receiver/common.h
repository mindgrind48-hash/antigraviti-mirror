#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace ssr {

inline uint64_t nowNs() {
  static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return uint64_t(double(c.QuadPart) * 1e9 / double(f.QuadPart));
}

inline std::wstring utf8ToWide(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
  std::wstring out(size_t(std::max(n, 0)), L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n);
  return out;
}

inline std::string wideToUtf8(const std::wstring& s) {
  if (s.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
  std::string out(size_t(std::max(n, 0)), '\0');
  if (n > 0) WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n, nullptr, nullptr);
  return out;
}

inline std::wstring knownFolder(REFKNOWNFOLDERID id, const wchar_t* sub) {
  PWSTR raw = nullptr;
  std::wstring path;
  if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) {
    path = raw;
    CoTaskMemFree(raw);
  } else {
    wchar_t buf[MAX_PATH]{};
    GetCurrentDirectoryW(MAX_PATH, buf);
    path = buf;
  }
  if (sub && *sub) {
    if (!path.empty() && path.back() != L'\\') path.push_back(L'\\');
    path += sub;
    SHCreateDirectoryExW(nullptr, path.c_str(), nullptr);
  }
  return path;
}

struct Settings {
  // Engine selection: 0=ScreenShare App (ReplayKit + USB-C usbmuxd/Wi-Fi), 1=AirPlay 2 (UxPlay), 2=QuickTime USB (no-app)
  int engine = 0;

  // Video & Encoding (synced live with iOS .ipa!)
  int codec = 2;             // 1=H264, 2=HEVC
  int bitrateMbps = 35;      // 5..100 Mbps
  int maxEdge = 0;           // 0=Native/Max, 2560, 1920, 1280
  int fps = 60;              // 30, 60, or 120 (experimental)
  int latencyMode = 0;       // 0=Ultra-Low, 1=Balanced, 2=Smooth
  int colorMode = 0;         // 0=Auto, 1=Full (0..255), 2=Limited (16..235)
  int sharpen = 1;           // 0=Off, 1=Subtle, 2=Crisp

  // Orientation & Appearance
  int rotMode = 0;           // 0=Auto(Fixed), 1=InvertLandscape180, 2=Force0, 3=Force90, 4=Force180, 5=Force270
  bool flipH = false;
  int scaleMode = 0;         // 0=Fit, 1=Stretch, 2=Crop(Fill), 3=1:1 Original
  int bgMode = 0;            // 0=Dark, 1=PureBlack, 2=ChromaGreen, 3=ChromaMagenta
  bool bezelFrame = false;   // Reflector 4-style subtle phone bezel border

  // OBS Integration (ALL 3 modes + MJPEG!)
  int obsCompatMode = 0;     // 0=D3D11 Flip (no tearing, WGC-safe), 1=BitBlt-Safe GDI (all OBS modes), 2=Tearing (lowest preview lag)
  bool obsClean = false;     // Static title "ScreenShare OBS" + hide HUD
  bool spoutEnabled = true;  // Spout2 zero-copy VRAM sender ("ScreenShare Pro")
  bool vcamEnabled = false;  // DirectShow Virtual Camera ("ScreenShare Virtual Camera")
  bool mjpegEnabled = false; // Local HTTP MJPEG server (http://127.0.0.1:5008/stream)

  // Audio
  bool appAudio = true;
  bool micAudio = false;
  bool mute = false;
  int appVol = 100;          // 0..100
  int micVol = 100;          // 0..100
  int audioDelayMs = 0;      // 0..250 ms lip-sync delay

  // Window / Transport / Security
  bool showOverlay = true;
  bool alwaysOnTop = false;
  bool usbEnabled = true;
  bool lanEnabled = true;
  bool requireApproval = false;
  std::string pin;

  // AirPlay 2 sidecar options
  bool airplay4k = true;
  int airplayFps = 60;
  std::string airplayName = "ScreenShare-PC";

  static std::wstring iniPath() {
    return knownFolder(FOLDERID_RoamingAppData, L"ScreenShareReceiver") + L"\\settings.ini";
  }

  void load() {
    std::wstring p = iniPath();
    auto rInt = [&](const wchar_t* k, int def) { return int(GetPrivateProfileIntW(L"Settings", k, def, p.c_str())); };
    engine = std::clamp(rInt(L"Engine", engine), 0, 2);
    codec = std::clamp(rInt(L"Codec", codec), 1, 2);
    bitrateMbps = std::clamp(rInt(L"BitrateMbps", bitrateMbps), 5, 100);
    maxEdge = std::max(0, rInt(L"MaxEdge", maxEdge));
    fps = std::clamp(rInt(L"Fps", fps), 15, 120);
    latencyMode = std::clamp(rInt(L"LatencyMode", latencyMode), 0, 2);
    colorMode = std::clamp(rInt(L"ColorMode", colorMode), 0, 2);
    sharpen = std::clamp(rInt(L"Sharpen", sharpen), 0, 2);
    rotMode = std::clamp(rInt(L"RotMode", rotMode), 0, 5);
    flipH = rInt(L"FlipH", flipH ? 1 : 0) != 0;
    scaleMode = std::clamp(rInt(L"ScaleMode", scaleMode), 0, 3);
    bgMode = std::clamp(rInt(L"BgMode", bgMode), 0, 3);
    bezelFrame = rInt(L"BezelFrame", bezelFrame ? 1 : 0) != 0;
    obsCompatMode = std::clamp(rInt(L"ObsCompatMode", obsCompatMode), 0, 2);
    obsClean = rInt(L"ObsClean", obsClean ? 1 : 0) != 0;
    spoutEnabled = rInt(L"SpoutEnabled", spoutEnabled ? 1 : 0) != 0;
    vcamEnabled = rInt(L"VcamEnabled", vcamEnabled ? 1 : 0) != 0;
    mjpegEnabled = rInt(L"MjpegEnabled", mjpegEnabled ? 1 : 0) != 0;
    appAudio = rInt(L"AppAudio", appAudio ? 1 : 0) != 0;
    micAudio = rInt(L"MicAudio", micAudio ? 1 : 0) != 0;
    mute = rInt(L"Mute", mute ? 1 : 0) != 0;
    appVol = std::clamp(rInt(L"AppVol", appVol), 0, 100);
    micVol = std::clamp(rInt(L"MicVol", micVol), 0, 100);
    audioDelayMs = std::clamp(rInt(L"AudioDelayMs", audioDelayMs), 0, 250);
    showOverlay = rInt(L"ShowOverlay", showOverlay ? 1 : 0) != 0;
    alwaysOnTop = rInt(L"AlwaysOnTop", alwaysOnTop ? 1 : 0) != 0;
    usbEnabled = rInt(L"UsbEnabled", usbEnabled ? 1 : 0) != 0;
    lanEnabled = rInt(L"LanEnabled", lanEnabled ? 1 : 0) != 0;
    requireApproval = rInt(L"RequireApproval", requireApproval ? 1 : 0) != 0;
    airplay4k = rInt(L"Airplay4k", airplay4k ? 1 : 0) != 0;
    airplayFps = std::clamp(rInt(L"AirplayFps", airplayFps), 30, 60);
    wchar_t buf[128]{};
    GetPrivateProfileStringW(L"Settings", L"Pin", L"", buf, 128, p.c_str());
    pin = wideToUtf8(buf);
    GetPrivateProfileStringW(L"Settings", L"AirplayName", L"ScreenShare-PC", buf, 128, p.c_str());
    airplayName = wideToUtf8(buf);
  }

  void save() const {
    std::wstring p = iniPath();
    auto wInt = [&](const wchar_t* k, int v) {
      WritePrivateProfileStringW(L"Settings", k, std::to_wstring(v).c_str(), p.c_str());
    };
    wInt(L"Engine", engine);
    wInt(L"Codec", codec);
    wInt(L"BitrateMbps", bitrateMbps);
    wInt(L"MaxEdge", maxEdge);
    wInt(L"Fps", fps);
    wInt(L"LatencyMode", latencyMode);
    wInt(L"ColorMode", colorMode);
    wInt(L"Sharpen", sharpen);
    wInt(L"RotMode", rotMode);
    wInt(L"FlipH", flipH ? 1 : 0);
    wInt(L"ScaleMode", scaleMode);
    wInt(L"BgMode", bgMode);
    wInt(L"BezelFrame", bezelFrame ? 1 : 0);
    wInt(L"ObsCompatMode", obsCompatMode);
    wInt(L"ObsClean", obsClean ? 1 : 0);
    wInt(L"SpoutEnabled", spoutEnabled ? 1 : 0);
    wInt(L"VcamEnabled", vcamEnabled ? 1 : 0);
    wInt(L"MjpegEnabled", mjpegEnabled ? 1 : 0);
    wInt(L"AppAudio", appAudio ? 1 : 0);
    wInt(L"MicAudio", micAudio ? 1 : 0);
    wInt(L"Mute", mute ? 1 : 0);
    wInt(L"AppVol", appVol);
    wInt(L"MicVol", micVol);
    wInt(L"AudioDelayMs", audioDelayMs);
    wInt(L"ShowOverlay", showOverlay ? 1 : 0);
    wInt(L"AlwaysOnTop", alwaysOnTop ? 1 : 0);
    wInt(L"UsbEnabled", usbEnabled ? 1 : 0);
    wInt(L"LanEnabled", lanEnabled ? 1 : 0);
    wInt(L"RequireApproval", requireApproval ? 1 : 0);
    wInt(L"Airplay4k", airplay4k ? 1 : 0);
    wInt(L"AirplayFps", airplayFps);
    WritePrivateProfileStringW(L"Settings", L"Pin", utf8ToWide(pin).c_str(), p.c_str());
    WritePrivateProfileStringW(L"Settings", L"AirplayName", utf8ToWide(airplayName).c_str(), p.c_str());
  }
};

}  // namespace ssr
