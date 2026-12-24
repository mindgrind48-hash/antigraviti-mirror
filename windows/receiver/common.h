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
  int codec = 2;             // 1=H264, 2=HEVC (default HEVC for RTX 5070 + iPhone 17 Pro Max)
  int bitrateMbps = 25;      // 5..80 Mbps
  int maxEdge = 0;           // 0=Native, 2560, 1920, 1280
  int fps = 60;              // 30 or 60
  int colorMode = 0;         // 0=Auto (from VideoConfig), 1=Full (0..255), 2=Limited (16..235)
  bool appAudio = true;
  bool micAudio = false;
  bool mute = false;
  int volume = 100;          // 0..100
  bool obsClean = false;     // Static title + no overlay + pure video
  bool showOverlay = true;   // Floating stats overlay when not in OBS clean mode
  bool alwaysOnTop = false;
  bool usbEnabled = true;
  bool lanEnabled = true;
  bool requireApproval = false;
  bool allowTearing = true;
  std::string pin;           // Optional pairing PIN (empty = disabled)
  int scaleMode = 0;         // 0=Fit, 1=Stretch, 2=Crop(Fill), 3=Original(1:1)
  bool flipH = false;

  static std::wstring iniPath() {
    return knownFolder(FOLDERID_RoamingAppData, L"ScreenShareReceiver") + L"\\settings.ini";
  }

  void load() {
    std::wstring p = iniPath();
    auto rInt = [&](const wchar_t* k, int def) { return int(GetPrivateProfileIntW(L"Settings", k, def, p.c_str())); };
    codec = std::clamp(rInt(L"Codec", codec), 1, 2);
    bitrateMbps = std::clamp(rInt(L"BitrateMbps", bitrateMbps), 5, 80);
    maxEdge = std::max(0, rInt(L"MaxEdge", maxEdge));
    fps = std::clamp(rInt(L"Fps", fps), 15, 120);
    colorMode = std::clamp(rInt(L"ColorMode", colorMode), 0, 2);
    appAudio = rInt(L"AppAudio", appAudio ? 1 : 0) != 0;
    micAudio = rInt(L"MicAudio", micAudio ? 1 : 0) != 0;
    mute = rInt(L"Mute", mute ? 1 : 0) != 0;
    volume = std::clamp(rInt(L"Volume", volume), 0, 100);
    obsClean = rInt(L"ObsClean", obsClean ? 1 : 0) != 0;
    showOverlay = rInt(L"ShowOverlay", showOverlay ? 1 : 0) != 0;
    alwaysOnTop = rInt(L"AlwaysOnTop", alwaysOnTop ? 1 : 0) != 0;
    usbEnabled = rInt(L"UsbEnabled", usbEnabled ? 1 : 0) != 0;
    lanEnabled = rInt(L"LanEnabled", lanEnabled ? 1 : 0) != 0;
    requireApproval = rInt(L"RequireApproval", requireApproval ? 1 : 0) != 0;
    allowTearing = rInt(L"AllowTearing", allowTearing ? 1 : 0) != 0;
    scaleMode = std::clamp(rInt(L"ScaleMode", scaleMode), 0, 3);
    flipH = rInt(L"FlipH", flipH ? 1 : 0) != 0;
    wchar_t buf[128]{};
    GetPrivateProfileStringW(L"Settings", L"Pin", L"", buf, 128, p.c_str());
    pin = wideToUtf8(buf);
  }

  void save() const {
    std::wstring p = iniPath();
    auto wInt = [&](const wchar_t* k, int v) {
      WritePrivateProfileStringW(L"Settings", k, std::to_wstring(v).c_str(), p.c_str());
    };
    wInt(L"Codec", codec);
    wInt(L"BitrateMbps", bitrateMbps);
    wInt(L"MaxEdge", maxEdge);
    wInt(L"Fps", fps);
    wInt(L"ColorMode", colorMode);
    wInt(L"AppAudio", appAudio ? 1 : 0);
    wInt(L"MicAudio", micAudio ? 1 : 0);
    wInt(L"Mute", mute ? 1 : 0);
    wInt(L"Volume", volume);
    wInt(L"ObsClean", obsClean ? 1 : 0);
    wInt(L"ShowOverlay", showOverlay ? 1 : 0);
    wInt(L"AlwaysOnTop", alwaysOnTop ? 1 : 0);
    wInt(L"UsbEnabled", usbEnabled ? 1 : 0);
    wInt(L"LanEnabled", lanEnabled ? 1 : 0);
    wInt(L"RequireApproval", requireApproval ? 1 : 0);
    wInt(L"AllowTearing", allowTearing ? 1 : 0);
    wInt(L"ScaleMode", scaleMode);
    wInt(L"FlipH", flipH ? 1 : 0);
    WritePrivateProfileStringW(L"Settings", L"Pin", utf8ToWide(pin).c_str(), p.c_str());
  }
};

}  // namespace ssr
