#pragma once
#include "common.h"

#include <cstring>
#include <string>
#include <vector>

namespace ssr {

// Pure WinSock client for Apple's official usbmuxd service on 127.0.0.1:27015
// (provided automatically by Apple Devices or iTunes on Windows 11).
// Zero Zadig/WinUSB driver replacement required; keeps simultaneous charging active.
class UsbmuxClient {
 public:
  struct Device {
    uint32_t deviceId = 0;
    std::string serial;
  };

  static bool sendPlist(SOCKET s, uint32_t tag, const std::string& xml) {
    uint32_t hdr[4];
    hdr[0] = uint32_t(16 + xml.size());  // little-endian length
    hdr[1] = 1;                          // version = 1 (plist)
    hdr[2] = 8;                          // type = plist
    hdr[3] = tag;
    std::string pkt;
    pkt.reserve(16 + xml.size());
    pkt.append(reinterpret_cast<const char*>(hdr), 16);
    pkt.append(xml);
    size_t off = 0;
    while (off < pkt.size()) {
      int w = send(s, pkt.data() + off, int(pkt.size() - off), 0);
      if (w <= 0) return false;
      off += size_t(w);
    }
    return true;
  }

  static bool recvExact(SOCKET s, void* buf, size_t n, int timeoutMs = 1500) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    size_t got = 0;
    uint64_t deadline = nowNs() + uint64_t(timeoutMs) * 1000000ull;
    while (got < n) {
      int leftMs = int((deadline > nowNs() ? (deadline - nowNs()) : 0) / 1000000ull);
      if (leftMs <= 0) return false;
      fd_set f;
      FD_ZERO(&f);
      FD_SET(s, &f);
      timeval tv{leftMs / 1000, (leftMs % 1000) * 1000};
      int r = select(0, &f, nullptr, nullptr, &tv);
      if (r <= 0) return false;
      int k = recv(s, reinterpret_cast<char*>(p + got), int(n - got), 0);
      if (k <= 0) return false;
      got += size_t(k);
    }
    return true;
  }

  static bool recvPlist(SOCKET s, std::string& xmlOut, int timeoutMs = 1500) {
    uint32_t hdr[4]{};
    if (!recvExact(s, hdr, 16, timeoutMs)) return false;
    if (hdr[0] < 16 || hdr[0] > 4 * 1024 * 1024) return false;
    size_t bodyLen = hdr[0] - 16;
    xmlOut.resize(bodyLen);
    return bodyLen == 0 || recvExact(s, xmlOut.data(), bodyLen, timeoutMs);
  }

  static SOCKET openMux(int timeoutMs = 400) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(27015);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    fd_set wf, ef;
    FD_ZERO(&wf); FD_ZERO(&ef);
    FD_SET(s, &wf); FD_SET(s, &ef);
    timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
    int r = select(0, nullptr, &wf, &ef, &tv);
    int err = 0; int len = sizeof(err);
    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    if (r <= 0 || FD_ISSET(s, &ef) || err != 0) {
      closesocket(s);
      return INVALID_SOCKET;
    }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    return s;
  }

  static bool listUsbDevices(std::vector<Device>& out, bool& serviceRunning) {
    out.clear();
    SOCKET s = openMux(250);
    if (s == INVALID_SOCKET) {
      serviceRunning = false;
      return false;
    }
    serviceRunning = true;
    const std::string req =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
        "<plist version=\"1.0\"><dict>"
        "<key>MessageType</key><string>ListDevices</string>"
        "<key>ClientVersionString</key><string>ScreenShareReceiver</string>"
        "<key>ProgName</key><string>ScreenShareReceiver</string>"
        "</dict></plist>";
    std::string resp;
    bool ok = sendPlist(s, 1, req) && recvPlist(s, resp, 1000);
    closesocket(s);
    if (!ok) return false;

    // Parse each <dict> entry inside DeviceList
    size_t pos = 0;
    while ((pos = resp.find("<key>DeviceID</key>", pos)) != std::string::npos) {
      size_t dStart = resp.rfind("<dict>", pos);
      size_t dEnd = resp.find("</dict>", pos);
      if (dStart == std::string::npos || dEnd == std::string::npos) break;
      // Find matching outer dict (may contain Properties dict)
      size_t propsEnd = resp.find("</dict>", dEnd + 7);
      size_t blockEnd = (propsEnd != std::string::npos && resp.find("<key>ConnectionType</key>", dStart) < propsEnd)
                            ? propsEnd + 7
                            : dEnd + 7;
      std::string block = resp.substr(dStart, std::min(blockEnd - dStart, resp.size() - dStart));
      pos = dEnd + 7;
      if (block.find("<string>USB</string>") == std::string::npos) continue;

      size_t idTag = block.find("<integer>");
      size_t idEnd = block.find("</integer>", idTag);
      if (idTag == std::string::npos || idEnd == std::string::npos) continue;
      Device dev;
      dev.deviceId = uint32_t(strtoul(block.substr(idTag + 9, idEnd - (idTag + 9)).c_str(), nullptr, 10));

      size_t snKey = block.find("<key>SerialNumber</key>");
      if (snKey != std::string::npos) {
        size_t s1 = block.find("<string>", snKey);
        size_t s2 = block.find("</string>", s1);
        if (s1 != std::string::npos && s2 != std::string::npos)
          dev.serial = block.substr(s1 + 8, s2 - (s1 + 8));
      }
      if (dev.deviceId > 0) out.push_back(std::move(dev));
    }
    return true;
  }

  static SOCKET connectDevicePort(uint32_t deviceId, uint16_t phonePortHostOrder) {
    SOCKET s = openMux(400);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    uint16_t netPort = htons(phonePortHostOrder);
    std::string req =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
        "<plist version=\"1.0\"><dict>"
        "<key>MessageType</key><string>Connect</string>"
        "<key>ClientVersionString</key><string>ScreenShareReceiver</string>"
        "<key>ProgName</key><string>ScreenShareReceiver</string>"
        "<key>DeviceID</key><integer>" + std::to_string(deviceId) + "</integer>"
        "<key>PortNumber</key><integer>" + std::to_string(netPort) + "</integer>"
        "</dict></plist>";
    std::string resp;
    if (!sendPlist(s, 2, req) || !recvPlist(s, resp, 1000)) {
      closesocket(s);
      return INVALID_SOCKET;
    }
    size_t nk = resp.find("<key>Number</key>");
    if (nk == std::string::npos) { closesocket(s); return INVALID_SOCKET; }
    size_t i1 = resp.find("<integer>", nk);
    size_t i2 = resp.find("</integer>", i1);
    if (i1 == std::string::npos || i2 == std::string::npos) { closesocket(s); return INVALID_SOCKET; }
    long code = strtol(resp.substr(i1 + 9, i2 - (i1 + 9)).c_str(), nullptr, 10);
    if (code != 0) {
      closesocket(s);
      return INVALID_SOCKET;
    }
    return s;
  }
};

}  // namespace ssr
