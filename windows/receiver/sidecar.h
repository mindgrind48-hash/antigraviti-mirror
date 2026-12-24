#pragma once
#include "common.h"

#include <shellapi.h>
#include <string>

namespace ssr {

// Manages optional sidecar open-source engines (Engine 2: UxPlay AirPlay 2 4K HEVC;
// Engine 3: quicktime_video_hack / libusb wired no-app USB guide & launcher).
class SidecarManager {
 public:
  ~SidecarManager() { stopUxPlay(); }

  static std::wstring uxplayDir() {
    return knownFolder(FOLDERID_LocalAppData, L"ScreenShareReceiver\\uxplay");
  }

  static std::wstring findUxPlayExe() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    size_t slash = dir.find_last_of(L"\\/");
    dir = (slash != std::wstring::npos ? dir.substr(0, slash + 1) : L"");
    for (const auto& c : {
             dir + L"uxplay.exe",
             dir + L"uxplay\\uxplay.exe",
             uxplayDir() + L"\\uxplay.exe",
             uxplayDir() + L"\\uxplay-windows\\uxplay.exe",
         }) {
      if (GetFileAttributesW(c.c_str()) != INVALID_FILE_ATTRIBUTES) return c;
    }
    return {};
  }

  bool isUxPlayRunning() const {
    if (!uxProc_) return false;
    DWORD code = 0;
    return GetExitCodeProcess(uxProc_, &code) && code == STILL_ACTIVE;
  }

  bool startUxPlay(const std::string& serverName, bool use4kHevc, int fps, const std::string& pin, bool muteAudio) {
    stopUxPlay();
    std::wstring exe = findUxPlayExe();
    if (exe.empty()) return false;
    std::wstring args = L"-n \"" + utf8ToWide(serverName.empty() ? "ScreenShare-PC" : serverName) + L"\"";
    if (use4kHevc) args += L" -h265 -s 3840x2160";
    else args += L" -s 1920x1080";
    args += L" -fps " + std::to_wstring(fps >= 60 ? 60 : 30);
    if (!pin.empty()) args += L" -pw \"" + utf8ToWide(pin) + L"\"";
    if (muteAudio) args += L" -as 0";

    std::wstring cmd = L"\"" + exe + L"\" " + args;
    std::wstring workDir = exe.substr(0, exe.find_last_of(L"\\/"));
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, workDir.c_str(), &si, &pi))
      return false;
    CloseHandle(pi.hThread);
    uxProc_ = pi.hProcess;
    return true;
  }

  void stopUxPlay() {
    if (!uxProc_) return;
    TerminateProcess(uxProc_, 0);
    WaitForSingleObject(uxProc_, 1500);
    CloseHandle(uxProc_);
    uxProc_ = nullptr;
  }

  // Downloads official leapbtw/uxplay-windows release (2.0.0.1736) using built-in Windows PowerShell.
  static void downloadUxPlayAsync() {
    std::wstring dst = uxplayDir();
    std::wstring ps =
        L"-NoProfile -ExecutionPolicy Bypass -Command \""
        L"Write-Host 'Downloading AirPlay 2 Engine (UxPlay 2.0.0.1736)...'; "
        L"$zip = '" + dst + L"\\uxplay.zip'; "
        L"Invoke-WebRequest -Uri 'https://github.com/leapbtw/uxplay-windows/releases/download/2.0.0.1736/uxplay-windows.zip' -OutFile $zip -UseBasicParsing; "
        L"Expand-Archive -Path $zip -DestinationPath '" + dst + L"' -Force; "
        L"Remove-Item $zip -Force; "
        L"Write-Host 'Done! Return to ScreenShare Receiver and click Start AirPlay 2.' -ForegroundColor Green; "
        L"Pause\"";
    ShellExecuteW(nullptr, L"open", L"powershell.exe", ps.c_str(), nullptr, SW_SHOWNORMAL);
  }

  static void openQuickTimeUsbGuide() {
    ShellExecuteW(nullptr, L"open", L"https://github.com/chotgpt/quicktime_video_hack_windows", nullptr, nullptr, SW_SHOWNORMAL);
  }

  static void openSpoutPluginPage() {
    ShellExecuteW(nullptr, L"open", L"https://github.com/Off-World-Live/obs-spout2-plugin/releases", nullptr, nullptr, SW_SHOWNORMAL);
  }

 private:
  HANDLE uxProc_ = nullptr;
};

}  // namespace ssr
